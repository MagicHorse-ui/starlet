// The AX DSP microcode that the GameCube SDK's AX library uploads (axDspSlave, 0xF80 words,
// IRAM hash 0x3ea5d488), and its early version (0xCF0 words, IRAM hash 0x64bc6168, Dolphin's
// 0x4e8a8b21, which MusyX games such as Mario Party 4 upload), at the mailbox, run from its
// command lists. Arithmetic follows the microcode instruction by instruction as Dolphin's DSP
// interpreter runs it, with Dolphin's free DSP ROM (mixing routines, coefficient tables), and a
// mirror of the 4K-word data memory so that stale pointers and reads of scratch areas reproduce.
//
// Mails: the microcode greets with DCD10000. A list is two mails, BABE plus its length in
// bytes and then its address (bit 31 clear); any other first mail stalls the microcode for
// good. Command 0xF ends the list with DCD10002 and waits for one mail whose low half picks
// the next step: 0 resumes (DCD10001, then the next list), 3 waits for the next list, 1 (task
// switch) and 2 (boot ROM) are not modelled.
//
// Commands, with their 16-bit operands in the list: 0 studio (address), 2 first voice
// (address), 3 render the voices, 4/5 aux A/B (send, receive), 6 copy the main buses out
// (address), 7 / 0x11 stereo / surround sbuffer (address), 9 aux B receive (address), 0xA-0xC
// nothing, 0xD next list (address, length), 0xE output (sbuffer, output), 0xF end, 0x10 Dolby
// Pro Logic II aux B (send, receive), 0x12 compressor (threshold, release frames, gain table),
// 0x13 Dolby Pro Logic II aux A (two sends, four receives). Commands 1 and 8 are not modelled.
//
// The early version has no commands 0x12 and 0x13 (its 0x12 runs a mixing routine), no voice
// low-pass filter (the parameter block is two words shorter and its stream loop counter
// moves up), a two-tap linear resampler, a single mixing routine per voice picked by the
// whole mixer control, and its scratch area four words lower.
#include "accelerator.hpp"
#include "jaudio.hpp"
#include "starlet/dsp/coef_rom.hpp"

#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <initializer_list>

