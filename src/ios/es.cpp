// /dev/es for a disc game: who is running (title ID, data folder) and views of its ticket
// and TMD. Ioctl numbers after WiiBrew's /dev/es page; a view is the record without its
// signature: a ticket view is the ticket's version word and its bytes from the ticket ID
// on, a TMD view the header fields up to the access rights, the title version and content
// count, and each content's ID, index, type and size.
#include "kernel.hpp"

#include <cstdio>
#include <cstring>

namespace starlet::ios {
namespace {

constexpr std::int32_t kEsEInval = -1017;

void be(std::uint8_t* p, std::uint64_t v, int bytes) {
    for (int i = 0; i < bytes; ++i) p[i] = std::uint8_t(v >> (8 * (bytes - 1 - i)));
}
std::uint64_t be64(const std::uint8_t* p) {
    std::uint64_t v = 0;
    for (int i = 0; i < 8; ++i) v = v << 8 | p[i];
    return v;
}

std::vector<std::uint8_t> ticket_view(const std::vector<std::uint8_t>& t) {
    std::vector<std::uint8_t> v(0xD8);
    if (t.size() < 0x2A4) return v;
    v[3] = t[0x1BC];
    std::memcpy(v.data() + 4, t.data() + 0x1D0, 0xD4);
    return v;
}

std::vector<std::uint8_t> tmd_view(const std::vector<std::uint8_t>& t) {
    if (t.size() < 0x1E4) return {};
    std::vector<std::uint8_t> v(t.begin() + 0x180, t.begin() + 0x1D8);
    v.insert(v.end(), t.begin() + 0x1DC, t.begin() + 0x1E0);
    const unsigned n = t[0x1DE] << 8 | t[0x1DF];
    for (unsigned i = 0; i < n && 0x1E4 + 36 * (i + 1) <= t.size(); ++i)
        v.insert(v.end(), t.begin() + 0x1E4 + 36 * i, t.begin() + 0x1E4 + 36 * i + 16);
    return v;
}

class Es final : public Handle {
public:
    Result ioctlv(const Request& r) override {
        const Title& t = title();
        auto out = [&](std::size_t i, const std::vector<std::uint8_t>& data) {
            if (i >= r.io.size() || r.io[i].size < data.size()) return false;
            return write_guest(r.io[i].address, data.data(), static_cast<std::uint32_t>(data.size()));
        };
        auto u64_out = [&](std::size_t i, std::uint64_t v) {
            std::vector<std::uint8_t> b(8);
            be(b.data(), v, 8);
            return out(i, b);
        };
        auto in_title = [&]() -> std::uint64_t {
            const std::uint8_t* p = r.in.empty() ? nullptr : bytes(r.in[0].address, 8);
            return p ? be64(p) : 0;
        };
        switch (r.arg[0]) {
        case 0x07:   // GetDeviceID
            return done(!r.io.empty() && put32(r.io[0], 0x0403AC68) ? kOk : kEsEInval);
        case 0x10:   // GetTitleContentsCount
            return done(!r.io.empty() && put32(r.io[0], t.tmd.size() > 0x1E0 ? (t.tmd[0x1DE] << 8 | t.tmd[0x1DF]) : 0)
                            ? kOk : kEsEInval);
        case 0x12:   // GetViewCount
            return done(!r.io.empty() && put32(r.io[0], in_title() == t.id ? 1 : 0) ? kOk : kEsEInval);
        case 0x13:   // GetViews
            if (in_title() != t.id) return done(kEsEInval);
            return done(out(0, ticket_view(t.ticket)) ? kOk : kEsEInval);
        case 0x14:   // GetTMDViewSize
        case 0x19:   // DIGetTMDViewSize
            if (r.arg[0] == 0x14 && in_title() != t.id) return done(kEsEInval);
            return done(!r.io.empty() && put32(r.io[0], tmd_view(t.tmd).size()) ? kOk : kEsEInval);
        case 0x15:   // GetTMDView
            if (in_title() != t.id) return done(kEsEInval);
            return done(out(0, tmd_view(t.tmd)) ? kOk : kEsEInval);
        case 0x1A:   // DIGetTMDView
            return done(out(0, tmd_view(t.tmd)) ? kOk : kEsEInval);
        case 0x1B:   // DIGetTicketView
            return done(out(0, ticket_view(t.ticket)) ? kOk : kEsEInval);
        case 0x16:   // GetConsumption: no limits
            return done(r.io.size() >= 2 && put32(r.io[1], 0) ? kOk : kEsEInval);
        case 0x1D: {  // GetDataDir
            char dir[30] = {};
            const std::uint64_t id = in_title();
            std::snprintf(dir, sizeof dir, "/title/%08x/%08x/data", unsigned(id >> 32), unsigned(id));
            return done(out(0, std::vector<std::uint8_t>(dir, dir + sizeof dir)) ? kOk : kEsEInval);
        }
        case 0x20:   // GetTitleID
            return done(u64_out(0, t.id) ? kOk : kEsEInval);
        default:
            log("IOS: /dev/es ioctlv %x unknown (%zu in, %zu out)\n", r.arg[0], r.in.size(), r.io.size());
            return done(kEsEInval);
        }
    }
};

struct EsService final : Service {
    std::unique_ptr<Handle> open(const std::string&, std::uint32_t, std::int32_t&) override {
        return std::make_unique<Es>();
    }
};
EsService es_service;

} // namespace

void add_es() { add_service("/dev/es", &es_service); }

} // namespace starlet::ios
