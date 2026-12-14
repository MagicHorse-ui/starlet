// The Wii SDK's AX microcode at the mailbox, run from its command lists and mixed as Dolphin's AX
// HLE mixes it (AXWii.cpp, AXVoice.h) for Dolphin's microcode 0x4cc52064: parameter blocks
// without per-millisecond updates and with a biquad filter. A list renders a 3 ms frame of 96
// samples at 32 kHz on twelve 32-bit buses (main, aux A, aux B, aux C; each left, right and
// surround) and eight Wii Remote buses of 18 samples. Polyphase resampling uses the coefficient
// ROM's tables (coef_rom.hpp).
//
// The mails are the GameCube AX microcode's (ax.cpp): DCD10000 greets; a list is BABE plus its
// length in bytes, then its address; the list's end answers DCD10002 and waits for one mail
// whose low half picks the next step: 0 resumes (DCD10001), 3 waits for the next list.
//
// Commands, with their 16-bit operands in the list: 0 setup (address of the buses' starting
// values), 1/2/3 add or subtract a CPU buffer into main left and right (address), 4 process the
// voice chain (address), 5/6/7 aux A/B/C: the bus goes to the CPU and the CPU's answer is mixed
// into main (volume, send address, receive address), 8/9 aux A/B with aux C (volume, six
// addresses), 0xA compressor (threshold, release frames, gain table), 0xB/0xC output, 0xC also
// sending aux C left (volume, surround address, left/right address), 0xD Wii Remote output (four
// addresses), 0xE end.
//
// Without Options::render_inline a list renders on the model's thread while the CPU goes on, as
// on the console, and DCD10002 comes from there: the SDK reads the buses' and voices' results
// only after it, and the aux buffers it hands back belong to an earlier frame.
//
// Not modelled, as in Dolphin: the initial time delay and Dolby Pro Logic II mixing. The voices'
// Wii Remote mix is not modelled either: the Wii Remote buses go out with their setup values.
#include "accelerator.hpp"
#include "jaudio.hpp"
#include "render_wait.hpp"
#include "starlet/dsp/coef_rom.hpp"
#include "starlet/os/thread_name.hpp"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <mutex>
#if defined(__linux__)
#include <pthread.h>
#include <sched.h>
#endif
#include <thread>