namespace starlet::dsp {
namespace {

using u8 = std::uint8_t;
using u16 = std::uint16_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;
using s16 = std::int16_t;
using s32 = std::int32_t;
using s64 = std::int64_t;

constexpr u32 kDramWords = 0x1000;
constexpr u16 kList = 0xC00;
constexpr u16 kPb = 0xB80;
constexpr u16 kUpdates = 0x3C0;
constexpr u16 kItd = 0xCC0;
constexpr u16 kSamples = 0xCE0;
constexpr u16 kSrcTable = 0xD80;
// A bound on a voice chain, so that a cycle in it cannot hang the host.
constexpr int kMaxVoices = 4096;
constexpr u16 kBusStart[9] = {0x000, 0x140, 0x280, 0x400, 0x540, 0x680, 0x7C0, 0x900, 0xA40};

// Data memory variables.
constexpr u16 kMsLeft = 0xE04, kUpdatePtr = 0xE05, kUpdateCount = 0xE06, kListPtr = 0xE07, kBusPtr = 0xE08;
constexpr u16 kMainMixer = 0xE14, kSrc = 0xE15, kCoefBase = 0xE16, kItdSource = 0xE1C;
constexpr u16 kInL = 0xE40, kInR = 0xE41, kSrcOut = 0xE42, kInMono = 0xE43;
constexpr u16 kCompressorFrames = 0xE44, kCompressorList = 0xE45, kAuxAMixer = 0xE46, kAuxBMixer = 0xE47;

// Parameter block fields.
constexpr u16 kPbNext = 0xB80, kPbAddr = 0xB82, kPbSrcSelect = 0xB84, kPbCoefSelect = 0xB85, kPbMixerCtrl = 0xB86;
constexpr u16 kPbState = 0xB87, kPbType = 0xB88, kPbItdFlag = 0xB9B, kPbItdBuffer = 0xB9C, kPbItdShiftL = 0xB9E;
constexpr u16 kPbItdShiftR = 0xB9F, kPbItdTargetL = 0xBA0, kPbItdTargetR = 0xBA1, kPbUpdateCounts = 0xBA2;
constexpr u16 kPbUpdateData = 0xBA7, kPbVolume = 0xBB2, kPbLoop = 0xBB7, kPbAddrFormat = 0xBB8;
constexpr u16 kPbSrcRatio = 0xBD3, kPbSrcFrac = 0xBD5, kPbLastSamples = 0xBD6, kPbLoopPredScale = 0xBDA;
constexpr u16 kPbLpfOn = 0xBDD, kPbLpfY1 = 0xBDE, kPbLpfA0 = 0xBDF, kPbLpfB0 = 0xBE0;

// IRAM tables the microcode indexes with parameter-block fields.
constexpr u16 kCoefBases[3] = {0x1000, 0x1200, 0x1400};
// The mixing routines by the main, aux A and aux B fields of the mixer control.
constexpr u16 kMainMixers[16] = {0x0875, 0x0876, 0x0882, 0x088E, 0x08A0, 0x08AC, 0x08C3, 0x08DA,
                                 0x0875, 0x08F7, 0x0904, 0x0911, 0x0924, 0x0931, 0x094A, 0x0963};
constexpr u16 kAuxAMixers[32] = {0x0875, 0x0982, 0x098E, 0x099A, 0x0875, 0x09AC, 0x09B9, 0x09C6,
                                 0x09D9, 0x09E5, 0x09F2, 0x09FF, 0x09D9, 0x0A0C, 0x0A19, 0x0A26,
                                 0x0875, 0x0982, 0x098E, 0x099A, 0x0875, 0x09AC, 0x09B9, 0x09C6,
                                 0x0A33, 0x0A40, 0x0A4E, 0x0A5C, 0x0A33, 0x0A6A, 0x0A78, 0x0A86};
constexpr u16 kAuxBMixers[64] = {0x0875, 0x0A94, 0x0AA0, 0x0AAC, 0x0875, 0x0ABE, 0x0ACB, 0x0AD8,
                                 0x0AEB, 0x0AF7, 0x0B04, 0x0B11, 0x0AEB, 0x0B1E, 0x0B2B, 0x0B38,
                                 0x0875, 0x0A94, 0x0AA0, 0x0AAC, 0x0875, 0x0ABE, 0x0ACB, 0x0AD8,
                                 0x0B45, 0x0B50, 0x0B5E, 0x0B6C, 0x0B45, 0x0B7A, 0x0B88, 0x0B96,
                                 0x0875, 0x0BA4, 0x0BB0, 0x0BBC, 0x0875, 0x0BCE, 0x0BDB, 0x0BE8,
                                 0x0AEB, 0x0BFB, 0x0C08, 0x0C15, 0x0AEB, 0x0C22, 0x0C2F, 0x0C3C,
                                 0x0875, 0x0BA4, 0x0BB0, 0x0BBC, 0x0875, 0x0BCE, 0x0BDB, 0x0BE8,
                                 0x0B45, 0x0C49, 0x0C57, 0x0C65, 0x0B45, 0x0C73, 0x0C81, 0x0C8F};
// The early version's mixing routines by mixer control.
constexpr u16 kEarlyMixers[32] = {0x0768, 0x077A, 0x079D, 0x07C0, 0x07F4, 0x0811, 0x0844, 0x0877,
                                  0x08C6, 0x08D9, 0x08FE, 0x0923, 0x095A, 0x0979, 0x09AF, 0x09E5,
                                  0x0A39, 0x0A5B, 0x0768, 0x0768, 0x0768, 0x0768, 0x0768, 0x0768,
                                  0x0A99, 0x0ABD, 0x0768, 0x0768, 0x0768, 0x0768, 0x0768, 0x0768};

struct Version {
    const char* name;
    u16 scratch;
    u32 pb_words;
    u16 stream_loops;
    u16 last_command;
    u16 src[3];   // polyphase, linear, none
    bool early;
};
constexpr Version kAx{"AX", 0xE48, 0x62, 0xBE1, 0x13, {0x069E, 0x0753, 0x0814}, false};
constexpr Version kAxEarly{"early AX", 0xE44, 0x60, 0xBDD, 0x12, {0x05A8, 0x065D, 0x0707}, true};

// The table index of a routine, or n when it is not one of them.
template <std::size_t n>
u16 mixer_index(const u16 (&table)[n], u16 routine) {
    for (std::size_t i = 0; i < n; ++i)
        if (table[i] == routine) return static_cast<u16>(i);
    return n;
}

s64 wrap40(s64 v) { return static_cast<s64>(static_cast<u64>(v) << 24) >> 24; }
s32 hilo(u16 hi, u16 lo) { return static_cast<s32>((static_cast<u32>(hi) << 16) | lo); }

// An accumulator's middle word as the microcode reads it in 40-bit mode.
u16 mid40(s64 acc) {
    acc = wrap40(acc);
    if (acc != static_cast<s32>(acc)) return acc > 0 ? 0x7FFF : 0x8000;
    return static_cast<u16>(acc >> 16);
}

// The product register with the multiplier doubling its result (m2).
s64 rounded_product(s64 prod) { return (prod & 0x10000) ? (prod + 0x8000) & ~s64(0xFFFF) : (prod + 0x7FFF) & ~s64(0xFFFF); }

// The version is a template argument so that its addresses stay constants in the mixing loops.
template <bool Early>
class Ax final : public Microcode {
public:
    Ax(Host& host, const Options& options)
        : host_(host), verbosity_(options.verbosity), skip_voices_(options.skip_voices), coef_(coef_rom()) {
        accel_.memory.bytes = host.aram();
    }
    const char* name() const override { return v_.name; }

    void start() override {
        std::memset(dram_, 0, sizeof dram_);
        accel_ = Accelerator<AramMemory>{};
        accel_.memory.bytes = host_.aram();
        dram_[0xE1B] = 0x0E80;
        wait_ = Wait::list_length;
        host_.send_mail(0xDCD10000u, true);
    }

    void mail(u32 value) override {
        switch (wait_) {
        case Wait::list_length:
            if ((value >> 16) != 0xBABE) {
                unsupported("first list mail %08x is not BABExxxx; the microcode stalls", value);
                return;
            }
            list_bytes_ = static_cast<u16>(value);
            wait_ = Wait::list_address;
            return;
        case Wait::list_address:
            wait_ = Wait::list_length;
            dma_in(kList, value & 0x7FFFFFFFu, list_bytes_, DmaData::samples);
            run_list(kList);
            return;
        case Wait::resume:
            switch (value & 0xFFFF) {
            case 0:
                wait_ = Wait::list_length;
                host_.send_mail(0xDCD10001u, true);
                return;
            case 3: wait_ = Wait::list_length; return;
            default: unsupported("resume mail %08x (task switch or boot ROM)", value); return;
            }
        case Wait::stalled: return;
        }
    }

private:
    enum class Wait { list_length, list_address, resume, stalled };

#if defined(__GNUC__)
    __attribute__((format(printf, 2, 3)))
#endif
    void unsupported(const char* format, ...);

    u16 rd(u32 address) {
        address &= 0xFFFF;
        if (address < kDramWords) return dram_[address];
        if ((address >> 12) == 1) return static_cast<u16>(coef_[address & 0x7FF]);
        if ((address >> 12) == 0xF) unsupported("read of hardware register %04x", address);
        return 0;
    }
    void wr(u32 address, u16 value) {
        address &= 0xFFFF;
        if (address < kDramWords) dram_[address] = value;
        else if ((address >> 12) == 0xF) unsupported("write of hardware register %04x", address);
    }
    u32 dram_address(u16 hi_field) const { return (static_cast<u32>(dram_[hi_field]) << 16) | dram_[hi_field + 1]; }

