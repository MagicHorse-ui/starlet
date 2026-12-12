#include "starlet/dsp/coef_rom.hpp"
#include "starlet/dsp/microcode.hpp"

#include <cstdio>
#include <string>
#include <utility>
#include <vector>

using namespace starlet::dsp;

namespace {

int failures = 0;
void check(bool ok, const char* what) {
    if (!ok) {
        std::fprintf(stderr, "FAIL: %s\n", what);
        ++failures;
    }
}

using Mails = std::vector<std::pair<std::uint32_t, bool>>;

struct FakeHost : Host {
    std::vector<std::uint8_t> main = std::vector<std::uint8_t>(0x100000);
    std::vector<std::uint8_t> aram_bytes = std::vector<std::uint8_t>(kAramBytes);
    Mails mails;
    std::vector<std::string> lines;

    void send_mail(std::uint32_t mail, bool interrupt) override { mails.emplace_back(mail, interrupt); }
    void raise_interrupt() override {}
    void post_interrupt() override {}
    std::uint8_t* main_memory(std::uint32_t address, std::uint32_t size) override {
        return address < main.size() && size <= main.size() - address ? &main[address] : nullptr;
    }
    const std::uint8_t* aram() override { return aram_bytes.data(); }
    void log(const char* line) override { lines.emplace_back(line); }
    Mails take() { return std::exchange(mails, {}); }