namespace starlet::dsp {
namespace {

using u8 = std::uint8_t;
using u16 = std::uint16_t;
using u32 = std::uint32_t;
using s16 = std::int16_t;
using s32 = std::int32_t;
using s64 = std::int64_t;

// Bound on a voice chain, so that a cycle in it cannot hang the host.
constexpr int kMaxVoices = 4096;
constexpr u32 kSamples = 96;
constexpr u32 kRemoteSamples = 18;

enum Bus { main_l, main_r, main_s, aux_a_l, aux_a_r, aux_a_s, aux_b_l, aux_b_r, aux_b_s, aux_c_l, aux_c_r, aux_c_s, kBuses };
constexpr int kRemoteBuses = 8;

// Parameter block fields (AXPBWii without updates), in bytes.
constexpr u32 kPbNext = 0x00, kPbSrcType = 0x08, kPbCoefSelect = 0x0A, kPbMixerControl = 0x0C, kPbRunning = 0x10;
constexpr u32 kPbIsStream = 0x12, kPbDpop = 0x52, kPbVolume = 0x6A, kPbVolumeDelta = 0x6C, kPbLooping = 0x6E;
constexpr u32 kPbFormat = 0x70, kPbLoopAddr = 0x72, kPbEndAddr = 0x76, kPbCurAddr = 0x7A, kPbCoefs = 0x7E;
constexpr u32 kPbGain = 0x9E, kPbPredScale = 0xA0, kPbYn1 = 0xA2, kPbYn2 = 0xA4, kPbSrcRatio = 0xA6;
constexpr u32 kPbSrcFrac = 0xAA, kPbLastSamples = 0xAC, kPbLoopPredScale = 0xB4, kPbLoopYn1 = 0xB6;
constexpr u32 kPbLoopYn2 = 0xB8, kPbLpf = 0xBA, kPbBiquad = 0xC2, kPbRemoteDpop = 0xFA, kPbBytes = 0x10A;
constexpr u32 kDpopBytes = 24, kRemoteDpopBytes = 16;
constexpr u16 kSrcPolyphase = 0, kSrcLinear = 1;

// Each bus's mixer volume (then its ramp delta) and its pop value in the parameter block.
struct Route {
    Bus bus;
    u32 volume;
    u32 dpop;
};
constexpr Route kRoutes[kBuses] = {
    {main_l, 0x14, 0x52},  {main_r, 0x18, 0x5A},  {main_s, 0x34, 0x62},  {aux_a_l, 0x1C, 0x54},
    {aux_a_r, 0x20, 0x5C}, {aux_a_s, 0x38, 0x64}, {aux_b_l, 0x24, 0x56}, {aux_b_r, 0x28, 0x5E},
    {aux_b_s, 0x3C, 0x66}, {aux_c_l, 0x2C, 0x58}, {aux_c_r, 0x30, 0x60}, {aux_c_s, 0x40, 0x68},
};
// Mixer control: each group (main, aux A, aux B, aux C) from its bit: 1 left, 2 right, 4 left and
// right with ramps, 8 surround, 0x10 surround with ramp.
constexpr int kGroupShift[4] = {0, 16, 21, 26};

constexpr u16 kCmdSetup = 0x0, kCmdAddAdd = 0x1, kCmdSubAdd = 0x2, kCmdAddSub = 0x3, kCmdProcess = 0x4;
constexpr u16 kCmdMixAuxA = 0x5, kCmdMixAuxB = 0x6, kCmdMixAuxC = 0x7, kCmdUploadAuxA = 0x8, kCmdUploadAuxB = 0x9;
constexpr u16 kCmdCompressor = 0xA, kCmdOutput = 0xB, kCmdOutputDpl2 = 0xC, kCmdRemoteOutput = 0xD, kCmdEnd = 0xE;
// Argument words of each command.
constexpr int kCommandWords[kCmdEnd] = {2, 2, 2, 2, 2, 5, 5, 5, 13, 13, 4, 5, 5, 8};
// The compressor's gain table: attack frames, then release frames.
constexpr u32 kAttackFrames = 11;

u16 be16(const u8* p) { return static_cast<u16>((p[0] << 8) | p[1]); }
u32 be32(const u8* p) { return (static_cast<u32>(be16(p)) << 16) | be16(p + 2); }
void put16(u8* p, u16 v) {
    p[0] = static_cast<u8>(v >> 8);
    p[1] = static_cast<u8>(v);
}
void put32(u8* p, u32 v) {
    put16(p, static_cast<u16>(v >> 16));
    put16(p + 2, static_cast<u16>(v));
}
s16 clamp16(s64 v) { return static_cast<s16>(std::clamp<s64>(v, -0x8000, 0x7FFF)); }
s32 wrap32(s64 v) { return static_cast<s32>(static_cast<u32>(v)); }
s64 magnitude(s32 v) { return v < 0 ? -s64(v) : v; }

// A volume moving from `from` to `to` over a frame, in Dolphin's float steps.
void volume_ramp(u16 (&out)[kSamples], u16 from, u16 to) {
    float current = from;
    for (u32 i = 0; i < kSamples; ++i) {
        current += static_cast<float>(to - from) / static_cast<float>(kSamples);
        out[i] = static_cast<u16>(current);
    }
}

class AxWii final : public Microcode {
public:
    AxWii(Host& host, const Options& options)
        : host_(host), verbosity_(options.verbosity), skip_voices_(options.skip_voices),
          inline_(options.render_inline), coef_(coef_rom()) {}
    ~AxWii() override {
        if (!worker_.joinable()) return;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stop_ = true;
        }
        wake_.notify_one();
        worker_.join();
    }
    const char* name() const override { return "AX (Wii)"; }

    void start() override {
        finish();
        wait_ = Wait::list_length;
        accel_.memory.mem1 = host_.main_memory(0, WiiMemory::kMem1Bytes);
        accel_.memory.mem2 = host_.main_memory(0x10000000u, WiiMemory::kMem2Bytes);
        host_.send_mail(0xDCD10000u, true);
    }