    void dma_in(u16 dsp, u32 main, u32 bytes, DmaData data) {
        if (bytes > 0x4000) {
            unsupported("DMA of %u bytes", bytes);
            return;
        }
        u32 words = bytes / 2;
        const u32 index = dsp & 0x7FFF;
        if (index >= kDramWords) return;
        if (index + words > kDramWords) words = kDramWords - index;
        if (!host_.read_main(main, dram_ + index, words, data)) logf(host_, "DSP: AX DMA from %08x failed", main);
    }
    void dma_out(u16 dsp, u32 main, u32 bytes, DmaData data) {
        u32 words = bytes / 2;
        const u32 index = dsp & 0x7FFF;
        if (index >= kDramWords) return;
        if (index + words > kDramWords) words = kDramWords - index;
        if (!host_.write_main(main, dram_ + index, words, data)) logf(host_, "DSP: AX DMA to %08x failed", main);
    }

    u16 next_word() { return dram_[ar0_++ & (kDramWords - 1)]; }
    u32 next_address() {
        const u16 hi = next_word();
        return (static_cast<u32>(hi) << 16) | next_word();
    }

    void run_list(u16 start) {
        ar0_ = start;
        for (;;) {
            const u16 command = next_word();
            if (verbosity_ > 1) logf(host_, "DSP: AX command %x", command);
            if (command > v_.last_command) {
                host_.send_mail(0xBAAD0000u | command, false);
                wait_ = Wait::stalled;
                return;
            }
            switch (command) {
            case 0x0: studio(); break;
            case 0x2: load_voice(next_address()); break;
            case 0x3: render_voices(); break;
            case 0x4: aux(0x400); break;
            case 0x5: aux(0x7C0); break;
            case 0x6: dma_out(0x000, next_address(), 0x780, DmaData::table); break;
            case 0x7: sbuffer(false); break;
            case 0x9: aux_receive(0x7C0, next_address()); break;
            case 0xA:
            case 0xB:
            case 0xC: break;
            case 0xD: {
                const u32 address = next_address();
                const u16 length = static_cast<u16>((next_word() + 3) & 0xFFF0);
                dma_in(kList, address, length, DmaData::samples);
                ar0_ = kList;
                break;
            }
            case 0xE: output(); break;
            case 0xF:
                wait_ = Wait::resume;
                host_.send_mail(0xDCD10002u, true);
                return;
            case 0x10: dpl2_aux_b(); break;
            case 0x11: sbuffer(true); break;
            case 0x12:
                if (v_.early) {
                    unsupported("command 12 (a mixing routine)");
                    return;
                }
                compressor();
                break;
            case 0x13: dpl2_aux_a(); break;
            default: unsupported("command %x", command); return;
            }
        }
    }

    // Command 0: each of the nine buses starts at a 32-bit value and steps by a 16-bit delta.
    void studio() {
        dma_in(kScratch, next_address(), 0x40, DmaData::samples);
        const u16* params = dram_ + kScratch;
        for (int bus = 0; bus < 9; ++bus) {
            const s64 value = hilo(params[bus * 3], params[bus * 3 + 1]);
            const s64 delta = static_cast<s16>(params[bus * 3 + 2]);
            u16* out = dram_ + kBusStart[bus];
            if (value == 0) {
                std::memset(out, 0, 0x140 * sizeof(u16));
                continue;
            }
            s64 acc = value;
            for (int i = 0; i < 160; ++i) {
                out[i * 2] = mid40(acc);
                out[i * 2 + 1] = static_cast<u16>(acc);
                acc = wrap40(acc + delta);
            }
        }
    }

    // Commands 7 and 0x11: the main left and right buses take a mono buffer, the right one
    // negated for surround; the surround bus clears.
    void sbuffer(bool surround) {
        const u16 saved = static_cast<u16>(ar0_ + 2);
        dma_in(kScratch, next_address(), 0x280, DmaData::table);
        ar0_ = saved;
        for (int i = 0; i < 160; ++i) {
            const u16 hi = dram_[kScratch + i * 2], lo = dram_[kScratch + i * 2 + 1];
            dram_[0x280 + i * 2] = 0;
            dram_[0x280 + i * 2 + 1] = 0;
            dram_[0x140 + i * 2] = hi;
            dram_[0x140 + i * 2 + 1] = lo;
            if (surround) {
                const s64 neg = wrap40(-static_cast<s64>(hilo(hi, lo)));
                dram_[i * 2] = mid40(neg);
                dram_[i * 2 + 1] = static_cast<u16>(neg);
            } else {
                dram_[i * 2] = hi;
                dram_[i * 2 + 1] = lo;
            }
        }
    }

    // Adds 160 received 32-bit values to a run of bus values in place: sum = bus + received.
    void add_buses(u16 bus, u16 received, int count, bool subtract = false) {
        for (int i = 0; i < count; ++i) {
            const s64 b = hilo(dram_[bus + i * 2], dram_[bus + i * 2 + 1]);
            const s64 r = hilo(dram_[received + i * 2], dram_[received + i * 2 + 1]);
            const s64 sum = wrap40(subtract ? b - r : b + r);
            dram_[bus + i * 2] = mid40(sum);
            dram_[bus + i * 2 + 1] = static_cast<u16>(sum);
        }
    }

