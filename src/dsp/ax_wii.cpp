// The Wii SDK's AX microcode at the mailbox and its voices' sample positions, as Dolphin's AX HLE
// (AXWii.cpp, AXVoice.h): each list's process command reads every running voice's 96 samples of
// a 3 ms frame through the accelerator, with its sample-rate conversion, and writes the position,
// decoder state and running flag back to the parameter block. Nothing is mixed, so the CPU's audio
// frames run on silence; the positions let the SDK see sounds end.
//
// The mails are the GameCube AX microcode's (ax.cpp): DCD10000 greets; a list is BABE plus its
// length in bytes, then its address; the list's end answers DCD10002 and waits for one mail
// whose low half picks the next step: 0 resumes (DCD10001), 3 waits for the next list.
#include "accelerator.hpp"
#include "jaudio.hpp"

#include <cstdint>
#include <cstdio>

namespace starlet::dsp {
namespace {

// Bound on a voice chain, so that a cycle in it cannot hang the host.
constexpr int kMaxVoices = 4096;
constexpr std::uint32_t kFrameSamples = 96;

// Parameter block fields (AXPBWii), in bytes.
constexpr std::uint32_t kPbNext = 0x00, kPbSrcType = 0x08, kPbRunning = 0x10, kPbIsStream = 0x12;
constexpr std::uint32_t kPbLooping = 0x6E, kPbFormat = 0x70, kPbLoopAddr = 0x72, kPbEndAddr = 0x76;
constexpr std::uint32_t kPbCurAddr = 0x7A, kPbCoefs = 0x7E, kPbGain = 0x9E, kPbPredScale = 0xA0;
constexpr std::uint32_t kPbYn1 = 0xA2, kPbYn2 = 0xA4, kPbSrcRatio = 0xA6, kPbSrcFrac = 0xAA;
constexpr std::uint32_t kPbLastSamples = 0xAC, kPbLoopPredScale = 0xB4, kPbLoopYn1 = 0xB6, kPbLoopYn2 = 0xB8;
constexpr std::uint32_t kPbBytes = 0xBA;
constexpr std::uint16_t kSrcNearest = 2;

constexpr std::uint16_t kCmdProcess = 0x4, kCmdEnd = 0xE;
// Argument words of each command.
constexpr int kCommandWords[kCmdEnd] = {2, 2, 2, 2, 2, 5, 5, 5, 13, 13, 4, 5, 5, 8};

std::uint16_t be16(const std::uint8_t* p) { return static_cast<std::uint16_t>((p[0] << 8) | p[1]); }
std::uint32_t be32(const std::uint8_t* p) { return (static_cast<std::uint32_t>(be16(p)) << 16) | be16(p + 2); }
void put16(std::uint8_t* p, std::uint16_t v) {
    p[0] = static_cast<std::uint8_t>(v >> 8);
    p[1] = static_cast<std::uint8_t>(v);
}

class AxWii final : public Microcode {
public:
    AxWii(Host& host, const Options& options) : host_(host), verbosity_(options.verbosity) {}
    const char* name() const override { return "AX (Wii), silent"; }

    void start() override {
        wait_ = Wait::list_length;
        accel_.memory.mem1 = host_.main_memory(0, WiiMemory::kMem1Bytes);
        accel_.memory.mem2 = host_.main_memory(0x10000000u, WiiMemory::kMem2Bytes);
        host_.send_mail(0xDCD10000u, true);
    }

