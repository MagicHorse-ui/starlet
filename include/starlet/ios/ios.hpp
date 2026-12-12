#pragma once

// starlet::ios is a high-level IOS: it serves the requests Broadway sends over IPC (open, read,
// write, seek, ioctl, ioctlv on /dev/es, /dev/fs, /dev/di, /dev/stm, /dev/usb/oh1/57e/305 and
// NAND files) with host code. The port owns the IPC registers: it passes each request's
// physical address to submit() and, when the Host's reply() asks, raises the reply and writes it
// with write_reply().

#include "starlet/disc/image.hpp"

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace starlet::ios {

// One Wii Remote with no extension. Buttons are in the order of its input reports.
namespace remote {
enum : std::uint16_t {
    kTwo = 0x0001, kOne = 0x0002, kB = 0x0004, kA = 0x0008, kMinus = 0x0010, kHome = 0x0080,
    kLeft = 0x0100, kRight = 0x0200, kDown = 0x0400, kUp = 0x0800, kPlus = 0x1000,
};
}
struct Remote {
    bool connected = false;
    std::uint16_t buttons = 0;
    bool shaking = false;
};

class Host {
public:
    virtual ~Host() = default;
    // Guest memory at a physical address (MEM1 or MEM2), or null when [physical, physical+size)
    // is outside it.
    virtual std::uint8_t* memory(std::uint32_t physical, std::uint32_t size) = 0;
    // IOS is about to write [physical, physical+size) as a DMA would.
    virtual void before_write(std::uint32_t, std::uint32_t) {}
    // Runs run after delay_ns of console time, on the thread that calls submit().
    virtual void schedule(std::uint64_t delay_ns, std::function<void()> run) = 0;
    // A request is finished; the port hands it to Broadway in order, calling write_reply() first.
    virtual void reply(std::uint32_t request) = 0;
    virtual Remote remote(int) { return {}; }
    virtual void log(const char* line) = 0;
};

// The disc title that runs: its ID, group and the DATA partition's ticket and TMD.
struct Title {
    std::uint64_t id = 0;
    std::uint16_t group = 0;
    std::uint64_t partition = 0;   // the DATA partition's disc offset
    std::vector<std::uint8_t> ticket, tmd;
    // The IOS the title asks for (IOS53: 53).
    std::uint32_t ios() const;
};
// Throws disc::DiscError when the disc has no readable DATA partition.
Title read_title(disc::DiscImage& image);

struct Config {
    // Host folder for the NAND. The running title's data folder is kept in data/ and /tmp in
    // tmp/, as starlet::nand keeps them; every other NAND path mirrors the NAND's tree.
    std::string nand;
    Title title;
    disc::DiscImage* disc = nullptr;      // unencrypted reads
    disc::GameVolume* volume = nullptr;   // reads of the DATA partition
    int verbosity = 0;                    // 1: every request, 2: and its arguments
    bool trace_bluetooth = false;
};

// Creates the NAND folders and the system files a game reads (SYSCONF, setting.txt) when
// missing. Throws std::runtime_error when the folder cannot be used.
void start(Host&, Config);
// Drops every open descriptor and pending request. Callbacks the Host still holds must not run.
void stop() noexcept;

void submit(std::uint32_t request);
void write_reply(std::uint32_t request);

// The address the emulated Wii Remote is paired under, as SYSCONF's BT.DINF lists it.
constexpr std::uint8_t kRemoteAddress[6] = {0x00, 0x19, 0x1D, 0x52, 0x4D, 0x01};

} // namespace starlet::ios