    // Receives 480 values of an aux return into `dsp` and adds them to the main buses.
    void aux_receive(u16 dsp, u32 address) {
        dma_in(dsp, address, 0x780, DmaData::table);
        add_buses(0x000, dsp, 480);
        // Where the tenth 0xC0-byte part would have come from and gone.
        const u32 end = address + 0x780;
        dram_[kScratch] = static_cast<u16>(end >> 16);
        dram_[kScratch + 1] = static_cast<u16>(end);
        dram_[kScratch + 2] = static_cast<u16>(dsp + 0x3C0);
    }

    // Commands 4 and 5: send an aux bus's left, right and surround, receive its return.
    void aux(u16 dsp) {
        dma_out(dsp, next_address(), 0x780, DmaData::table);
        aux_receive(dsp, next_address());
    }

    void dpl2_aux_b() {
        dma_out(0x7C0, next_address(), 0x500, DmaData::table);
        dma_in(0x7C0, next_address(), 0x500, DmaData::table);
        add_buses(0x000, 0x7C0, 160);
        add_buses(0x140, 0x900, 160, true);
    }

    void dpl2_aux_a() {
        dma_out(0x400, next_address(), 0x780, DmaData::table);
        dma_out(0xA40, next_address(), 0x280, DmaData::table);
        for (u16 bus : {u16(0x000), u16(0x140), u16(0x7C0), u16(0x900)}) {
            dma_in(kScratch, next_address(), 0x280, DmaData::table);
            add_buses(bus, kScratch, 160);
        }
    }

    // Command 0x12: when any main left or right value reaches the threshold, the gain frame
    // at the release counter applies and the counter restarts; otherwise the counter runs down
    // through frames 11 and up.
    void compressor() {
        const u16 threshold = next_word();
        bool triggered = false;
        for (int i = 0; i < 320; ++i) {
            s64 v = hilo(dram_[i * 2], dram_[i * 2 + 1]);
            if (v < 0) v = -v;
            if (v >= threshold) triggered = true;
        }
        u32 offset;
        if (triggered) {
            offset = static_cast<u32>(dram_[kCompressorFrames]) * 0x140;
            dram_[kCompressorFrames] = mid40(static_cast<s64>(static_cast<s16>(next_word())) << 16);
        } else {
            const u16 frames = dram_[kCompressorFrames];
            if (frames == 0) {
                ar0_ += 3;
                dram_[kCompressorList] = ar0_;
                return;
            }
            const u16 left = mid40((static_cast<s64>(static_cast<s16>(frames)) << 16) - 1);
            dram_[kCompressorFrames] = left;
            offset = static_cast<u32>(left) * 0x140 + 0xDC0;
            next_word();
        }
        const s64 address = wrap40(static_cast<s32>(next_address()) + static_cast<s64>(offset));
        dram_[kCompressorList] = ar0_;
        dma_in(kScratch, (static_cast<u32>(mid40(address)) << 16) | static_cast<u16>(address), 0x140,
               DmaData::samples);
        for (u16 bus : {u16(0x000), u16(0x140)}) {
            for (int i = 0; i < 160; ++i) {
                const s64 g = dram_[kScratch + i];
                const s64 hi = static_cast<s16>(dram_[bus + i * 2]);
                const s64 lo16 = dram_[bus + i * 2 + 1];
                s64 acc = wrap40(wrap40(hi * g * 2 * 65536) + lo16 * g * 2) >> 16;
                dram_[bus + i * 2] = mid40(acc);
                dram_[bus + i * 2 + 1] = static_cast<u16>(acc);
            }
        }
    }

    // Command 0xE: the surround bus goes out as 32-bit values; left and right as 16-bit pairs,
    // right first, staged a millisecond at a time over aux A's left bus.
    void output() {
        dma_out(0x280, next_address(), 0x280, DmaData::table);
        u32 out = next_address();
        for (int ms = 0; ms < 5; ++ms) {
            const u16 stage = static_cast<u16>(0x400 + ms * 0x40);
            for (int i = 0; i < 32; ++i) {
                const int k = ms * 32 + i;
                const s64 r = hilo(dram_[0x140 + k * 2], dram_[0x140 + k * 2 + 1]);
                const s64 l = hilo(dram_[k * 2], dram_[k * 2 + 1]);
                dram_[stage + i * 2] = mid40(r << 16);
                dram_[stage + i * 2 + 1] = mid40(l << 16);
            }
            dma_out(stage, out, 0x80, DmaData::output);
            out += 0x80;
        }
    }

    void load_voice(u32 address) {
        if (verbosity_ > 2) logf(host_, "DSP: AX voice %08x", address);
        dma_in(kPb, address, v_.pb_words * 2, DmaData::voice);
        for (int i = 0; i < 9; ++i) dram_[kBusPtr + i] = kBusStart[i];
        dma_in(kUpdates, dram_address(kPbUpdateData), 0x80, DmaData::samples);
        const u16 src = dram_[kPbSrcSelect];
        dram_[kSrc] = src < 3 ? v_.src[src] : 0;
        if (src >= 3) unsupported("sample rate conversion %u", src);
        const u16 coef = dram_[kPbCoefSelect];
        dram_[kCoefBase] = coef < 3 ? kCoefBases[coef] : 0;
        if (coef >= 3) unsupported("coefficient table %u", coef);
        const u16 ctrl = dram_[kPbMixerCtrl];
        if (v_.early) {
            if (ctrl >= 32) unsupported("mixer control %04x", ctrl);
            dram_[kMainMixer] = ctrl < 32 ? kEarlyMixers[ctrl] : 0;
        } else {
            dram_[kMainMixer] = kMainMixers[ctrl & 0xF];
            dram_[kAuxAMixer] = kAuxAMixers[(ctrl >> 4) & 0x1F];
            if (ctrl & 0x8000) unsupported("mixer control %04x", ctrl);
            dram_[kAuxBMixer] = kAuxBMixers[(ctrl >> 9) & 0x3F];
        }
        if (dram_[kPbItdFlag] != 0) {
            dram_[kInL] = static_cast<u16>(dram_[kPbItdShiftL] + kItd);
            dram_[kInR] = static_cast<u16>(dram_[kPbItdShiftR] + kItd);
            dram_[kSrcOut] = kSamples;
            dram_[kInMono] = kSamples;
            dma_in(kItd, dram_address(kPbItdBuffer), 0x40, DmaData::samples);
        } else {
            dram_[kInL] = dram_[kInR] = dram_[kSrcOut] = dram_[kInMono] = kSamples;
        }
    }