    void mail(u32 value) override {
        finish();
        switch (wait_) {
        case Wait::list_length:
            if ((value >> 16) != 0xBABE) {
                logf(host_, "DSP: Wii AX: first list mail %08x is not BABExxxx; the microcode stalls", value);
                wait_ = Wait::stalled;
                return;
            }
            list_bytes_ = static_cast<u16>(value);
            wait_ = Wait::list_address;
            return;
        case Wait::list_address:
            if (verbosity_ > 1 && lists_logged_ < 2) log_list(value & 0x7FFFFFFFu);
            wait_ = Wait::resume;
            if (inline_) {
                run_list(value & 0x7FFFFFFFu);
                host_.send_mail(0xDCD10002u, true);
                return;
            }
            render(value & 0x7FFFFFFFu);
            return;
        case Wait::resume:
            switch (value & 0xFFFF) {
            case 0:
                wait_ = Wait::list_length;
                host_.send_mail(0xDCD10001u, true);
                return;
            case 3: wait_ = Wait::list_length; return;
            default:
                logf(host_, "DSP: Wii AX: resume mail %08x (task switch or boot ROM) not modelled", value);
                wait_ = Wait::stalled;
                return;
            }
        case Wait::stalled: return;
        }
    }

private:
    enum class Wait { list_length, list_address, resume, stalled };

    void render(u32 address) {
        if (!worker_.joinable()) worker_ = std::thread([this] { work(); });
        {
            std::lock_guard<std::mutex> lock(mutex_);
            job_ = address;
            busy_.store(true);
        }
        wake_.notify_one();
    }

    // Waits for the list in flight. The SDK sends nothing before its DCD10002, so this returns
    // at once but for a reset.
    void finish() {
        const auto done = [this] { return !busy_.load(); };
        if (done() || spin(done)) return;
        std::unique_lock<std::mutex> lock(mutex_);
        idle_.wait(lock, done);
    }

    void work() {
        os::name_thread("dsp-render");
#if defined(__linux__)
        // Woken on the guest CPU's core, a batch thread waits for that core instead of
        // preempting the guest mid-frame.
        sched_param param{};
        pthread_setschedparam(pthread_self(), SCHED_BATCH, &param);
#endif
        for (;;) {
            u32 address;
            {
                std::unique_lock<std::mutex> lock(mutex_);
                wake_.wait(lock, [this] { return busy_.load() || stop_; });
                if (!busy_.load()) return;
                address = job_;
            }
            run_list(address);
            host_.send_mail(0xDCD10002u, true);
            {
                std::lock_guard<std::mutex> lock(mutex_);
                busy_.store(false);
            }
            idle_.notify_all();
        }
    }

    u8* ram(u32 address, u32 bytes) {
        u8* p = host_.main_memory(address & 0x1FFFFFFFu, bytes);
        if (!p && !outside_logged_) {
            outside_logged_ = true;
            logf(host_, "DSP: Wii AX: %u bytes at %08x outside RAM", bytes, address);
        }
        return p;
    }

