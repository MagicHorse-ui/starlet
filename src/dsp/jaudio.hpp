#pragma once

#include "starlet/dsp/microcode.hpp"

#include <memory>

namespace starlet::dsp {

// The early JAudio microcode: Luigi's Mansion's or Animal Crossing's, by IRAM hash (jaudio_early.cpp).
std::unique_ptr<Microcode> create_jaudio_early(Host&, std::uint32_t hash, const Options&);
// JASystem microcode as Super Mario Sunshine uploads it (jasystem.cpp).
std::unique_ptr<Microcode> create_jasystem(Host&, const Options&);
// The later JASystem microcode: The Wind Waker's, Pikmin 2's, Twilight Princess's or Galaxy's, by
// IRAM hash (jasystem_later.cpp).
std::unique_ptr<Microcode> create_jasystem_later(Host&, std::uint32_t hash, const Options&);
// The SDK's AX microcode or its early version, by IRAM hash (ax.cpp).
std::unique_ptr<Microcode> create_ax(Host&, std::uint32_t hash, const Options&);
// The Wii SDK's AX microcode: voice positions advance, nothing is mixed (ax_wii.cpp).
std::unique_ptr<Microcode> create_ax_wii(Host&, const Options&);

#if defined(__GNUC__)
__attribute__((format(printf, 2, 3)))
#endif
void logf(Host&, const char* format, ...);

} // namespace starlet::dsp