    // Command 3 after command 2: five milliseconds of each voice in the chain.
    void render_voices() {
        dram_[kListPtr] = ar0_;
        for (int voices = 0;; ++voices) {
            if (voices == kMaxVoices) {
                unsupported("voice chain longer than %d", kMaxVoices);
                ar0_ = dram_[kListPtr];
                return;
            }
            // The millisecond counter and the update pointers live in data memory between steps.
            dram_[kMsLeft] = 5;
            u16 update_ptr = kUpdates;
            u16 count_ptr = kPbUpdateCounts;
            do {
                const u16 count = rd(count_ptr++);
                s64 acc = 0;
                for (u16 u = 0; u < count; ++u) {
                    const u16 offset = rd(update_ptr++);
                    acc = (acc & ~s64(0xFFFF0000)) | (static_cast<s64>(offset) << 16);
                    acc = wrap40(acc + (s64(kPb) << 16));
                    const u16 value = rd(update_ptr++);
                    wr(static_cast<u16>(acc >> 16), value);
                }
                dram_[kUpdatePtr] = update_ptr;
                dram_[kUpdateCount] = count_ptr;
                const u16 h = static_cast<u16>(static_cast<u64>(acc) >> 32) & 0xFF;
                if (dram_[kPbState] == 1 && h == 0 && !skip_voices_) render_ms();
                for (int i = 0; i < 9; ++i) dram_[kBusPtr + i] = static_cast<u16>(dram_[kBusPtr + i] + 0x40);
                update_ptr = dram_[kUpdatePtr];
                count_ptr = dram_[kUpdateCount];
            } while (--dram_[kMsLeft] != 0);
            if (dram_[kPbItdFlag] != 0) dma_out(dram_[kItdSource], dram_address(kPbItdBuffer), 0x40, DmaData::samples);
            dma_out(kPb, dram_address(kPbAddr), v_.pb_words * 2, DmaData::voice);
            const u32 next = dram_address(kPbNext);
            if (next == 0) {
                ar0_ = dram_[kListPtr];
                return;
            }
            load_voice(next);
        }
    }

    void render_ms() {
        dram_[kItdSource] = dram_[kSrcOut];
        const u16 src = dram_[kSrc];
        if (src == v_.src[0]) src_polyphase();
        else if (src == v_.src[1]) v_.early ? src_two_tap() : src_linear();
        else if (src == v_.src[2]) src_none();
        volume();
        if (v_.early) {
            mix_early(mixer_index(kEarlyMixers, dram_[kMainMixer]));
        } else {
            if (dram_[kPbLpfOn] != 0) lowpass();
            mix_main(mixer_index(kMainMixers, dram_[kMainMixer]));
            mix_aux_a(mixer_index(kAuxAMixers, dram_[kAuxAMixer]));
            mix_aux_b(mixer_index(kAuxBMixers, dram_[kAuxBMixer]));
        }
        if (dram_[kPbItdFlag] != 0) {
            dram_[kInMono] = dram_[kSrcOut];
            dram_[kInL] = itd_step(kPbItdShiftL, kPbItdTargetL);
            dram_[kInR] = itd_step(kPbItdShiftR, kPbItdTargetR);
        } else {
            dram_[kInL] = dram_[kInR] = dram_[kInMono] = dram_[kSrcOut];
        }
    }

    u16 itd_step(u16 shift_field, u16 target_field) {
        s64 shift = static_cast<s64>(static_cast<s16>(dram_[shift_field])) << 16;
        const s64 target = static_cast<s64>(static_cast<s16>(dram_[target_field])) << 16;
        if (shift > target) shift -= 0x10000;
        else if (shift < target) shift += 0x10000;
        dram_[shift_field] = mid40(shift);
        const s64 base = (static_cast<s64>(static_cast<s16>(dram_[kInMono])) << 16) - (s64(32) << 16);
        return mid40(wrap40(shift + base));
    }

    // Accelerator setup from the parameter block, and its state written back.
    void load_accelerator() {
        Accelerator<AramMemory>& a = accel_;
        a.format = dram_[kPbAddrFormat];
        a.set_start(static_cast<u32>(hilo(dram_[0xBB9], dram_[0xBBA])));
        a.set_end(static_cast<u32>(hilo(dram_[0xBBB], dram_[0xBBC])));
        a.set_current((static_cast<u32>(dram_[0xBBD]) << 16) | static_cast<u16>(a.current));
        a.set_current((a.current & 0xFFFF0000u) | dram_[0xBBE]);
        for (int i = 0; i < 16; ++i) a.coefs[i] = static_cast<s16>(dram_[0xBBF + i]);
        a.gain = static_cast<s16>(dram_[0xBCF]);
        a.set_pred_scale(dram_[0xBD0]);
        a.yn1 = static_cast<s16>(dram_[0xBD1]);
        a.set_yn2(dram_[0xBD2]);
    }
    void store_accelerator() {
        dram_[0xBD2] = static_cast<u16>(accel_.yn2);
        dram_[0xBD1] = static_cast<u16>(accel_.yn1);
        dram_[0xBD0] = accel_.pred_scale;
        dram_[0xBBE] = static_cast<u16>(accel_.current);
        dram_[0xBBD] = static_cast<u16>(accel_.current >> 16);
    }