    void run_list(u32 address) {
        const u8* list = ram(address, list_bytes_);
        if (!list) return;
        const u32 words = list_bytes_ / 2u;
        for (u32 i = 0; i < words;) {
            const u16 command = be16(list + i * 2);
            if (command >= kCmdEnd) {
                if (command != kCmdEnd && !unknown_logged_) {
                    unknown_logged_ = true;
                    logf(host_, "DSP: Wii AX: unknown command %x ends the list", command);
                }
                return;
            }
            if (i + 1 + kCommandWords[command] > words) return;
            const u8* args = list + i * 2 + 2;
            const auto word = [&](int k) { return be16(args + k * 2); };
            const auto address_at = [&](int k) { return be32(args + k * 2); };
            switch (command) {
            case kCmdSetup: setup(address_at(0)); break;
            case kCmdAddAdd: add_to_main(address_at(0), 1); break;
            case kCmdSubAdd: add_to_main(address_at(0), -1); break;
            case kCmdAddSub: add_sub(address_at(0)); break;
            case kCmdProcess: process_voices(address_at(0)); break;
            case kCmdMixAuxA:
            case kCmdMixAuxB:
            case kCmdMixAuxC: mix_aux(command - kCmdMixAuxA, word(0), address_at(1), address_at(3)); break;
            case kCmdUploadAuxA:
            case kCmdUploadAuxB: {
                u32 addresses[6];
                for (int k = 0; k < 6; ++k) addresses[k] = address_at(1 + k * 2);
                upload_aux_lrsc(command - kCmdUploadAuxA, addresses, word(0));
                break;
            }
            case kCmdCompressor: compressor(word(0), word(1), address_at(2)); break;
            case kCmdOutput:
            case kCmdOutputDpl2: output(word(0), address_at(1), address_at(3), command == kCmdOutputDpl2); break;
            case kCmdRemoteOutput:
                for (int k = 0; k < 4; ++k) remote_output(k, address_at(k * 2));
                break;
            }
            i += 1 + kCommandWords[command];
        }
    }

    // Twenty (value, delta) triples: the twelve buses, then the Wii Remote buses.
    void setup(u32 address) {
        const u8* p = ram(address, (kBuses + kRemoteBuses) * 6);
        if (!p) return;
        const auto fill = [](s32* out, u32 count, const u8* triple) {
            const s32 value = static_cast<s32>(be32(triple));
            const s16 delta = static_cast<s16>(be16(triple + 4));
            for (u32 j = 0; j < count; ++j) out[j] = value ? wrap32(s64(value) + s64(j) * delta) : 0;
        };
        for (int b = 0; b < kBuses; ++b) fill(bus_[b], kSamples, p + b * 6);
        for (int b = 0; b < kRemoteBuses; ++b) fill(remote_[b], kRemoteSamples, p + (kBuses + b) * 6);
    }

    // A CPU buffer goes into main right and, with this sign, into main left.
    void add_to_main(u32 address, int left_sign) {
        const u8* p = ram(address, kSamples * 4);
        if (!p) return;
        for (u32 i = 0; i < kSamples; ++i) {
            const s64 v = static_cast<s32>(be32(p + i * 4));
            bus_[main_l][i] = wrap32(bus_[main_l][i] + left_sign * v);
            bus_[main_r][i] = wrap32(bus_[main_r][i] + v);
        }
    }

    void add_sub(u32 address) {
        const u8* p = ram(address, kSamples * 8);
        if (!p) return;
        for (u32 i = 0; i < kSamples; ++i) {
            bus_[main_l][i] = wrap32(s64(bus_[main_l][i]) + static_cast<s32>(be32(p + i * 4)));
            bus_[main_r][i] = wrap32(s64(bus_[main_r][i]) - static_cast<s32>(be32(p + (kSamples + i) * 4)));
        }
    }

    void upload(u32 address, const s32* bus) {
        u8* p = ram(address, kSamples * 4);
        if (!p) return;
        for (u32 i = 0; i < kSamples; ++i) put32(p + i * 4, static_cast<u32>(bus[i]));
    }

    void mix_in(u32 address, s32* bus, const u16 (&ramp)[kSamples]) {
        const u8* p = ram(address, kSamples * 4);
        if (!p) return;
        for (u32 i = 0; i < kSamples; ++i)
            bus[i] = wrap32(bus[i] + ((s64(static_cast<s32>(be32(p + i * 4))) * ramp[i]) >> 15));
    }

    void mix_aux(int aux, u16 volume, u32 send, u32 receive) {
        u16 ramp[kSamples];
        volume_ramp(ramp, last_aux_volume_[aux], volume);
        last_aux_volume_[aux] = volume;
        const int first = aux_a_l + aux * 3;
        if (send)
            for (int k = 0; k < 3; ++k) upload(send + k * kSamples * 4, bus_[first + k]);
        for (int k = 0; k < 3; ++k) mix_in(receive + k * kSamples * 4, bus_[main_l + k], ramp);
    }