    void mail(std::uint32_t value) override {
        switch (wait_) {
        case Wait::list_length:
            if ((value >> 16) != 0xBABE) {
                logf(host_, "DSP: Wii AX: first list mail %08x is not BABExxxx; the microcode stalls", value);
                wait_ = Wait::stalled;
                return;
            }
            list_bytes_ = static_cast<std::uint16_t>(value);
            wait_ = Wait::list_address;
            return;
        case Wait::list_address:
            if (verbosity_ > 1 && lists_logged_ < 2) log_list(value & 0x7FFFFFFFu);
            run_list(value & 0x7FFFFFFFu);
            wait_ = Wait::resume;
            host_.send_mail(0xDCD10002u, true);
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

    void run_list(std::uint32_t address) {
        const std::uint8_t* list = host_.main_memory(address & 0x1FFFFFFFu, list_bytes_);
        if (!list) return;
        const std::uint32_t words = list_bytes_ / 2u;
        for (std::uint32_t i = 0; i < words;) {
            const std::uint16_t command = be16(list + i * 2);
            if (command >= kCmdEnd) {
                if (command != kCmdEnd && !unknown_logged_) {
                    unknown_logged_ = true;
                    logf(host_, "DSP: Wii AX: unknown command %x ends the list", command);
                }
                return;
            }
            if (i + 1 + kCommandWords[command] > words) return;
            if (command == kCmdProcess) process_voices(be32(list + i * 2 + 2));
            i += 1 + kCommandWords[command];
        }
    }

    void process_voices(std::uint32_t address) {
        for (int n = 0; address && n < kMaxVoices; ++n) {
            std::uint8_t* pb = host_.main_memory(address & 0x1FFFFFFFu, kPbBytes);
            if (!pb) {
                logf(host_, "DSP: Wii AX: voice at %08x outside RAM", address);
                return;
            }
            if (be16(pb + kPbRunning) == 1) process_voice(pb);
            address = be32(pb + kPbNext);
        }
    }

    void process_voice(std::uint8_t* pb) {
        Accelerator<WiiMemory>& a = accel_;
        a.format = be16(pb + kPbFormat);
        a.set_start(be32(pb + kPbLoopAddr));
        a.set_end(be32(pb + kPbEndAddr));
        a.set_current(be32(pb + kPbCurAddr));
        for (int i = 0; i < 16; ++i) a.coefs[i] = static_cast<std::int16_t>(be16(pb + kPbCoefs + i * 2));
        a.gain = static_cast<std::int16_t>(be16(pb + kPbGain));
        a.set_pred_scale(be16(pb + kPbPredScale));
        a.yn1 = static_cast<std::int16_t>(be16(pb + kPbYn1));
        a.set_yn2(be16(pb + kPbYn2));

        std::uint16_t last[4];
        for (int i = 0; i < 4; ++i) last[i] = be16(pb + kPbLastSamples + i * 2);
        const auto read = [&] {
            const std::uint16_t v = a.sample();
            if (a.overflow) {
                a.overflow = false;
                end_of_sample(pb);
            }
            last[0] = last[1];
            last[1] = last[2];
            last[2] = last[3];
            last[3] = v;
        };
        if (be16(pb + kPbSrcType) == kSrcNearest) {
            for (std::uint32_t i = 0; i < kFrameSamples; ++i) read();
        } else {
            const std::uint32_t ratio = be32(pb + kPbSrcRatio);
            std::uint32_t position = be16(pb + kPbSrcFrac);
            for (std::uint32_t i = 0; i < kFrameSamples; ++i) {
                position += ratio;
                for (; position >= 0x10000; position -= 0x10000) read();
            }
            put16(pb + kPbSrcFrac, static_cast<std::uint16_t>(position));
        }

        for (int i = 0; i < 4; ++i) put16(pb + kPbLastSamples + i * 2, last[i]);
        put16(pb + kPbCurAddr, static_cast<std::uint16_t>(a.current >> 16));
        put16(pb + kPbCurAddr + 2, static_cast<std::uint16_t>(a.current));
        put16(pb + kPbYn1, static_cast<std::uint16_t>(a.yn1));
        put16(pb + kPbYn2, static_cast<std::uint16_t>(a.yn2));
        put16(pb + kPbPredScale, a.pred_scale);
    }

    // The accelerator's end exception: the address is back at the loop address; a looping
    // voice reloads its loop decoder state, any other stops.
    void end_of_sample(std::uint8_t* pb) {
        Accelerator<WiiMemory>& a = accel_;
        if (be16(pb + kPbLooping) == 0) {
            put16(pb + kPbRunning, 0);
            return;
        }
        a.set_pred_scale(be16(pb + kPbLoopPredScale));
        if (be16(pb + kPbIsStream) != 1) {
            a.yn1 = static_cast<std::int16_t>(be16(pb + kPbLoopYn1));
            a.set_yn2(be16(pb + kPbLoopYn2));
        } else {
            a.set_yn2(static_cast<std::uint16_t>(a.yn2));
        }
    }

    void log_list(std::uint32_t address) {
        ++lists_logged_;
        const std::uint8_t* p = host_.main_memory(address & 0x1FFFFFFFu, list_bytes_);
        if (!p) {
            logf(host_, "DSP: Wii AX: list at %08x outside RAM", address);
            return;
        }
        char line[512];
        int n = std::snprintf(line, sizeof line, "DSP: Wii AX list %08x (%u bytes):", address, list_bytes_);
        for (std::uint32_t i = 0; i + 1 < list_bytes_ && n < static_cast<int>(sizeof line) - 6; i += 2)
            n += std::snprintf(line + n, sizeof line - n, " %04x", (p[i] << 8) | p[i + 1]);
        host_.log(line);
    }

    Host& host_;
    int verbosity_;
    Wait wait_ = Wait::list_length;
    std::uint16_t list_bytes_ = 0;
    int lists_logged_ = 0;
    bool unknown_logged_ = false;
    Accelerator<WiiMemory> accel_;
};

} // namespace

std::unique_ptr<Microcode> create_ax_wii(Host& host, const Options& options) {
    return std::make_unique<AxWii>(host, options);
}

} // namespace starlet::dsp
