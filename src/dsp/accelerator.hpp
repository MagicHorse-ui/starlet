// The audio accelerator, as Dolphin's DSPAccelerator.cpp, over the memory it reads: ARAM on
// the GameCube, main memory on the Wii.
#pragma once

#include "starlet/dsp/microcode.hpp"

#include <cstdint>

namespace starlet::dsp {

struct AramMemory {
    const std::uint8_t* bytes = nullptr;
    std::uint8_t read(std::uint32_t address) const { return bytes[address & (kAramBytes - 1)]; }
};

// Byte addresses with bit 28 set read MEM2, the others MEM1, as Dolphin's ReadARAM in Wii mode.
// Missing memory reads zero.
struct WiiMemory {
    static constexpr std::uint32_t kMem1Bytes = 0x01800000, kMem2Bytes = 0x04000000;
    const std::uint8_t* mem1 = nullptr;
    const std::uint8_t* mem2 = nullptr;
    std::uint8_t read(std::uint32_t address) const {
        if (address & 0x10000000u) return mem2 ? mem2[address & (kMem2Bytes - 1)] : 0;
        address &= 0x01FFFFFFu;
        return mem1 && address < kMem1Bytes ? mem1[address] : 0;
    }
};

template <class Memory>
struct Accelerator {
    Memory memory;
    std::uint32_t start = 0, end = 0, current = 0;
    std::uint16_t format = 0, pred_scale = 0;
    std::int16_t gain = 0, yn1 = 0, yn2 = 0;
    std::int16_t coefs[16] = {};
    bool stopped = false;
    // The end-of-sample exception, for the caller to take before the next read.
    bool overflow = false;

    std::uint8_t read(std::uint32_t address) const { return memory.read(address); }
    void set_start(std::uint32_t a) { start = a & 0x3FFFFFFF; }
    void set_end(std::uint32_t a) { end = a & 0x3FFFFFFF; }
    void set_current(std::uint32_t a) { current = a & 0xBFFFFFFF; }
    void set_yn2(std::uint16_t v) {
        yn2 = static_cast<std::int16_t>(v);
        stopped = false;
    }
    void set_pred_scale(std::uint16_t v) { pred_scale = v & 0x7F; }

    std::uint16_t current_sample() const {
        switch (format & 3) {
        case 0: {
            const std::uint16_t v = read(current >> 1);
            return (current & 1) ? (v & 0xF) : (v >> 4);
        }
        case 1: return read(current);
        case 2: return static_cast<std::uint16_t>((read(current * 2) << 8) | read(current * 2 + 1));
        default: return 0;
        }
    }

    std::uint16_t sample() {
        if (stopped) return 0;
        const std::uint16_t decode = (format >> 2) & 3;
        std::int16_t raw = (decode == 1 || decode == 3) ? 0 : static_cast<std::int16_t>(current_sample());
        const int idx = (pred_scale >> 4) & 7;
        const std::int32_t coef1 = coefs[idx * 2], coef2 = coefs[idx * 2 + 1];
        std::uint16_t val = 0;
        std::uint8_t step = 0;
        if (decode == 0) {
            raw &= 0xF;
            const int scale = 1 << (pred_scale & 0xF);
            if (raw >= 8) raw -= 16;
            std::int32_t v = scale * raw + ((0x400 + coef1 * yn1 + coef2 * yn2) >> 11);
            v = v > 0x7FFF ? 0x7FFF : v < -0x8000 ? -0x8000 : v;
            val = static_cast<std::uint16_t>(v);
            step = 2;
            yn2 = yn1;
            yn1 = static_cast<std::int16_t>(val);
            current += 1;
            if ((end & 0xF) == 0 && current == end) {
                current = start + 1;
            } else if ((end & 0xF) == 1 && current == end - 1) {
                current = start;
            } else if ((current & 15) == 0) {
                pred_scale = read((current & ~15u) >> 1);
                current += 2;
                step += 2;
            }
        } else {
            int shift = 0;
            switch ((format >> 4) & 3) {
            case 0: shift = 11; break;
            case 1: shift = 0; break;
            case 2: shift = 16; break;
            default: break;
            }
            const std::int32_t v = ((static_cast<std::int32_t>(gain) * raw) >> shift) +
                                   (((coef1 * yn1) >> shift) + ((coef2 * yn2) >> shift));
            val = static_cast<std::uint16_t>(v);
            yn2 = yn1;
            yn1 = static_cast<std::int16_t>(val);
            step = 2;
            if (decode != 1) current += 1;
        }
        if (current == end + step - 1) {
            current = start;
            stopped = true;
            overflow = true;
        }
        set_current(current);
        return val;
    }
};

} // namespace starlet::dsp
