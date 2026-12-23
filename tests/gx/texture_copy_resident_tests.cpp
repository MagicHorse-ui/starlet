#include "starlet/gx/texture.hpp"
#include "starlet/gx/texture_copy.hpp"

#include <cstdint>
#include <cstring>
#include <iostream>
#include <random>
#include <stdexcept>
#include <string>

using namespace starlet::gx;
namespace {
void require(bool condition, const std::string& message) { if (!condition) throw std::runtime_error(message); }
// Copy destinations keep GX's 32-byte alignment; returns the aligned start of bytes.
std::uint8_t* aligned(std::vector<std::uint8_t>& bytes) {
    const auto offset = (32 - reinterpret_cast<std::uintptr_t>(bytes.data()) % 32) % 32;
    return bytes.data() + offset;
}
struct Memory final : MemoryReader {
    std::vector<std::uint8_t> bytes;
    bool copy(std::uint32_t address, std::uint8_t* destination, std::size_t size) override {
        if (address != 0x10000 || size > bytes.size()) return false;
        std::memcpy(destination, bytes.data(), size); return true;
    }
};
struct Sink final : CommandSink {
    bool draw(const State&, const Draw&, MemoryReader&) override { return true; }
    bool bp_write(const State&, std::uint8_t, std::uint32_t) override { return true; }
    bool invalidate_vertices() override { return true; }
};
// Decodes encoded copy bytes through the ordinary texture path.
std::vector<std::uint8_t> sample(const TextureCopy& p, const std::vector<std::uint8_t>& bytes) {
    Memory memory; memory.bytes = bytes; Sink sink; Decoder decoder(memory, sink);
    auto bp = [&](unsigned reg, std::uint32_t value) {
        require(decoder.write_u8(0x61) && decoder.write_u32((reg << 24) | value), "bp");
    };
    bp(0x80, 0); bp(0x84, 0);
    bp(0x88, unsigned(p.destination_width() - 1) | (unsigned(p.destination_height() - 1) << 10) | (texture_copy_sample_format(p) << 20));
    bp(0x94, 0x10000 >> 5);
    const auto captured = capture_texture(decoder.state(), 0, memory);
    require(bool(captured), captured.message);
    return captured.snapshot->levels()[0].rgba;
}
// An I8 lookup taller than the copy it starts at: the copy's texels over the rows memory holds
// after the copy, as the CPU path decodes them once the copy is written to memory.
void copy_tail() {
    std::mt19937 random(11);
    unsigned cases = 0;
    for (unsigned format : {1u, 8u, 9u, 10u}) for (bool rgba6 : {false, true}) for (unsigned extra : {4u, 8u, 24u}) {
        TextureCopy p;
        p.format = format; p.rgba6 = rgba6; p.luminance = format == 1;
        p.width = 16; p.height = 8; p.stride = 64;
        std::vector<std::uint8_t> rgba(std::size_t(p.width) * p.height * 4);
        for (auto& v : rgba) v = static_cast<std::uint8_t>(random());
        if (rgba6) for (auto& v : rgba) v = static_cast<std::uint8_t>((v & 0xfc) | (v >> 6));
        const auto size = texture_copy_bytes(p);
        TextureDescriptor d;
        d.format = TextureFormat::i8; d.width = 16; d.height = std::uint16_t(8 + extra); d.address = 0x10000;
        require(texture_copy_extends(p, d, 1) && !texture_copy_extends(p, d, 2), "the lookup extends the copy");
        const auto tail_bytes = texture_copy_tail_bytes(p, d);
        require(tail_bytes == extra / 4 * 64, "tail size");
        std::vector<std::uint8_t> storage(size + tail_bytes + 63), memory_bytes(size + tail_bytes);
        auto* encoded = aligned(storage);
        encode_texture_copy(p, {rgba.data(), rgba.size()}, encoded, size);
        std::copy(encoded, encoded + size, memory_bytes.begin());
        for (std::size_t i = size; i < memory_bytes.size(); ++i) memory_bytes[i] = static_cast<std::uint8_t>(random());
        // CPU path: the whole texture decoded from memory.
        Memory memory; memory.bytes = memory_bytes; Sink sink; Decoder decoder(memory, sink);
        auto bp = [&](unsigned reg, std::uint32_t value) { require(decoder.write_u8(0x61) && decoder.write_u32((reg << 24) | value), "bp"); };
        bp(0x80, 0); bp(0x84, 0);
        bp(0x88, unsigned(d.width - 1) | (unsigned(d.height - 1) << 10) | (1u << 20));
        bp(0x94, 0x10000 >> 5);
        const auto captured = capture_texture(decoder.state(), 0, memory);
        require(bool(captured), captured.message);
        // GPU plan: the copy's texels, then the decoded tail.
        auto plan = decode_texture_copy(p, {rgba.data(), rgba.size()});
        const auto tail = decode_texture_copy_tail(p, d, {memory_bytes.data() + size, tail_bytes});
        plan.insert(plan.end(), tail.begin(), tail.end());
        require(plan == captured.snapshot->levels()[0].rgba, "the GPU plan matches the CPU path, format " + std::to_string(format));
        ++cases;
    }
    require(cases == 24, "tail case count");
    TextureCopy p; p.format = 8; p.width = 16; p.height = 8; p.stride = 64;
    TextureDescriptor d; d.format = TextureFormat::i8; d.width = 16; d.height = 16;
    require(texture_copy_extends(p, d, 1), "baseline");
    auto refused = [&](TextureCopy q, TextureDescriptor e, unsigned levels) { return !texture_copy_extends(q, e, levels); };
    auto wide = d; wide.width = 24;
    auto short_ = d; short_.height = 8;
    auto other = d; other.format = TextureFormat::ia8;
    auto uneven = d; uneven.height = 18;
    auto stride = p; stride.stride = 96;
    auto alpha = p; alpha.format = 7;
    auto rgb = p; rgb.format = 4;
    require(refused(p, wide, 1) && refused(p, short_, 1) && refused(p, other, 1) && refused(p, uneven, 1) && refused(stride, d, 1) &&
            refused(alpha, d, 1) && refused(rgb, d, 1), "lookups that are not a plain extension are refused");
}
void formats() {
    std::mt19937 random(7);
    unsigned cases = 0;
    for (unsigned format : {0u, 1u, 2u, 3u, 4u, 5u, 6u, 7u, 8u, 9u, 10u, 11u, 12u}) for (unsigned variant = 0; variant < 3; ++variant)
    for (bool half : {false, true}) for (bool rgba6 : {false, true}) {
        const bool depth_format = format == 1 || format == 3 || format == 6 || (format >= 8 && format <= 12);
        TextureCopy p;
        p.format = format; p.half_scale = half; p.rgba6 = rgba6;
        p.luminance = format <= 3 && variant != 2; p.depth = depth_format && variant == 2;
        p.x = 8; p.y = 4; p.width = 24 + 8 * variant; p.height = 12 + 4 * variant;
        const auto tile_bytes = format == 6 ? 64u : 32u, tile_width = format <= 2 || (format >= 7 && format <= 10) ? 8u : 4u;
        p.stride = ((p.destination_width() + tile_width - 1) / tile_width) * tile_bytes + 32 * variant;
        std::vector<std::uint8_t> rgba(std::size_t(p.width) * p.height * 4);
        for (auto& v : rgba) v = static_cast<std::uint8_t>(random());
        if (rgba6) for (auto& v : rgba) v = static_cast<std::uint8_t>((v & 0xfc) | (v >> 6));
        // Depth reads back as its high, middle and low bytes with an opaque alpha.
        if (p.depth) for (std::size_t i = 3; i < rgba.size(); i += 4) rgba[i] = 255;
        const auto size = texture_copy_bytes(p);
        const auto capacity = size + 64;
        std::vector<std::uint8_t> encoded_storage(capacity + 31, 0x5a), stored_storage(capacity + 31, 0x5a);
        auto* encoded = aligned(encoded_storage);
        auto* stored = aligned(stored_storage);
        encode_texture_copy(p, {rgba.data(), rgba.size()}, encoded, capacity);
        const auto decoded = decode_texture_copy(p, {rgba.data(), rgba.size()});
        store_texture_copy(p, {decoded.data(), decoded.size()}, stored, capacity);
        const auto name = "format " + std::to_string(format) + " variant " + std::to_string(variant) +
                          " half " + std::to_string(half) + " rgba6 " + std::to_string(rgba6);
        require(std::memcmp(stored, encoded, capacity) == 0, name + ": stored bytes differ from encoder");
        // Sampling sees the copy as a texture only when its stride is the natural tile-row size.
        if (variant == 0)
            require(sample(p, {encoded, encoded + capacity}) == decoded, name + ": decoded texels differ from texture sampling");
        ++cases;
    }
    require(cases == 156, "case count");
}
// Twilight Princess's half-size depth copy for depth of field and heat haze: GX_TF_Z16 from an RGBA6 EFB.
void z16_plan() {
    Memory memory; Sink sink; Decoder decoder(memory, sink);
    require(decoder.write_u8(0x61) && decoder.write_u32(0x43000041u), "pixel format");
    TextureCopyRegisters r;
    r.source = 0x49000000u; r.size = 0x4a000000u | (447u << 10) | 607u; r.stride = 0x4d000000u | 0x4cu;
    r.command = 0x52010238u; r.depth = true;
    const auto p = plan_texture_copy(decoder.state(), r, false);
    require(p.format == 11 && p.depth && p.half_scale && p.rgba6 && p.destination_width() == 304 && p.destination_height() == 224,
            "Z16 depth copy plan");
    r.command = 0x52010240u; // RGB565 has no depth encoding.
    bool refused = false;
    try { plan_texture_copy(decoder.state(), r, false); } catch (const std::exception&) { refused = true; }
    require(refused, "depth copy to RGB565 is refused");
    // The SDK switches the PE to Z24 for a depth copy and back afterwards.
    require(decoder.write_u8(0x61) && decoder.write_u32(0x43000043u), "Z24 pixel format");
    r.command = 0x52010238u;
    const auto z = plan_texture_copy(decoder.state(), r, false);
    require(z.depth && !z.rgba6 && z.format == 11, "depth copy plans under the SDK's Z24 pixel format");
    r.depth = false; r.command = 0x52010260u; refused = false;
    try { plan_texture_copy(decoder.state(), r, false); } catch (const std::exception&) { refused = true; }
    require(refused, "color copy under Z24 is refused");
}
// Luigi's Mansion copies the shower curtain's shadow in the upstairs bathroom as IA4 intensity.
void intensity_plans() {
    Memory memory; Sink sink; Decoder decoder(memory, sink);
    TextureCopyRegisters r{};
    r.source = 0x49000000u; r.size = 0x4a000000u | (3u << 10) | 7u; r.stride = 0x4d000002u;
    const std::vector<std::uint8_t> white(8 * 4 * 4, 255);
    for (unsigned format : {2u, 3u}) {
        r.command = 0x52018000u | (format << 4);
        const auto p = plan_texture_copy(decoder.state(), r, false);
        require(p.format == format && p.luminance && texture_copy_sample_format(p) == format, "intensity copy plan");
        alignas(32) std::array<std::uint8_t, 64> encoded{};
        encode_texture_copy(p, {white.data(), white.size()}, encoded.data(), encoded.size());
        // Video-range white is 235; the RGB8 EFB's alpha is opaque.
        require(encoded[0] == (format == 2 ? 0xfe : 0xff) && (format == 2 || encoded[1] == 235), "alpha comes first, then intensity");
    }
    r.command = 0x52018000u | (4u << 4);
    bool refused = false;
    try { plan_texture_copy(decoder.state(), r, false); } catch (const std::exception&) { refused = true; }
    require(refused, "RGB565 has no intensity copy");
}
// Pikmin 2's ShadowCylinder2 passes its bottom-right corner as the size: in the lower
// split-screen view that is 608x448 from row 224. The rectangle is cut to the EFB's last row
// and reads the rows below the frame from the strip.
void clipped_plan() {
    Memory memory; Sink sink; Decoder decoder(memory, sink);
    TextureCopyRegisters r{};
    r.source = 0x49000000u | (224u << 10); r.size = 0x4a000000u | (447u << 10) | 607u; r.stride = 0x4d000000u | 38u;
    r.command = 0x52010270u; // R8, half scale.
    const auto p = plan_texture_copy(decoder.state(), r, false);
    require(p.y == 224 && p.width == 608 && p.height == EfbLayout::rows - 224 && !p.strip && p.split, "rectangle cut to the EFB's bottom");
    require(p.destination_width() == 304 && p.destination_height() == (EfbLayout::rows - 224) / 2, "destination keeps the covered rows");
    // A clearing copy across the frame's last row clears both targets' parts.
    r.source = 0x49000000u; r.size = 0x4a000000u | (511u << 10) | 511u; r.stride = 0x4d000000u | 64u; r.command = 0x52010808u;
    const auto goop = plan_texture_copy(decoder.state(), r, true);
    const int below = 512 - goop.efb.height;
    require(goop.split && goop.height == 512 && goop.clear && goop.clear->rectangle.y == 0 &&
            goop.clear->rectangle.height == goop.efb.height && goop.clear->strip_rectangle.height == below &&
            goop.clear->strip_rectangle.y == goop.efb.strip_height() - below && goop.clear->strip_rectangle.width == 512,
            "split clear rectangles");
    r.size = 0x4a000000u | (99u << 10) | 99u;
    const auto inside = plan_texture_copy(decoder.state(), r, true);
    require(!inside.split && inside.clear && !inside.clear->strip_rectangle.height, "copy inside the frame is not split");
    // A clearing copy wholly below the frame clears only the strip's rows.
    r.source = 0x49000000u | (500u << 10); r.size = 0x4a000000u | (15u << 10) | 63u;
    const auto below_frame = plan_texture_copy(decoder.state(), r, true);
    require(below_frame.strip && below_frame.clear && !below_frame.clear->rectangle.height &&
            below_frame.clear->strip_rectangle.y == EfbLayout::rows - 516 && below_frame.clear->strip_rectangle.height == 16 &&
            below_frame.clear->strip_rectangle.width == 64 && texture_copy_bytes(below_frame) == 3 * below_frame.stride + 8 * 32,
            "strip clear rectangle");
    r.source = 0x49000000u | 400u; r.size = 0x4a000000u | (99u << 10) | 399u; r.command = 0x52010070u;
    const auto wide = plan_texture_copy(decoder.state(), r, false);
    require(wide.x == 400 && wide.width == EfbLayout::width - 400 && wide.height == 100, "rectangle cut to the frame's right edge");
}
// GX_TF_Z16 copies use PE format 11 (RG8): each texel stores Z's middle byte, then its high byte,
// so sampling the copy as IA8 gives the high byte as intensity.
void z16_layout() {
    TextureCopy p;
    p.format = 11; p.depth = true; p.width = 4; p.height = 4; p.stride = 32;
    std::vector<std::uint8_t> rgba(64);
    for (std::size_t i = 0; i < rgba.size(); i += 4) { rgba[i] = 0x12; rgba[i + 1] = 0x34; rgba[i + 2] = 0x56; rgba[i + 3] = 255; }
    std::vector<std::uint8_t> storage(64 + 31, 0);
    auto* bytes = aligned(storage);
    encode_texture_copy(p, {rgba.data(), rgba.size()}, bytes, 64);
    require(bytes[0] == 0x34 && bytes[1] == 0x12 && bytes[30] == 0x34 && bytes[31] == 0x12, "Z16 copy byte order");
    require(texture_copy_sample_format(p) == 3, "Z16 copy samples as IA8");
    const auto texels = sample(p, {bytes, bytes + 32});
    require(texels[0] == 0x12 && texels[1] == 0x12 && texels[2] == 0x12 && texels[3] == 0x34, "Z16 copy samples high byte as intensity");
}
}

int main() {
    try { formats(); copy_tail(); z16_plan(); intensity_plans(); clipped_plan(); z16_layout(); }
    catch (const std::exception& error) { std::cerr << "texture_copy_resident_tests: " << error.what() << '\n'; return 1; }
    std::cout << "resident texture-copy model matches encoder and sampler\n";
}