    // A sample from the accelerator; its end-of-sample exception runs before the next read.
    u16 sample() {
        const u16 v = accel_.sample();
        if (accel_.overflow) {
            accel_.overflow = false;
            if (dram_[kPbLoop] != 1) {
                dram_[kPbState] = 0;
            } else if (dram_[kPbType] != 1) {
                accel_.set_pred_scale(dram_[kPbLoopPredScale]);
                accel_.yn1 = static_cast<s16>(dram_[kPbLoopPredScale + 1]);
                accel_.set_yn2(dram_[kPbLoopPredScale + 2]);
            } else {
                accel_.set_pred_scale(dram_[kPbLoopPredScale]);
                accel_.set_yn2(static_cast<u16>(accel_.yn2));
                dram_[v_.stream_loops] = static_cast<u16>(dram_[v_.stream_loops] + 1);
            }
        }
        return v;
    }

    void save_history(u16 end, u16 frac) {
        for (int k = 0; k < 4; ++k) dram_[kPbLastSamples + 3 - k] = rd(end - 1 - k);
        dram_[kPbSrcFrac] = frac;
        store_accelerator();
    }

    void src_polyphase() {
        load_accelerator();
        const u16 coef_base = dram_[kCoefBase];
        const s64 ratio = hilo(dram_[kPbSrcRatio], dram_[kPbSrcRatio + 1]);
        const u16 frac = dram_[kPbSrcFrac];
        for (int k = 0; k < 4; ++k) dram_[kScratch + k] = dram_[kPbLastSamples + k];
        const u64 total = static_cast<u64>(wrap40((ratio << 5) + frac)) & 0xFFFFFFFFFFull;
        const s64 t = static_cast<s64>(total >> 2);
        const u16 groups = static_cast<u16>(t >> 16);
        const u16 rest = static_cast<u16>(((t & 0xFFFF) << 2) >> 16);
        u16 tail = static_cast<u16>(-(wrap40(t - (s64(32) << 16)) >> 16));
        if (tail > 32) {
            unsupported("resampling ratio %08llx", static_cast<unsigned long long>(ratio));
            tail = 0;
        }
        u16 ar0 = kScratch + 4;
        u16 ar3 = kSrcTable;
        s64 pos = (s64(kScratch) << 16) | frac;
        const auto entry = [&] {
            pos = wrap40(pos + ratio);
            wr(ar3++, static_cast<u16>(pos >> 16));
            wr(ar3++, static_cast<u16>(coef_base + ((static_cast<u16>(pos) >> 7) & 0x1FC)));
        };
        for (u16 g = 0; g < groups; ++g) {
            for (int k = 0; k < 4; ++k) wr(ar0++, sample());
            entry();
        }
        for (u16 k = 0; k < rest; ++k) wr(ar0++, sample());
        for (u16 k = 0; k < tail; ++k) entry();
        save_history(ar0, static_cast<u16>(pos));

        u16 out = dram_[kSrcOut];
        for (int k = 0; k < 32; ++k) {
            const u16 p = rd(kSrcTable + k * 2), c = rd(kSrcTable + k * 2 + 1);
            s64 acc = 0;
            for (int j = 0; j < 4; ++j)
                acc += static_cast<s64>(static_cast<s16>(rd(p + j))) * static_cast<s16>(rd(c + j)) * 2;
            wr(out++, mid40(acc));
        }
        dram_[kSrcOut] = out;
    }

    void src_linear() {
        load_accelerator();
        const s64 ratio = hilo(dram_[kPbSrcRatio], dram_[kPbSrcRatio + 1]);
        const u16 frac = dram_[kPbSrcFrac];
        for (int k = 0; k < 4; ++k) dram_[kScratch + k] = dram_[kPbLastSamples + k];
        s64 acc1 = static_cast<s64>((static_cast<u64>(wrap40((ratio << 5) + frac)) & 0xFFFFFFFFFFull) >> 2);
        u16 first, loops, tail;
        if (static_cast<u16>(acc1 >> 16) == 0) {
            loops = 0;
            first = mid40(wrap40(acc1 << 2));
            tail = 0x20;
        } else {
            acc1 = wrap40(acc1 - 0x10000);
            loops = mid40(acc1);
            const u16 low = static_cast<u16>(acc1);
            tail = static_cast<u16>(-(wrap40(acc1 - (s64(32) << 16)) >> 16));
            first = mid40((static_cast<s64>(low) << 2) + (s64(4) << 16));
        }
        if (tail > 33 || loops > 32) {
            unsupported("resampling ratio %08llx", static_cast<unsigned long long>(ratio));
            return;
        }
        u16 ar0 = kScratch + 4;
        u16 ar3 = kSrcTable;
        s64 pos = (s64(kScratch + 2) << 16) + frac;
        u16 s0 = 0;
        const auto position = [&] {
            pos = wrap40(pos + ratio);
            return mid40(pos);
        };
        const auto entry = [&](u16 at) {
            s0 = rd(at);
            const s64 diff = (static_cast<s64>(static_cast<s16>(rd(at + 1))) << 16) -
                             (static_cast<s64>(static_cast<s16>(s0)) << 16);
            return mid40(diff);
        };
        for (u16 k = 0; k < first; ++k) wr(ar0++, sample());
        for (u16 l = 0; l < loops; ++l) {
            wr(ar0++, sample());
            const u16 at = position();
            wr(ar0++, sample());
            const u16 diff = entry(at);
            wr(ar0++, sample());
            wr(ar3++, diff);
            wr(ar0++, sample());
            wr(ar3++, static_cast<u16>(pos));
            wr(ar3++, s0);
        }
        for (u16 k = 0; k < tail; ++k) {
            const u16 diff = entry(position());
            wr(ar3++, diff);
            wr(ar3++, static_cast<u16>(pos));
            wr(ar3++, s0);
        }
        save_history(ar0, static_cast<u16>(pos));

        u16 out = dram_[kSrcOut];
        for (int k = 0; k < 32; ++k) {
            const s64 diff = static_cast<s16>(rd(kSrcTable + k * 3));
            const s64 f = rd(kSrcTable + k * 3 + 1);
            const s64 base = static_cast<s64>(static_cast<s16>(rd(kSrcTable + k * 3 + 2))) << 16;
            wr(out++, mid40(rounded_product(f * diff) + base));
        }
        dram_[kSrcOut] = out;
    }

