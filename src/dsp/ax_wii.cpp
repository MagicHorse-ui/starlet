// The Wii SDK's AX microcode, at the mailbox only: it greets, takes command lists and answers
// each as the microcode does, but renders nothing, so the CPU's audio frames run on silence.
// The mails are the GameCube AX microcode's (ax.cpp): DCD10000 greets; a list is BABE plus its
// length in bytes, then its address; the list's end answers DCD10002 and waits for one mail
// whose low half picks the next step: 0 resumes (DCD10001), 3 waits for the next list.
#include "jaudio.hpp"

#include <cstdint>
#include <cstdio>

namespace starlet::dsp {
namespace {

class AxWii final : public Microcode {
public:
    AxWii(Host& host, const Options& options) : host_(host), verbosity_(options.verbosity) {}
    const char* name() const override { return "AX (Wii), silent"; }

    void start() override {
        wait_ = Wait::list_length;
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
};

} // namespace

std::unique_ptr<Microcode> create_ax_wii(Host& host, const Options& options) {
    return std::make_unique<AxWii>(host, options);
}

} // namespace starlet::dsp