    // Aux A or B goes up, with aux C right (A) or surround (B); four CPU buffers come back into
    // main left, right, surround and aux C left.
    void upload_aux_lrsc(int aux, const u32 (&addresses)[6], u16 volume) {
        const int first = aux_a_l + aux * 3;
        for (int k = 0; k < 3; ++k) upload(addresses[0] + k * kSamples * 4, bus_[first + k]);
        upload(addresses[1], bus_[aux ? aux_c_s : aux_c_r]);
        u16 ramp[kSamples];
        volume_ramp(ramp, last_aux_volume_[aux], volume);
        last_aux_volume_[aux] = volume;
        const Bus into[4] = {main_l, main_r, main_s, aux_c_l};
        for (int k = 0; k < 4; ++k) mix_in(addresses[2 + k], bus_[into[k]], ramp);
    }

    void compressor(u16 threshold, u16 release_frames, u32 table) {
        bool triggered = false;
        for (u32 i = 0; i < kSamples && !triggered; ++i)
            triggered = magnitude(bus_[main_l][i]) > threshold || magnitude(bus_[main_r][i]) > threshold;
        u32 frame;
        if (triggered) {
            frame = compressor_frames_;
            compressor_frames_ = release_frames;
        } else if (compressor_frames_) {
            frame = kAttackFrames + --compressor_frames_;
        } else {
            return;
        }
        const u8* gains = ram(table + frame * kSamples * 2, kSamples * 2);
        if (!gains) return;
        for (u32 i = 0; i < kSamples; ++i) {
            const u16 g = be16(gains + i * 2);
            bus_[main_l][i] = wrap32((s64(bus_[main_l][i]) * g) >> 15);
            bus_[main_r][i] = wrap32((s64(bus_[main_r][i]) * g) >> 15);
        }
    }

    // Surround goes out as 32-bit values (aux C left after it with Dolby Pro Logic II); left and
    // right as 16-bit pairs, right first.
    void output(u16 volume, u32 surround, u32 out, bool dpl2) {
        u16 ramp[kSamples];
        volume_ramp(ramp, last_main_volume_, volume);
        last_main_volume_ = volume;
        upload(surround, bus_[main_s]);
        if (dpl2) upload(surround + kSamples * 4, bus_[aux_c_l]);
        u8* p = ram(out, kSamples * 4);
        if (!p) return;
        for (u32 i = 0; i < kSamples; ++i) {
            const s16 l = clamp16((s64(bus_[main_l][i]) * ramp[i]) >> 15);
            const s16 r = clamp16((s64(bus_[main_r][i]) * ramp[i]) >> 15);
            bus_[main_l][i] = l;
            bus_[main_r][i] = r;
            put16(p + i * 4, static_cast<u16>(r));
            put16(p + i * 4 + 2, static_cast<u16>(l));
        }
    }

    void remote_output(int remote, u32 address) {
        u8* p = ram(address, kRemoteSamples * 2);
        if (!p) return;
        for (u32 i = 0; i < kRemoteSamples; ++i) put16(p + i * 2, static_cast<u16>(clamp16(remote_[remote * 2][i])));
    }

    void process_voices(u32 address) {
        for (int n = 0; address && n < kMaxVoices; ++n) {
            u8* pb = ram(address, kPbBytes);
            if (!pb) return;
            if (be16(pb + kPbRunning) == 1) process_voice(pb);
            address = be32(pb + kPbNext);
        }
    }

    void process_voice(u8* pb) {
        s16 samples[kSamples];
        read_samples(pb, samples);
        if (skip_voices_) return;

        u16 volume = be16(pb + kPbVolume);
        const u16 delta = be16(pb + kPbVolumeDelta);
        for (s16& s : samples) {
            s = clamp16((s32(s) * volume) >> 15);
            volume = static_cast<u16>(volume + delta);
        }
        put16(pb + kPbVolume, volume);
        if (be16(pb + kPbLpf)) lowpass(pb + kPbLpf, samples);
        if (be16(pb + kPbBiquad)) biquad(pb + kPbBiquad, samples);

        std::fill(pb + kPbDpop, pb + kPbDpop + kDpopBytes, u8(0));
        std::fill(pb + kPbRemoteDpop, pb + kPbRemoteDpop + kRemoteDpopBytes, u8(0));
        const u32 control = be32(pb + kPbMixerControl);
        for (const Route& r : kRoutes) {
            const int channel = r.bus % 3;
            const u32 bits = control >> kGroupShift[r.bus / 3];
            if (!(bits & (channel == 2 ? 0x18u : channel ? 0x6u : 0x5u))) continue;
            mix_add(pb, r, samples, bits & (channel == 2 ? 0x10u : 0x4u));
        }
    }