    void put16(std::uint32_t address, std::uint16_t v) {
        main[address] = static_cast<std::uint8_t>(v >> 8);
        main[address + 1] = static_cast<std::uint8_t>(v);
    }
    void put32(std::uint32_t address, std::uint32_t v) {
        put16(address, static_cast<std::uint16_t>(v >> 16));
        put16(address + 2, static_cast<std::uint16_t>(v));
    }
};

void coefficients() {
    std::uint8_t bytes[kCoefRomWords * 2];
    for (std::uint32_t i = 0; i < kCoefRomWords; ++i) {
        bytes[i * 2] = static_cast<std::uint8_t>(static_cast<std::uint16_t>(coef_rom()[i]) >> 8);
        bytes[i * 2 + 1] = static_cast<std::uint8_t>(coef_rom()[i]);
    }
    check(microcode_hash(bytes, sizeof bytes) == 0x497DE88Eu, "coef ROM: equals Dolphin's dsp_coef.bin");
}

void protocol() {
    FakeHost host;
    auto m = create_microcode(kAxHash, host);
    check(m && std::string(m->name()) == "AX", "ax: the AX hash selects the model");
    m->start();
    check(host.take() == Mails{{0xDCD10000u, true}}, "ax: boots with DCD10000");
    host.put16(0x1000, 0xA);
    host.put16(0x1002, 0xF);
    m->mail(0xBABE0004u);
    check(host.take().empty(), "ax: a list waits for its address");
    m->mail(0x00001000u);
    check(host.take() == Mails{{0xDCD10002u, true}}, "ax: command F ends the list with DCD10002");
    m->mail(0xCDD10000u);
    check(host.take() == Mails{{0xDCD10001u, true}}, "ax: resume 0 answers DCD10001");
    host.put16(0x1000, 0x14);
    m->mail(0xBABE0002u);
    m->mail(0x00001000u);
    check(host.take() == Mails{{0xBAAD0014u, false}}, "ax: an unknown command sends BAAD and stops");
    m->mail(0xBABE0004u);
    m->mail(0x00001000u);
    check(host.take().empty() && host.lines.empty(), "ax: a stopped microcode ignores mails");
}

// One voice of PCM16 from ARAM, resampled, ramped, low-passed and mixed to main and aux A,
// then the aux round trip, compressor and output, over several frames.
void workload() {
    FakeHost host;
    std::uint32_t state = 0x2468;
    for (std::uint32_t i = 0; i < 0x10000; ++i) {
        state = state * 1664525u + 1013904223u;
        host.aram_bytes[i] = static_cast<std::uint8_t>(state >> 12);
    }
    constexpr std::uint32_t list = 0x1000, studio = 0x1800, pb = 0x2000, updates = 0x2400, gains = 0x3000;
    constexpr std::uint32_t aux_send = 0x10000, aux_receive = 0x11000, sbuffer = 0x12000, output = 0x13000;
    for (std::uint32_t bus = 0; bus < 9; ++bus) {
        host.put32(studio + bus * 6, 0x1000u * bus);
        host.put16(studio + bus * 6 + 4, static_cast<std::uint16_t>(bus * 3));
    }
    for (std::uint32_t i = 0; i < 0x780; i += 2) host.put16(aux_receive + i, static_cast<std::uint16_t>(i * 37));
    for (std::uint32_t i = 0; i < 0x1000; i += 2) host.put16(gains + i, static_cast<std::uint16_t>(0x6000 + i));
    const auto field = [&](std::uint32_t word, std::uint16_t v) { host.put16(pb + word * 2, v); };
    const auto field32 = [&](std::uint32_t word, std::uint32_t v) { host.put32(pb + word * 2, v); };
    field32(0x02, pb);
    field(0x06, 0x0033);
    field(0x07, 1);
    for (std::uint32_t w : {0x09u, 0x0Bu, 0x0Du, 0x0Fu}) {
        field(w, 0x3000);
        field(w + 1, 0x0010);
    }
    field32(0x27, updates);
    field(0x22, 1);
    host.put16(updates, 0x32);
    host.put16(updates + 2, 0x5000);
    field(0x32, 0x4000);
    field(0x37, 1);
    field(0x38, 0x000A);
    field32(0x3B, 0x3000);
    field(0x4F, 0x0800);
    field32(0x53, 0x00012000);
    field(0x5D, 1);
    field(0x5F, 0x6000);
    field(0x60, 0x2000);
    const std::uint16_t words[] = {
        0x0, static_cast<std::uint16_t>(studio >> 16), static_cast<std::uint16_t>(studio),
        0x2, 0, static_cast<std::uint16_t>(pb), 0x3,
        0x4, static_cast<std::uint16_t>(aux_send >> 16), static_cast<std::uint16_t>(aux_send),
        static_cast<std::uint16_t>(aux_receive >> 16), static_cast<std::uint16_t>(aux_receive),
        0x12, 0x2000, 0x0004, static_cast<std::uint16_t>(gains >> 16), static_cast<std::uint16_t>(gains),
        0xE, static_cast<std::uint16_t>(sbuffer >> 16), static_cast<std::uint16_t>(sbuffer),
        static_cast<std::uint16_t>(output >> 16), static_cast<std::uint16_t>(output), 0xF};
    for (std::uint32_t i = 0; i < sizeof words / sizeof words[0]; ++i) host.put16(list + i * 2, words[i]);

    auto m = create_microcode(kAxHash, host);
    m->start();
    for (int frame = 0; frame < 8; ++frame) {
        m->mail(0xBABE0000u | static_cast<std::uint32_t>(sizeof words));
        m->mail(list);
        m->mail(0xCDD10000u);
    }
    const Mails mails = host.take();
    bool acks = mails.size() == 17;
    for (std::size_t i = 1; acks && i < mails.size(); ++i)
        acks = mails[i] == std::make_pair(i % 2 ? 0xDCD10002u : 0xDCD10001u, true);
    const std::uint32_t got = microcode_hash(host.main.data(), static_cast<std::uint32_t>(host.main.size()));
    const std::uint32_t expected = 0x9DDD6E74u;  // Dolphin's LLE leaves the same memory
    if (got != expected) std::fprintf(stderr, "ax workload hash %08x, expected %08x\n", got, expected);
    check(acks && got == expected && host.lines.empty(), "ax: the workload renders as before");
}

void wii_protocol() {
    FakeHost host;
    auto m = create_microcode(kAxWiiHash, host);
    check(m && std::string(m->name()) == "AX (Wii), silent", "ax wii: the Wii AX hash selects the model");
    m->start();
    check(host.take() == Mails{{0xDCD10000u, true}}, "ax wii: boots with DCD10000");
    m->mail(0xBABE0040u);
    check(host.take().empty(), "ax wii: a list waits for its address");
    m->mail(0x80001000u);
    check(host.take() == Mails{{0xDCD10002u, true}}, "ax wii: a list answers DCD10002");
    m->mail(0xCDD10000u);
    check(host.take() == Mails{{0xDCD10001u, true}}, "ax wii: resume 0 answers DCD10001");
    m->mail(0xBABE0040u);
    m->mail(0x80001000u);
    host.take();
    m->mail(0xCDD10003u);
    check(host.take().empty(), "ax wii: resume 3 waits for the next list");
    m->mail(0xBABE0040u);
    m->mail(0x80001000u);
    check(host.take() == Mails{{0xDCD10002u, true}}, "ax wii: the next list is taken");
    m->mail(0xCDD10001u);
    m->mail(0xBABE0040u);
    m->mail(0x80001000u);
    check(host.take().empty() && host.lines.size() == 1, "ax wii: an unknown resume mail stalls it");
    FakeHost other;
    auto n = create_microcode(kAxWiiHash, other);
    n->start();
    other.take();
    n->mail(0x12345678u);
    n->mail(0xBABE0040u);
    check(other.take().empty() && other.lines.size() == 1, "ax wii: a list must start with BABE");
}

} // namespace

int main() {
    coefficients();
    protocol();
    workload();
    wii_protocol();
    if (failures) return 1;
    std::printf("dsp ax: ok\n");
    return 0;
}
