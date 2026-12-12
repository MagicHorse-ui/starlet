// /dev/di: the drive as IOS offers it. The command is the first byte of the 0x20-byte input;
// reads are of the open partition's decrypted data at offset << 2. Results are the drive's
// (1 for success). Command numbers after WiiBrew's /dev/di page.
#include "kernel.hpp"

#include <algorithm>
#include <vector>

namespace starlet::ios {
namespace {

// Results: success, drive error (the error is read with RequestError), and IOS's own refusal of
// an argument (a buffer too small).
constexpr std::int32_t kDiOk = 1, kDiError = 2, kDiSecurityError = 0x20;

class Drive final : public Handle {
public:
    Result ioctl(const Request& r) override {
        const std::uint32_t in = r.arg[1], out = r.arg[3], out_size = r.arg[4];
        const std::uint32_t command = load32(in) >> 24;
        switch (command) {
        case 0x12: {   // Inquiry: revision, device code, release date
            std::uint8_t info[32] = {0x00, 0x02, 0x00, 0x00, 0x20, 0x08, 0x08, 0x07};
            write_guest(out, info, std::min<std::uint32_t>(out_size, 32));
            return done(kDiOk);
        }
        case 0x70: {   // ReadDiskID
            std::uint8_t id[32];
            if (!disc_read(0, id, sizeof id) || !write_guest(out, id, std::min<std::uint32_t>(out_size, 32)))
                return done(kDiError);
            return done(kDiOk, 1000000);
        }
        case 0x71:     // Read, in the open partition
        case 0x8D: {   // UnencryptedRead, of the disc
            const std::uint32_t length = load32(in + 4);
            const std::uint64_t offset = std::uint64_t(load32(in + 8)) << 2;
            std::uint8_t* p = length <= out_size ? bytes(out, length) : nullptr;
            if (!p) {
                log("IOS: /dev/di read of %x bytes into %08x+%x refused\n", length, out, out_size);
                return done(kDiSecurityError);
            }
            host().before_write(out, length);
            const bool ok = command == 0x71 ? partition_read(offset, p, length) : disc_read(offset, p, length);
            if (!ok) {
                log("IOS: /dev/di read %llx+%x into %08x failed\n", (unsigned long long)offset, length, out);
                error_ = kBlockOutOfRange;
                return done(kDiError);
            }
            return done(kDiOk, read_time(offset, length));
        }
        case 0xE0:     // RequestError
            if (out_size >= 4) put32({out, out_size}, error_);
            error_ = 0;
            return done(kDiOk);
        case 0xDA: {   // ReadDiskBca: a retail disc's is zero but for a 1 at 0x33, which games check
            std::uint8_t bca[0x40] = {};
            bca[0x33] = 1;
            if (out_size < sizeof bca || !write_guest(out, bca, sizeof bca)) return done(kDiError);
            return done(kDiOk);
        }
        case 0xA4:     // ReportKey: a Wii drive refuses DVD-Video commands, and the SDK's disc check needs that
            error_ = kInvalidCommand;
            return done(kDiError);
        case 0x7A:     // GetCoverRegister: closed
        case 0x95:     // GetStatusRegister
        case 0x96:     // GetControlRegister
            if (out_size >= 4) put32({out, out_size}, 0);
            return done(kDiOk);
        case 0x88:     // GetCoverStatus: disc in, cover closed
            if (out_size >= 4) put32({out, out_size}, 2);
            return done(kDiOk);
        case 0x7E:     // NotifyReset
        case 0x86:     // ClearCoverInterrupt
        case 0x8A:     // Reset
        case 0x8C:     // ClosePartition
        case 0x8E:     // EnableDVDVideo
        case 0xAB:     // Seek
        case 0xE3:     // StopMotor
        case 0xE4:     // AudioBufferConfig
            return done(kDiOk);
        default:
            log("IOS: /dev/di command %02x unknown\n", command);
            error_ = kInvalidCommand;
            return done(kDiError);
        }
    }
    Result ioctlv(const Request& r) override {
        const std::uint32_t command = r.in.empty() ? 0 : load32(r.in[0].address) >> 24;
        if (command == 0x8B) {   // OpenPartition: the DATA partition is the only one served
            const std::uint64_t partition = std::uint64_t(load32(r.in[0].address + 4)) << 2;
            const std::vector<std::uint8_t>& tmd = title().tmd;
            if (partition != title().partition) {
                log("IOS: /dev/di: partition at %llx not served\n", static_cast<unsigned long long>(partition));
                error_ = kBlockOutOfRange;
                return done(kDiError);
            }
            if (r.in[0].size < 0x20 || r.io.empty() || r.io[0].size < tmd.size() ||
                !write_guest(r.io[0].address, tmd.data(), static_cast<std::uint32_t>(tmd.size())))
                return done(kDiSecurityError);
            if (r.io.size() > 1) put32(r.io[1], 0);
            return done(kDiOk, 1000000);
        }
        log("IOS: /dev/di ioctlv %02x unknown\n", command);
        return done(kDiError);
    }

private:
    // As the GameCube drive (di.cpp): a seek when the read does not continue the last one,
    // then about 3 MB/s.
    static constexpr std::uint32_t kInvalidCommand = 0x052000, kBlockOutOfRange = 0x052100;
    std::uint32_t error_ = 0;

    std::uint64_t read_time(std::uint64_t offset, std::uint32_t size) {
        std::uint64_t ns = 0;
        if (offset != head_) ns += (offset > head_ ? offset - head_ : head_ - offset) > 0x4000000 ? 120000000 : 60000000;
        ns += std::uint64_t(size) * 1000000000ull / 3000000ull;
        head_ = offset + size;
        return std::max<std::uint64_t>(ns, 50000);
    }
    std::uint64_t head_ = 0;
};

struct DriveService final : Service {
    std::unique_ptr<Handle> open(const std::string&, std::uint32_t, std::int32_t&) override {
        return std::make_unique<Drive>();
    }
};
DriveService drive_service;

} // namespace

void add_di() { add_service("/dev/di", &drive_service); }

} // namespace starlet::ios