    void mix_add(u8* pb, const Route& r, const s16 (&samples)[kSamples], bool ramp) {
        u16 volume = be16(pb + r.volume);
        const u16 delta = ramp ? be16(pb + r.volume + 2) : 0;
        s16 last = 0;
        for (u32 i = 0; i < kSamples; ++i) {
            last = clamp16((s64(samples[i]) * volume) >> 15);
            bus_[r.bus][i] = wrap32(s64(bus_[r.bus][i]) + last);
            volume = static_cast<u16>(volume + delta);
        }
        put16(pb + r.volume, volume);
        put16(pb + r.dpop, static_cast<u16>(last));
    }

    // Fields: on, yn1, a0, b0.
    static void lowpass(u8* f, s16 (&samples)[kSamples]) {
        s16 yn1 = static_cast<s16>(be16(f + 2));
        const s64 a0 = be16(f + 4), b0 = static_cast<s16>(be16(f + 6));
        for (s16& s : samples) s = yn1 = clamp16((a0 * s + b0 * yn1) >> 15);
        put16(f + 2, static_cast<u16>(yn1));
    }

    // Fields: on, xn1, xn2, yn1, yn2, b0, b1, b2, a1, a2.
    static void biquad(u8* f, s16 (&samples)[kSamples]) {
        s16 h[4];
        for (int k = 0; k < 4; ++k) h[k] = static_cast<s16>(be16(f + 2 + k * 2));
        s64 c[5];
        for (int k = 0; k < 5; ++k) c[k] = static_cast<s16>(be16(f + 10 + k * 2));
        for (s16& s : samples) {
            s64 acc = (c[0] * s + c[1] * h[0] + c[2] * h[1] + c[3] * h[2] + c[4] * h[3]) * 4;
            acc += (acc & 0x10000) ? 0x8000 : 0x7FFF;
            const s16 y = clamp16(acc >> 16);
            h[1] = h[0];
            h[3] = h[2];
            h[0] = s;
            h[2] = y;
            s = y;
        }
        for (int k = 0; k < 4; ++k) put16(f + 2 + k * 2, static_cast<u16>(h[k]));
    }