    // The early linear resampler: each output sample interpolates between the two input
    // samples around its position, with the last two of the previous call before the first.
    void src_two_tap() {
        load_accelerator();
        const s64 ratio = hilo(dram_[kPbSrcRatio], dram_[kPbSrcRatio + 1]);
        const u16 frac = dram_[kPbSrcFrac];
        dram_[kScratch] = dram_[kPbLastSamples + 2];
        dram_[kScratch + 1] = dram_[kPbLastSamples + 3];
        const s64 t = static_cast<s64>((static_cast<u64>(wrap40((ratio << 5) + frac)) & 0xFFFFFFFFFFull) >> 2);
        const u16 groups = static_cast<u16>(t >> 16);
        const u16 rest = static_cast<u16>(((t & 0xFFFF) << 2) >> 16);
        u16 tail = static_cast<u16>(-(wrap40(t - (s64(32) << 16)) >> 16));
        if (tail > 32) {
            unsupported("resampling ratio %08llx", static_cast<unsigned long long>(ratio));
            tail = 0;
        }
        u16 ar0 = kScratch + 2;
        u16 ar3 = kSrcTable;
        s64 pos = (s64(kScratch + 1) << 16) | frac;
        const auto entry = [&] {
            pos = wrap40(pos + ratio);
            wr(ar3++, static_cast<u16>(pos >> 16));
            wr(ar3++, static_cast<u16>(pos));
        };
        for (u16 g = 0; g < groups; ++g) {
            for (int k = 0; k < 4; ++k) wr(ar0++, sample());
            entry();
        }
        for (u16 k = 0; k < rest; ++k) wr(ar0++, sample());
        for (u16 k = 0; k < tail; ++k) entry();
        save_history(ar0, static_cast<u16>(pos));

        u16 out = dram_[kSrcOut];
        for (int k = 0; k < 32; ++k) {
            const u16 p = rd(kSrcTable + k * 2);
            const s64 f = rd(kSrcTable + k * 2 + 1);
            const s64 before = static_cast<s64>(static_cast<s16>(rd(p - 1))) << 16;
            const s64 diff = static_cast<s16>(mid40((static_cast<s64>(static_cast<s16>(rd(p))) << 16) - before));
            wr(out++, mid40(rounded_product(f * diff) + before));
        }
        dram_[kSrcOut] = out;
    }

    void src_none() {
        load_accelerator();
        u16 out = dram_[kSrcOut];
        for (int k = 0; k < 32; ++k) wr(out++, sample());
        dram_[kSrcOut] = out;
        save_history(out, 0);
    }

    // The voice volume ramps by its delta per sample; the product of the 16-bit ramp and the
    // sample is signed.
    void volume() {
        const u16 vol = dram_[kPbVolume], delta = dram_[kPbVolume + 1];
        const u16 at = dram_[kInMono];
        for (int i = 0; i < 32; ++i) {
            const u16 ramp = static_cast<u16>(vol + i * delta);
            dram_[kScratch + i] = ramp;
            const s64 prod = static_cast<s64>(static_cast<s16>(ramp)) * static_cast<s16>(rd(at + i)) * 2;
            wr(at + i, mid40(prod));
        }
        dram_[kPbVolume] = static_cast<u16>(vol + 32 * delta);
    }

    // One-pole low-pass: y = a0 * x + b0 * y1, a0 unsigned and b0 signed.
    void lowpass() {
        const u16 at = dram_[kInMono];
        const s64 a0 = dram_[kPbLpfA0];
        const s64 b0 = static_cast<s16>(dram_[kPbLpfB0]);
        s64 y = static_cast<s16>(dram_[kPbLpfY1]);
        u16 last = 0;
        for (int i = 0; i < 32; ++i) {
            const s64 x = static_cast<s16>(rd(at + i));
            last = mid40(a0 * x * 2 + b0 * y * 2);
            y = static_cast<s16>(last);
            wr(at + i, last);
        }
        dram_[kPbLpfY1] = last;
    }

    // The boot ROM's mixing routine: 32 samples times the volume (or its ramp) into a bus kept
    // as 24-bit values; returns the last product's middle word for the depop fields.
    u16 mix(u16 input_field, u16 volume_field, u16 bus_field, bool ramp) {
        const u16 vol = dram_[volume_field];
        if (ramp) {
            const u16 delta = dram_[volume_field + 1];
            for (int i = 0; i < 32; ++i) dram_[kScratch + i] = static_cast<u16>(vol + i * delta);
            dram_[volume_field] = static_cast<u16>(vol + 32 * delta);
        }
        const u16 in = dram_[input_field], bus = dram_[bus_field];
        s64 prod = 0;
        for (int i = 0; i < 32; ++i) {
            const s64 v = ramp ? dram_[kScratch + i] : vol;
            prod = static_cast<s64>(static_cast<s16>(rd(in + i))) * v * 2;
            const s64 b = hilo(rd(bus + i * 2), rd(bus + i * 2 + 1));
            const s64 r = wrap40(wrap40(b << 16) + prod) >> 16;
            wr(bus + i * 2, static_cast<u16>(r >> 16));
            wr(bus + i * 2 + 1, static_cast<u16>(r));
        }
        return mid40(prod);
    }

