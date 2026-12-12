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
    std::vector<std::uint8_t> main;
    std::vector<std::uint8_t> mem2;
    std::vector<std::uint8_t> aram_bytes = std::vector<std::uint8_t>(kAramBytes);
    Mails mails;
    std::vector<std::string> lines;

    void send_mail(std::uint32_t mail, bool interrupt) override { mails.emplace_back(mail, interrupt); }
    void raise_interrupt() override {}
    void post_interrupt() override {}
    explicit FakeHost(std::uint32_t main_bytes = 0x100000, std::uint32_t mem2_bytes = 0)
        : main(main_bytes), mem2(mem2_bytes) {}

    std::uint8_t* main_memory(std::uint32_t address, std::uint32_t size) override {
        std::vector<std::uint8_t>& m = address >= 0x10000000u ? mem2 : main;
        if (&m == &mem2) address -= 0x10000000u;
        return address < m.size() && size <= m.size() - address ? &m[address] : nullptr;
    }
    const std::uint8_t* aram() override { return aram_bytes.data(); }
    void log(const char* line) override { lines.emplace_back(line); }
    Mails take() { return std::exchange(mails, {}); }

    void put16(std::uint32_t address, std::uint16_t v) {
        std::uint8_t* p = main_memory(address, 2);
        p[0] = static_cast<std::uint8_t>(v >> 8);
        p[1] = static_cast<std::uint8_t>(v);
    }
    void put32(std::uint32_t address, std::uint32_t v) {
        put16(address, static_cast<std::uint16_t>(v >> 16));
        put16(address + 2, static_cast<std::uint16_t>(v));
    }
    std::uint16_t get16(std::uint32_t address) {
        const std::uint8_t* p = main_memory(address, 2);
        return static_cast<std::uint16_t>((p[0] << 8) | p[1]);
    }
    std::uint32_t get32(std::uint32_t address) { return (static_cast<std::uint32_t>(get16(address)) << 16) | get16(address + 2); }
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


// Voices advance through the accelerator: a one-shot stops at its loop address, a looping voice
// wraps, linear SRC reads ratio-many samples, ADPCM skips frame headers, and idle voices stay.
void wii_voices() {
    FakeHost host(0x01800000, 0x04000000);
    const std::uint32_t list = 0x1000, a = 0x2000, b = 0x2100, c = 0x2200, d = 0x2300;
    const std::uint16_t words[] = {0x0, 0x8000, 0x3000, 0x4, 0x8000, 0x2000, 0xE, 0x0};
    for (std::uint32_t i = 0; i < 8; ++i) host.put16(list + i * 2, words[i]);

    const auto voice = [&](std::uint32_t pb, std::uint32_t next, std::uint16_t src, std::uint16_t looping,
                           std::uint16_t format, std::uint32_t loop, std::uint32_t end, std::uint32_t cur) {
        host.put32(pb + 0x00, next);
        host.put16(pb + 0x08, src);
        host.put16(pb + 0x10, 1);
        host.put16(pb + 0x6E, looping);
        host.put16(pb + 0x70, format);
        host.put32(pb + 0x72, loop);
        host.put32(pb + 0x76, end);
        host.put32(pb + 0x7A, cur);
        host.put16(pb + 0x9E, 0x800);
    };
    // PCM16 one-shot in MEM2, nearest; its loop address is a zero buffer in MEM1.
    voice(a, 0x80000000u | b, 2, 0, 0x0A, 0x4000, 0x08000000u + 99, 0x08000000u);
    for (std::uint32_t i = 0; i < 100; ++i) host.put16(0x10000000u + i * 2, static_cast<std::uint16_t>(100 + i));
    // PCM8 looping over ten samples, linear SRC at half rate.
    voice(b, 0x80000000u | c, 1, 1, 0x19, 0x6000, 0x6009, 0x6005);
    host.put32(b + 0xA6, 0x8000);
    host.put16(b + 0xAA, 0x4000);
    // ADPCM, nearest, from the first sample after a frame header; headers count up.
    voice(c, 0x80000000u | d, 2, 0, 0x00, 0xE000, 0xE145, 0xE002);
    for (std::uint32_t k = 0; k < 20; ++k) host.main[0x7000 + k * 8] = static_cast<std::uint8_t>(0x10 + k);
    voice(d, 0, 2, 0, 0x0A, 0, 0x100, 0x12345678);
    host.put16(d + 0x10, 0);

    auto m = create_microcode(kAxWiiHash, host);
    m->start();
    const auto frame = [&] {
        m->mail(0xBABE0010u);
        m->mail(0x80000000u | list);
        m->mail(0xCDD10000u);
    };
    frame();
    check(host.get32(a + 0x7A) == 0x08000000u + 96 && host.get16(a + 0x10) == 1, "ax wii: nearest reads 96 samples");
    check(host.get16(a + 0xAC) == 192 && host.get16(a + 0xB2) == 195, "ax wii: the last four samples are kept");
    check(host.get32(b + 0x7A) == 0x6003 && host.get16(b + 0xAA) == 0x4000 && host.get16(b + 0x10) == 1,
          "ax wii: linear SRC at half rate reads 48 samples and a looping voice wraps");
    check(host.get32(c + 0x7A) == 0xE06E && host.get16(c + 0xA0) == 0x16, "ax wii: ADPCM skips headers and loads their scale");
    check(host.get32(d + 0x7A) == 0x12345678, "ax wii: a stopped voice is left alone");
    frame();
    check(host.get32(a + 0x7A) == 0x4000 && host.get16(a + 0x10) == 0, "ax wii: a one-shot ends on its loop address");
    frame();
    check(host.get32(a + 0x7A) == 0x4000, "ax wii: an ended voice stays");
    check(host.lines.empty(), "ax wii: voices log nothing");
}

} // namespace

int main() {
    coefficients();
    protocol();
    workload();
    wii_protocol();
    wii_voices();
    if (failures) return 1;
    std::printf("dsp ax: ok\n");
    return 0;
}
