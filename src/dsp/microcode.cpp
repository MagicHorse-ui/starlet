#include "starlet/dsp/microcode.hpp"

#include "jaudio.hpp"

#include <cstdarg>
#include <cstdio>

namespace starlet::dsp {

bool Host::dma_from_dsp(std::uint32_t address, const std::uint16_t* words, std::uint32_t count) {
    std::uint8_t* p = main_memory(address, count * 2);
    if (!p) return false;
    for (std::uint32_t i = 0; i < count; ++i) {
        p[i * 2] = static_cast<std::uint8_t>(words[i] >> 8);
        p[i * 2 + 1] = static_cast<std::uint8_t>(words[i]);
    }
    return true;
}

bool Host::read_main(std::uint32_t address, std::uint16_t* words, std::uint32_t count, DmaData) {
    const std::uint8_t* p = main_memory(address & 0x01FFFFFFu, count * 2);
    if (!p) return false;
    for (std::uint32_t i = 0; i < count; ++i) words[i] = static_cast<std::uint16_t>((p[i * 2] << 8) | p[i * 2 + 1]);
    return true;
}

bool Host::write_main(std::uint32_t address, const std::uint16_t* words, std::uint32_t count, DmaData) {
    return dma_from_dsp(address & 0x01FFFFFFu, words, count);
}

std::uint32_t microcode_hash(const std::uint8_t* iram, std::uint32_t size) {
    std::uint32_t h = 2166136261u;
    for (std::uint32_t i = 0; i < size; ++i) {
        h ^= iram[i];
        h *= 16777619u;
    }
    return h;
}

std::unique_ptr<Microcode> create_microcode(std::uint32_t hash, Host& host, const Options& options) {
    switch (hash) {
    case kJaudioEarlyHash:
    case kAnimalCrossingHash: return create_jaudio_early(host, hash, options);
    case kJasystemHash: return create_jasystem(host, options);
    case kWindWakerHash:
    case kPikmin2Hash:
    case kTwilightPrincessHash:
    case kGalaxyHash: return create_jasystem_later(host, hash, options);
    case kAxHash:
    case kAxEarlyHash: return create_ax(host, hash, options);
    case kAxWiiHash: return create_ax_wii(host, options);
    default: return nullptr;
    }
}

void logf(Host& host, const char* format, ...) {
    char line[512];
    va_list args;
    va_start(args, format);
    std::vsnprintf(line, sizeof line, format, args);
    va_end(args);
    host.log(line);
}

} // namespace starlet::dsp
