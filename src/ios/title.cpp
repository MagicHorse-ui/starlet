// The DATA partition's ticket and TMD, found through the partition table at 0x40000. Layouts
// after WiiBrew's Wii disc, Ticket and Title metadata pages.
#include "starlet/ios/ios.hpp"

namespace starlet::ios {
namespace {

std::uint32_t be32(const std::uint8_t* p) {
    return (std::uint32_t(p[0]) << 24) | (std::uint32_t(p[1]) << 16) | (std::uint32_t(p[2]) << 8) | p[3];
}

} // namespace

std::uint32_t Title::ios() const { return tmd.size() >= 0x18C ? be32(&tmd[0x188]) : 0; }

Title read_title(disc::DiscImage& image) {
    std::uint8_t table[0x20];
    image.read(0x40000, table, sizeof table);
    for (int group = 0; group < 4; ++group) {
        const std::uint32_t count = be32(table + 8 * group);
        const std::uint64_t at = std::uint64_t(be32(table + 8 * group + 4)) << 2;
        for (std::uint32_t i = 0; i < count && i < 64; ++i) {
            std::uint8_t entry[8];
            image.read(at + 8 * i, entry, 8);
            if (be32(entry + 4) != 0) continue;
            const std::uint64_t partition = std::uint64_t(be32(entry)) << 2;
            std::uint8_t header[0x2C0];
            image.read(partition, header, sizeof header);
            const std::uint32_t tmd_size = be32(header + 0x2A4);
            const std::uint64_t tmd_at = std::uint64_t(be32(header + 0x2A8)) << 2;
            if (tmd_size < 0x1E4 || tmd_size > 0x49E4) throw disc::DiscError("the DATA partition's TMD is damaged");
            Title title;
            title.partition = partition;
            title.ticket.assign(header, header + 0x2A4);
            title.tmd.resize(tmd_size);
            image.read(partition + tmd_at, title.tmd.data(), tmd_size);
            title.id = std::uint64_t(be32(&title.tmd[0x18C])) << 32 | be32(&title.tmd[0x190]);
            title.group = static_cast<std::uint16_t>(title.tmd[0x198] << 8 | title.tmd[0x199]);
            return title;
        }
    }
    throw disc::DiscError("the disc has no DATA partition");
}

} // namespace starlet::ios