    void mix_pair(bool left, bool right, bool ramp, u16 in_l, u16 in_r, u16 vol_l, u16 bus_l, u16 dpop_l,
                  u16 dpop_r) {
        if (left && right) {
            const u16 l = mix(in_l, vol_l, bus_l, ramp);
            const u16 r = mix(in_r, vol_l + 2, bus_l + 1, ramp);
            dram_[dpop_l] = l;
            dram_[dpop_r] = r;
        } else if (left) {
            dram_[dpop_l] = mix(in_l, vol_l, bus_l, ramp);
        } else if (right) {
            dram_[dpop_r] = mix(in_r, vol_l + 2, bus_l + 1, ramp);
        }
    }

    void mix_two(u16 in_1, u16 in_2, u16 vol, u16 bus_1, u16 bus_2, u16 dpop_1, u16 dpop_2, bool ramp) {
        const u16 a = mix(in_1, vol, bus_1, ramp);
        const u16 b = mix(in_2, vol + 2, bus_2, ramp);
        dram_[dpop_1] = a;
        dram_[dpop_2] = b;
    }

    // Every early routine mixes main left and right. With bit 4 (Dolby Pro Logic II) aux B
    // left and right take the mono input, and with bit 0 aux A and its surround follow; without
    // it bits 0 and 1 add aux A and aux B, bit 2 the surrounds of main and those, and bit 3
    // ramps the volumes. Routine 0xF feeds aux A left from the right input.
    void mix_early(u16 index) {
        if (index >= 32) return unsupported("mixer %04x", dram_[kMainMixer]);
        const bool ramp = index & 8;
        mix_two(kInL, kInR, 0xB89, kBusPtr + 0, kBusPtr + 1, 0xBA9, 0xBAC, ramp);
        if (index & 0x10) {
            mix_two(kInMono, kInMono, 0xB91, kBusPtr + 6, kBusPtr + 7, 0xBAB, 0xBAE, ramp);
            if (index & 1) {
                mix_two(kInL, kInR, 0xB8D, kBusPtr + 3, kBusPtr + 4, 0xBAA, 0xBAD, ramp);
                dram_[0xBB0] = mix(kInMono, 0xB99, kBusPtr + 5, ramp);
            }
            return;
        }
        if (index & 1) mix_two(index == 0xF ? kInR : kInL, kInR, 0xB8D, kBusPtr + 3, kBusPtr + 4, 0xBAA, 0xBAD, ramp);
        if (index & 2) mix_two(kInL, kInR, 0xB91, kBusPtr + 6, kBusPtr + 7, 0xBAB, 0xBAE, ramp);
        if (!(index & 4)) return;
        if (index & 1) mix_two(kInMono, kInMono, 0xB97, kBusPtr + 2, kBusPtr + 5, 0xBAF, 0xBB0, ramp);
        if ((index & 3) == 3) dram_[0xBB1] = mix(kInMono, 0xB95, kBusPtr + 8, ramp);
        else if (index & 2) mix_two(kInMono, kInMono, 0xB95, kBusPtr + 8, kBusPtr + 2, 0xBB1, 0xBAF, ramp);
        else if (!(index & 1)) dram_[0xBAF] = mix(kInMono, 0xB97, kBusPtr + 2, ramp);
    }

    void mix_main(u16 index) {
        if (index >= 16) return unsupported("main mixer %04x", dram_[kMainMixer]);
        mix_pair(index & 1, index & 2, index & 8, kInL, kInR, 0xB89, kBusPtr + 0, 0xBA9, 0xBAC);
        if (index & 4) dram_[0xBAF] = mix(kInMono, 0xB97, kBusPtr + 2, index & 8);
    }

    void mix_aux_a(u16 index) {
        if (index >= 32) return unsupported("aux A mixer %04x", dram_[kAuxAMixer]);
        if (index & 8) dram_[0xBB0] = mix(kInMono, 0xB99, kBusPtr + 5, index & 16);
        mix_pair(index & 1, index & 2, index & 4, kInL, kInR, 0xB8D, kBusPtr + 3, 0xBAA, 0xBAD);
    }

    void mix_aux_b(u16 index) {
        if (index >= 64) return unsupported("aux B mixer %04x", dram_[kAuxBMixer]);
        if (index & 8) {
            const bool ramp = index & 16;
            const u16 dpop = mix(kInMono, 0xB95, kBusPtr + 8, ramp);
            if (!ramp || (index & 3)) dram_[0xBB1] = dpop;
        }
        const bool mono = index & 32;
        mix_pair(index & 1, index & 2, index & 4, mono ? kInMono : kInL, mono ? kInMono : kInR, 0xB91, kBusPtr + 6,
                 0xBAB, 0xBAE);
    }

    static constexpr const Version& v_ = Early ? kAxEarly : kAx;
    static constexpr u16 kScratch = v_.scratch;

    Host& host_;
    const int verbosity_;
    const bool skip_voices_;
    const s16* coef_;
    u16 dram_[kDramWords] = {};
    Accelerator<AramMemory> accel_;
    Wait wait_ = Wait::stalled;
    u16 list_bytes_ = 0;
    u16 ar0_ = 0;
    int reported_ = 0;
};

template <bool Early>
void Ax<Early>::unsupported(const char* format, ...) {
    if (reported_++ >= 8) return;
    char line[256];
    va_list args;
    va_start(args, format);
    std::vsnprintf(line, sizeof line, format, args);
    va_end(args);
    logf(host_, "DSP: AX %s not modelled", line);
}

} // namespace

std::unique_ptr<Microcode> create_ax(Host& host, std::uint32_t hash, const Options& options) {
    if (hash == kAxEarlyHash) return std::make_unique<Ax<true>>(host, options);
    return std::make_unique<Ax<false>>(host, options);
}

} // namespace starlet::dsp