    // The voice's frame through the accelerator and its sample-rate converter, which keeps the
    // last four samples read.
    void read_samples(u8* pb, s16 (&out)[kSamples]) {
        Accelerator<WiiMemory>& a = accel_;
        a.format = be16(pb + kPbFormat);
        a.set_start(be32(pb + kPbLoopAddr));
        a.set_end(be32(pb + kPbEndAddr));
        a.set_current(be32(pb + kPbCurAddr));
        for (int i = 0; i < 16; ++i) a.coefs[i] = static_cast<s16>(be16(pb + kPbCoefs + i * 2));
        a.gain = static_cast<s16>(be16(pb + kPbGain));
        a.set_pred_scale(be16(pb + kPbPredScale));
        a.yn1 = static_cast<s16>(be16(pb + kPbYn1));
        a.set_yn2(be16(pb + kPbYn2));

        // A ring of the last four samples; the oldest is at `at`.
        s16 h[4];
        for (int i = 0; i < 4; ++i) h[i] = static_cast<s16>(be16(pb + kPbLastSamples + i * 2));
        u32 at = 0;
        const auto read = [&] {
            const s16 v = static_cast<s16>(a.sample());
            if (a.overflow) {
                a.overflow = false;
                end_of_sample(pb);
            }
            h[at++ & 3] = v;
            return v;
        };
        const u16 type = be16(pb + kPbSrcType);
        if (type == kSrcPolyphase || type == kSrcLinear) {
            // Bounds the work per frame: a voice plays at most four times faster.
            const u32 ratio = std::min<u32>(be32(pb + kPbSrcRatio), 0x40000);
            u32 position = be16(pb + kPbSrcFrac);
            const s16* coefs = coef_ + std::min<u16>(be16(pb + kPbCoefSelect), 2) * 0x200;
            for (u32 i = 0; i < kSamples; ++i) {
                position += ratio;
                for (; position >= 0x10000; position -= 0x10000) read();
                const s64 t0 = h[at & 3], t1 = h[(at + 1) & 3], t2 = h[(at + 2) & 3], t3 = h[(at + 3) & 3];
                const u16 frac = static_cast<u16>(position);
                if (type == kSrcPolyphase) {
                    const s16* c = coefs + ((frac >> 9) << 2);
                    out[i] = clamp16((t0 * c[0] + t1 * c[1] + t2 * c[2] + t3 * c[3]) >> 15);
                } else {
                    out[i] = frac ? static_cast<s16>((t0 * static_cast<u16>(-frac) + t1 * frac) >> 16)
                                  : static_cast<s16>(t0);
                }
            }
            put16(pb + kPbSrcFrac, static_cast<u16>(position));
        } else {
            for (s16& s : out) s = read();
        }
        for (int i = 0; i < 4; ++i) put16(pb + kPbLastSamples + i * 2, static_cast<u16>(h[(at + i) & 3]));

        put16(pb + kPbCurAddr, static_cast<u16>(a.current >> 16));
        put16(pb + kPbCurAddr + 2, static_cast<u16>(a.current));
        put16(pb + kPbYn1, static_cast<u16>(a.yn1));
        put16(pb + kPbYn2, static_cast<u16>(a.yn2));
        put16(pb + kPbPredScale, a.pred_scale);
    }

    // The accelerator's end exception: the address is back at the loop address; a looping
    // voice reloads its loop decoder state, any other stops.
    void end_of_sample(u8* pb) {
        Accelerator<WiiMemory>& a = accel_;
        if (be16(pb + kPbLooping) == 0) {
            put16(pb + kPbRunning, 0);
            return;
        }
        a.set_pred_scale(be16(pb + kPbLoopPredScale));
        if (be16(pb + kPbIsStream) != 1) {
            a.yn1 = static_cast<s16>(be16(pb + kPbLoopYn1));
            a.set_yn2(be16(pb + kPbLoopYn2));
        } else {
            a.set_yn2(static_cast<u16>(a.yn2));
        }
    }

    void log_list(u32 address) {
        ++lists_logged_;
        const u8* p = ram(address, list_bytes_);
        if (!p) return;
        char line[512];
        int n = std::snprintf(line, sizeof line, "DSP: Wii AX list %08x (%u bytes):", address, list_bytes_);
        for (u32 i = 0; i + 1 < list_bytes_ && n < static_cast<int>(sizeof line) - 6; i += 2)
            n += std::snprintf(line + n, sizeof line - n, " %04x", (p[i] << 8) | p[i + 1]);
        host_.log(line);
    }

    Host& host_;
    int verbosity_;
    const bool skip_voices_;
    const bool inline_;
    const s16* coef_;
    Wait wait_ = Wait::list_length;
    u16 list_bytes_ = 0;
    int lists_logged_ = 0;
    bool unknown_logged_ = false;
    bool outside_logged_ = false;
    Accelerator<WiiMemory> accel_;
    s32 bus_[kBuses][kSamples] = {};
    s32 remote_[kRemoteBuses][kRemoteSamples] = {};
    u16 last_main_volume_ = 0x8000;
    u16 last_aux_volume_[3] = {0x8000, 0x8000, 0x8000};
    u32 compressor_frames_ = 0;
    // The list for the render thread; busy_ until it has run.
    u32 job_ = 0;
    std::atomic<bool> busy_{false};
    bool stop_ = false;
    std::mutex mutex_;
    std::condition_variable wake_, idle_;
    std::thread worker_;
};

} // namespace

std::unique_ptr<Microcode> create_ax_wii(Host& host, const Options& options) {
    return std::make_unique<AxWii>(host, options);
}

} // namespace starlet::dsp
