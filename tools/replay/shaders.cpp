#include "shaders.hpp"

#include "draw_fixture.hpp"

#include "starlet/gx/efb_clear.hpp"
#include "starlet/gx/gles/program_builder.hpp"
#include "starlet/gx/gles/program_cache.hpp"
#include "starlet/gx/gles/renderer.hpp"

#include <GLES3/gl31.h>
#include <unistd.h>

#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <functional>
#include <memory>
#include <set>
#include <thread>
#include <tuple>

using namespace starlet::gx;

namespace {

EfbClear efb_clear(EfbLayout efb, bool rgba6, RasterRect rectangle, std::array<std::uint8_t, 4> color) {
    EfbClear c;
    c.efb = efb;
    c.rectangle = rectangle;
    c.rgba6 = c.alpha_write = rgba6;
    c.color_write = true;
    for (auto& channel : color) channel = rgba6 ? std::uint8_t((channel & 0xfc) | channel >> 6) : channel;
    if (!rgba6) color[3] = 255;
    c.tile.fill(color);
    return c;
}

class Check {
public:
    Check() : memory_(static_cast<std::uint8_t*>(std::aligned_alloc(64, size_))) { std::memset(memory_.get(), 0, size_); }

    int run(const std::vector<std::string>& lists) {
        const std::array<std::pair<DirectShading, int>, 3> modes = {{{DirectShading::exact, 1}, {DirectShading::fast, 1}, {DirectShading::fast, 2}}};
        for (const auto& [shading, divisor] : modes) {
            shading_ = shading;
            divisor_ = divisor;
            fresh();
            copies();
            strip_copies();
            strip_tiles();
            alpha_fill();
            efb_programs();
            renderer_.reset();
        }
        std::printf("shaders: %zu texture-copy define sets built from %llu copies (%llu refused before GL work, %llu unsupported), %llu EFB steps\n",
                    defines_.size(), (unsigned long long)copies_, (unsigned long long)refused_, (unsigned long long)unsupported_,
                    (unsigned long long)efb_steps_);
        for (const auto& list : lists) program_list(list);
        for (const auto& f : failures_) std::printf("FAILED %s\n", f.c_str());
        return failures_.empty() ? 0 : 1;
    }

private:
    struct Free { void operator()(std::uint8_t* p) const { std::free(p); } };
    static constexpr std::size_t size_ = 8 << 20;
    static constexpr std::uint32_t token_ = 0x00100000;

    const char* shading_name() const { return divisor_ == 2 ? "half" : shading_ == DirectShading::fast ? "fast" : "exact"; }
    void fresh() {
        GlesLimits limits;
        limits.efb = efb_;
        limits.render_divisor = divisor_;
        limits.direct.shading = shading_;
        limits.direct.background_programs = false;
        renderer_ = std::make_unique<GlesRenderer>(limits);
        renderer_->program_builder(); // Starts the direct path.
    }
    // Runs one step; a step that fails after GL work began (the renderer then reports failed())
    // is a shader failure, and the renderer is rebuilt for the next step.
    bool step(const std::string& name, const std::function<void()>& f) {
        try {
            f();
            renderer_->wait_until_idle();
            if (!renderer_->failed()) return true;
            failures_.push_back(std::string(shading_name()) + " " + name + ": renderer failed");
        } catch (const std::exception& e) {
            error_ = e.what();
            if (!renderer_->failed()) { ++refused_; return false; }
            // Combinations the renderer does not support end it too; only GLSL errors count here.
            const std::string what = e.what();
            if (what.rfind("GLES shader", 0) == 0 || what.rfind("GLES link", 0) == 0)
                failures_.push_back(std::string(shading_name()) + " " + name + ": " + what);
            else ++unsupported_;
        }
        renderer_.reset();
        fresh();
        return false;
    }

    void copies() {
        const int top = efb_.height;
        for (int depth = 0; depth < 2; ++depth)
            for (unsigned format = 0; format <= 12; ++format)
                for (int luminance = 0; luminance < 2; ++luminance)
                    for (int half = 0; half < 2; ++half)
                        for (int rgba6 = 0; rgba6 < 2; ++rgba6)
                            for (int filter = 0; filter < 2; ++filter)
                                for (int region = 0; region < 3; ++region) {
                                    TextureCopy p;
                                    p.efb = efb_;
                                    p.format = format;
                                    p.depth = depth;
                                    p.luminance = luminance;
                                    p.half_scale = half;
                                    p.rgba6 = rgba6;
                                    p.filter = filter ? std::array<int, 3>{{8, 48, 8}} : std::array<int, 3>{{0, 64, 0}};
                                    p.width = 64;
                                    p.height = region == 2 ? 32 : 64;
                                    p.y = region == 0 ? 16 : region == 1 ? top - 32 : top;
                                    p.x = 16;
                                    p.split = region == 1;
                                    p.strip = region == 2;
                                    p.stride = 2048;
                                    std::size_t bytes;
                                    try { bytes = texture_copy_bytes(p); } catch (const std::invalid_argument&) { continue; }
                                    ++copies_;
                                    char name[160];
                                    std::snprintf(name, sizeof name, "texture copy FORMAT=%u HALF=%d RGBA6=%d LUMINANCE=%d DEPTH=%d FILTER=%d SPLIT=%d STRIP=%d",
                                                  format, half, rgba6, luminance, depth, filter, int(p.split), int(p.strip));
                                    const bool ok = step(name, [&] {
                                        if (rgba6 != rgba6_) clear(rgba6, true);
                                        renderer_->copy_texture_resident(p, memory_.get(), size_, token_);
                                        renderer_->before_dma_read(memory_.get(), bytes);
                                    });
                                    if (ok) defines_.insert(std::make_tuple(format, half, rgba6, luminance, depth, filter, int(p.split)));
                                }
    }
    // Runs of same-size strip copies with clears write the same bytes, and leave the same strip,
    // as the same copies with a renderer call after each, which renders them one by one.
    void strip_copies() {
        constexpr int tiles = 20, size = 32;
        constexpr std::size_t slot = 4096, strip_bytes = 18 * 160 * 64;
        const std::string name = "strip copies";
        std::vector<std::uint8_t> results[2];
        std::uint64_t merged[2] = {};
        for (int separate = 0; separate < 2; ++separate) {
            const bool ok = step(name, [&] {
                std::uint32_t seed = 1;
                EfbClear fill;
                fill.efb = efb_;
                fill.color_write = fill.alpha_write = fill.rgba6 = true;
                for (int y = 0; y < efb_.strip_height(); ++y)
                    for (int x = 0; x < EfbLayout::width; ++x) {
                        fill.strip_rectangle = {x, y, 1, 1};
                        std::array<std::uint8_t, 4> texel;
                        for (auto& channel : texel) channel = std::uint8_t((seed = seed * 1664525u + 1013904223u) >> 24);
                        fill.tile.fill(texel);
                        renderer_->clear_efb(fill);
                    }
                renderer_->wait_until_idle();
                const auto before = renderer_->stats().merged_copies;
                std::memset(memory_.get(), 0, slot * tiles + strip_bytes);
                const unsigned formats[] = {6, 4, 6, 7, 8, 6, 9, 10};
                for (int i = 0; i < tiles; ++i) {
                    TextureCopy p;
                    p.efb = efb_;
                    p.x = i * size;
                    p.y = efb_.height + i % 3 * 8;
                    p.width = p.height = size;
                    p.format = formats[i % 8];
                    p.stride = 512;
                    p.rgba6 = p.strip = true;
                    if (i % 7 != 3) {
                        p.clear = fill;
                        p.clear->strip_rectangle = {p.x, EfbLayout::rows - p.y - size, size, size};
                        p.clear->tile.fill({std::uint8_t(i), 20, 30, 40});
                    }
                    renderer_->copy_texture_resident(p, memory_.get() + i * slot, slot, token_ + std::uint32_t(i * slot));
                    if (separate) renderer_->wait_until_idle();
                }
                renderer_->wait_until_idle();
                merged[separate] = renderer_->stats().merged_copies - before;
                TextureCopy strip;
                strip.efb = efb_;
                strip.y = efb_.height;
                strip.width = EfbLayout::width;
                strip.height = efb_.strip_height();
                strip.format = 6;
                strip.stride = 160 * 64;
                strip.rgba6 = strip.strip = true;
                renderer_->copy_texture_resident(strip, memory_.get() + slot * tiles, strip_bytes, token_ + std::uint32_t(slot * tiles));
                renderer_->before_dma_read(memory_.get(), slot * tiles + strip_bytes);
                results[separate].assign(memory_.get(), memory_.get() + slot * tiles + strip_bytes);
            });
            if (!ok) { failures_.push_back(std::string(shading_name()) + " " + name + ": not rendered, " + error_); return; }
        }
        if (results[0] != results[1]) failures_.push_back(std::string(shading_name()) + " " + name + ": a run differs from separate copies");
        const bool runs = shading_ == DirectShading::fast && divisor_ == 1;
        if (merged[1] || (merged[0] != 0) != runs) failures_.push_back(std::string(shading_name()) + " " + name + ": unexpected merging");
        std::printf("shaders: %s strip copies: %llu of %d merged, %zu bytes compared\n", shading_name(), (unsigned long long)merged[0], tiles, results[0].size());
    }
    // Tiles drawn into strip rectangles in turn, each copied before the next one, write the same
    // bytes and leave the same strip as the same tiles drawn in the strip. A dot drawn first, which
    // every tile then covers, keeps them there. Colours interpolated at another column may round
    // differently, so formats that drop bits get flat ones.
    void strip_tiles() {
        constexpr int tiles = 48, size = 32;
        constexpr std::size_t slot = 4096, strip_bytes = 18 * 160 * 64, bytes = slot * tiles + strip_bytes;
        const std::string name = "strip tiles";
        std::vector<std::uint8_t> results[2];
        std::uint64_t drawn[2] = {};
        for (int in_strip = 0; in_strip < 2; ++in_strip) {
            const bool ok = step(name, [&] {
                std::uint32_t seed = 7;
                const auto random = [&](unsigned below) { return ((seed = seed * 1664525u + 1013904223u) >> 16) % below; };
                EfbClear clear;
                clear.efb = efb_;
                clear.color_write = clear.alpha_write = clear.depth_write = clear.rgba6 = true;
                clear.strip_rectangle = {0, 0, EfbLayout::width, efb_.strip_height()};
                clear.depth = 0xc00000;
                clear.tile.fill({10, 60, 110, 160});
                renderer_->clear_efb(clear);
                renderer_->wait_until_idle();
                const auto before = renderer_->stats().direct.strip_tiles;
                std::memset(memory_.get(), 0, bytes);
                test::Fixture f;
                bool flat = false;
                const auto quad = [&](float x0, float y0, float x1, float y1, float z, bool opaque) {
                    const float at[4][3] = {{x0, y0, z}, {x1, y0, z}, {x1, y1, z}, {x0, y1, z}};
                    std::array<std::uint8_t, 4> color;
                    for (unsigned v = 0; v < 4; ++v) {
                        std::vector<std::uint8_t> word;
                        for (float value : at[v]) test::append_float(word, value);
                        if (!v || !flat) for (auto& channel : color) channel = std::uint8_t(random(256));
                        if (opaque) color[3] |= 0x80;
                        word.insert(word.end(), color.begin(), color.end());
                        std::copy(word.begin(), word.end(), f.vertices.begin() + v * 32);
                    }
                    renderer_->draw_direct(f.decoder.state(), f.command(), f.memory);
                };
                const auto dot = [&] {
                    const auto kept = seed;
                    quad(0, 0, 60, 60, -.5f, true);
                    seed = kept;
                };
                f.full_opaque_quad(); // Vertex colour alone, without a texture.
                f.bp(0x43, 1); // RGBA6.
                const unsigned formats[] = {5, 6, 5, 4, 3, 6, 8, 0};
                for (int i = 0; i < tiles; ++i) {
                    const int width = i % 11 == 5 ? 16 : size, x = int(random(3)) * 48 + i % 2, y = int(random(5)) * 8;
                    const bool depth = i % 5 == 2, second = depth || i % 3 == 0;
                    const unsigned format = formats[i % 8];
                    flat = format == 0 || format == 4 || format == 5;
                    f.strip_area(x, y, width, size);
                    f.bp(0x40, 0); f.bp(0x41, 0x18); // No depth; colour and alpha, not blended.
                    if (in_strip) dot();
                    if (depth) f.bp(0x40, 0x1f);
                    quad(0, 0, 640, 456, -.25f - .0625f * float(random(8)), true);
                    if (second) {
                        if (depth) f.bp(0x40, 0x17); // Less or equal, writing.
                        f.bp(0x41, 0x18 | 1 | 4u << 8 | 5u << 5); // Source alpha blending.
                        quad(100, 50, 500, 400, -.5f, false);
                    }
                    if (i % 9 == 4) { // Not copied: the strip keeps it, or a later tile replaces it.
                        renderer_->wait_until_idle();
                        continue;
                    }
                    TextureCopy p;
                    p.efb = efb_;
                    p.x = x;
                    p.y = efb_.height + y;
                    p.width = width;
                    p.height = size;
                    p.format = format;
                    p.stride = width * (format == 6 ? 16 : format == 0 ? 4 : 8);
                    p.rgba6 = p.strip = true;
                    auto after = clear;
                    after.strip_rectangle = {x, EfbLayout::rows - p.y - size, width, size};
                    after.depth_write = i % 8 != 1;
                    after.tile.fill({std::uint8_t(i), 20, 30, 40});
                    if (i % 4 < 2) p.clear = after;
                    const int place = i % 13 == 12 ? i - 1 : i; // Into the memory of the copy before it.
                    renderer_->copy_texture_resident(p, memory_.get() + place * slot, slot, token_ + std::uint32_t(place * slot));
                    if (i % 8 == 6) {
                        after.strip_rectangle.width = width / 2;
                        renderer_->clear_efb(after);
                    }
                }
                // A tile that keeps depth, over one that wrote it.
                f.strip_area(400, 8, size, size);
                f.bp(0x41, 0x18);
                for (unsigned depth : {0x1fu, 0u}) {
                    f.bp(0x40, 0);
                    if (in_strip) dot();
                    f.bp(0x40, depth);
                    quad(0, 0, 640, 456, -.375f, true);
                    renderer_->wait_until_idle();
                }
                drawn[in_strip] = renderer_->stats().direct.strip_tiles - before;
                TextureCopy strip;
                strip.efb = efb_;
                strip.y = efb_.height;
                strip.width = EfbLayout::width;
                strip.height = efb_.strip_height();
                strip.format = 6;
                strip.stride = 160 * 64;
                strip.rgba6 = strip.strip = true;
                renderer_->copy_texture_resident(strip, memory_.get() + slot * tiles, strip_bytes, token_ + std::uint32_t(slot * tiles));
                renderer_->before_dma_read(memory_.get(), bytes);
                auto& result = results[in_strip];
                result.assign(memory_.get(), memory_.get() + bytes);
                for (int y = efb_.height; y < EfbLayout::rows; ++y)
                    for (int x = 0; x < EfbLayout::width; ++x) {
                        const std::uint32_t depth = renderer_->peek_depth(x, y);
                        for (int shift = 0; shift < 24; shift += 8) result.push_back(std::uint8_t(depth >> shift));
                    }
            });
            if (!ok) { failures_.push_back(std::string(shading_name()) + " " + name + ": not rendered, " + error_); return; }
        }
        std::size_t different = 0, first = 0;
        for (std::size_t i = 0; i < results[0].size(); ++i) if (std::abs(int(results[0][i]) - int(results[1][i])) > 1) { if (!different++) first = i; }
        if (different) failures_.push_back(std::string(shading_name()) + " " + name + ": " + std::to_string(different) + " bytes differ from tiles drawn in the strip, first at " + std::to_string(first));
        const bool used = shading_ == DirectShading::fast && divisor_ == 1;
        if (drawn[1] || drawn[0] != (used ? std::uint64_t(tiles + 2) : 0)) failures_.push_back(std::string(shading_name()) + " " + name + ": " + std::to_string(drawn[0]) + " and " + std::to_string(drawn[1]) + " tiles");
        std::printf("shaders: %s strip tiles: %llu of %d, %zu bytes compared\n", shading_name(), (unsigned long long)drawn[0], tiles + 2, results[0].size());
    }
    // The fill in place writes the bytes of the draw it replaces: a full-screen quad that blends
    // where a copy of the EFB's alpha exceeds the threshold.
    void alpha_fill() {
        if (!renderer_->fills_by_alpha()) return;
        constexpr std::size_t bytes = 640 * 456 * 4;
        const std::string name = "alpha fill";
        std::vector<std::uint8_t> results[2];
        std::size_t filled = 0;
        for (int in_place = 0; in_place < 2; ++in_place) {
            const bool ok = step(name, [&] {
                clear(true, true);
                std::uint32_t seed = 5;
                const auto random = [&](unsigned below) { return ((seed = seed * 1664525u + 1013904223u) >> 16) % below; };
                const std::uint8_t alphas[] = {0, 1, 2, 3, 4, 127, 128, 255};
                test::Fixture f;
                f.full_opaque_quad();
                const auto corners = f.vertices;
                f.bp(0x43, 1); // RGBA6.
                f.bp(0x40, 0); f.bp(0x41, 0x18); // No depth; colour and alpha, not blended.
                for (int i = 0; i < 400; ++i) {
                    const float x = float(random(600)), y = float(random(420)), w = float(1 + random(200)), h = float(1 + random(200));
                    const float at[4][2] = {{x, y}, {x + w, y}, {x + w, y + h}, {x, y + h}};
                    const std::uint8_t color[] = {std::uint8_t(random(256)), std::uint8_t(random(256)), std::uint8_t(random(256)), alphas[random(8)]};
                    for (unsigned v = 0; v < 4; ++v) {
                        std::vector<std::uint8_t> word;
                        for (float value : at[v]) test::append_float(word, value);
                        std::copy(word.begin(), word.end(), f.vertices.begin() + v * 32);
                        std::copy(color, color + 4, f.vertices.begin() + v * 32 + 12);
                    }
                    renderer_->draw_direct(f.decoder.state(), f.command(), f.memory);
                }
                TextureCopy p;
                p.efb = efb_;
                p.width = EfbLayout::width;
                p.height = efb_.height;
                p.rgba6 = true;
                if (in_place) {
                    renderer_->fill_by_alpha({{0, 0, 0, 0x80}, 1});
                } else {
                    p.format = 7;
                    p.stride = EfbLayout::width / 8 * 32;
                    renderer_->copy_texture_resident(p, memory_.get(), size_, token_);
                    f.vertices = corners;
                    f.bp(0x83, 0x90); f.bp(0x8b, 639u | 455u << 10 | 1u << 20); f.bp(0x97, token_ >> 5); // Linear I8.
                    f.bp(0x32, 639); f.bp(0x33, 455); f.bp(0x28, 0x4b);
                    f.bp(0xe2, 0x80u << 12); f.bp(0xe3, 0); f.bp(0xe0, 0x800000 | 1u << 12); f.bp(0xe1, 0x800000);
                    f.bp(0xf6, 4 | 0x1cu << 9);
                    f.bp(0xc0, 0x80000 | 2u << 12 | 15u << 8 | 15u << 4 | 15);
                    f.bp(0xc1, 0x80000 | 3u << 20 | 3u << 16 | 4u << 13 | 6u << 10 | 1u << 7 | 7u << 4);
                    f.bp(0xf3, 4u << 16 | 7u << 19); f.bp(0x42, 0x100);
                    f.bp(0x40, 0xf); f.bp(0x41, 0x18 | 1 | 5u << 5 | 4u << 8);
                    renderer_->draw_direct(f.decoder.state(), f.command(), f.memory);
                }
                p.format = 6;
                p.stride = EfbLayout::width / 4 * 64;
                const std::size_t offset = 1 << 20;
                renderer_->copy_texture_resident(p, memory_.get() + offset, size_ - offset, token_ + std::uint32_t(offset));
                renderer_->before_dma_read(memory_.get() + offset, bytes);
                results[in_place].assign(memory_.get() + offset, memory_.get() + offset + bytes);
            });
            if (!ok) { failures_.push_back(std::string(shading_name()) + " " + name + ": not rendered, " + error_); return; }
        }
        std::size_t different = 0;
        for (std::size_t i = 0; i < bytes; ++i) different += results[0][i] != results[1][i];
        for (std::size_t block = 0; block < bytes; block += 64)
            for (std::size_t texel = 0; texel < 16; ++texel) filled += results[1][block + texel * 2] == 0;
        if (different) failures_.push_back(std::string(shading_name()) + " " + name + ": " + std::to_string(different) + " bytes differ from the copy and draw");
        std::printf("shaders: %s alpha fill: %zu pixels without alpha, %zu bytes compared\n", shading_name(), filled, bytes);
    }
    // A whole-EFB clear in the given pixel format: a format change reinterprets the EFB.
    void clear(bool rgba6, bool constant) {
        auto plan = efb_clear(efb_, rgba6, {0, 0, EfbLayout::width, efb_.height}, {40, 80, 120, 255});
        if (!constant) plan.tile[1] = {200, 10, 10, 255};
        renderer_->clear_efb(plan);
        rgba6_ = rgba6;
    }
    void efb_step(const std::string& name, const std::function<void()>& f) {
        ++efb_steps_;
        step(name, f);
    }
    void efb_programs() {
        rgba6_ = false;
        for (int rgba6 = 0; rgba6 < 2; ++rgba6)
            for (int constant = 0; constant < 2; ++constant)
                efb_step("EFB clear rgba6=" + std::to_string(rgba6) + " constant=" + std::to_string(constant), [&] {
                    clear(rgba6, constant);
                    renderer_->peek_color(10, 10);
                });
        efb_step("partial and strip clear", [&] {
            renderer_->clear_efb(efb_clear(efb_, false, {32, 32, 64, 64}, {1, 2, 3, 4}));
            auto across = efb_clear(efb_, false, {0, 0, 64, 8}, {5, 6, 7, 8});
            across.strip_rectangle = {0, EfbLayout::rows - efb_.height - 24, 64, 24};
            renderer_->clear_efb(across);
            renderer_->peek_depth(40, 40);
        });
        const std::array<std::array<unsigned, 3>, 3> filters = {{{0, 64, 0}, {21, 22, 21}, {8, 40, 16}}};
        for (int rgba6 = 0; rgba6 < 2; ++rgba6)
            for (const auto& f : filters)
                for (int full = 0; full < 2; ++full) {
                    const std::string name = "display copy rgba6=" + std::to_string(rgba6) + " filter=" + std::to_string(f[0]) + "," +
                                             std::to_string(f[1]) + "," + std::to_string(f[2]) + " full=" + std::to_string(full);
                    efb_step(name, [&] {
                        if (rgba6 != rgba6_) clear(rgba6, true);
                        DisplayCopy d;
                        d.efb = efb_;
                        d.width = EfbLayout::width;
                        d.height = full ? efb_.height : 64;
                        d.stride = EfbLayout::width * 2;
                        d.filter = f;
                        d.clamp_top = d.clamp_bottom = true;
                        d.rgba6 = rgba6;
                        renderer_->copy_display(d, memory_.get(), size_);
                        FramebufferView view;
                        view.bytes = {memory_.get(), d.stride * std::size_t(d.height)};
                        view.width = EfbLayout::width;
                        view.height = unsigned(d.height);
                        view.stride = d.stride;
                        renderer_->present_framebuffer(view, 640, 480);
                    });
                }
        efb_step("EFB presentation", [&] { renderer_->present(640, 480); });
        efb_step("bloom", [&] {
            renderer_->begin_bloom();
            EfbBloom b;
            b.level1_weight = 40;
            b.level2_weight = 30;
            b.intensity = 100;
            renderer_->end_bloom(b);
        });
        efb_step("snapshots and depth readback", [&] {
            const int exact = renderer_->snapshot_efb_exact({0, 0, 64, 64});
            const int scaled = renderer_->snapshot_efb(EfbRegion{});
            std::uint32_t value;
            for (int index : {exact, scaled}) {
                if (index < 0) continue;
                renderer_->wait_snapshot(index);
                renderer_->peek_color_snapshot(index, 4, 4, value);
                renderer_->peek_depth_snapshot(index, 4, 4, value);
                renderer_->release_snapshot(index);
            }
            const int depth = renderer_->request_depth_readback();
            if (depth >= 0) {
                renderer_->wait_depth_readback(depth);
                renderer_->depth_readback_value(depth, 4, 4, value);
                renderer_->release_depth_readback(depth);
            }
        });
        efb_step("offscreen pass", [&] {
            renderer_->begin_offscreen();
            clear(rgba6_, true);
            renderer_->end_offscreen();
        });
        for (unsigned format : {0u, 1u, 3u, 4u, 5u, 6u, 8u}) {
            efb_step("write-back format " + std::to_string(format), [&] {
                TextureCopy p;
                p.efb = efb_;
                p.format = format;
                p.luminance = format <= 1;
                p.width = 64;
                p.height = 64;
                p.stride = 2048;
                const auto bytes = texture_copy_bytes(p);
                renderer_->write_back(token_ + 0x200000, bytes, true);
                renderer_->copy_texture_resident(p, memory_.get() + 0x200000, size_ - 0x200000, token_ + 0x200000);
                renderer_->land_write_backs(renderer_->write_backs_issued(), true);
                renderer_->write_back(token_ + 0x200000, bytes, false);
            });
        }
    }

    // Builds every program of a program list in a fresh cache through the renderer's own builder.
    void program_list(const std::string& list) {
        char directory[] = "/tmp/starlet-shaders-XXXXXX";
        if (!mkdtemp(directory)) { failures_.push_back("cannot make a cache directory"); return; }
        FramebufferFetch fetch = FramebufferFetch::none;
        GLint count = 0;
        glGetIntegerv(GL_NUM_EXTENSIONS, &count);
        for (GLint i = 0; i < count; ++i) {
            const auto* name = reinterpret_cast<const char*>(glGetStringi(GL_EXTENSIONS, GLuint(i)));
            if (name && !std::strcmp(name, "GL_EXT_shader_framebuffer_fetch")) fetch = FramebufferFetch::ext;
        }
        GlesProgramBuilderStats s;
        {
            GlesProgramCache cache(directory);
            GlesProgramBuilder builder(cache, {list}, fetch, 4);
            if (!builder.running()) { failures_.push_back("program list " + list + ": the builder cannot start"); return; }
            const auto start = std::chrono::steady_clock::now();
            for (;;) {
                s = builder.stats();
                if (s.lists_done && s.finished >= s.to_build) break;
                if (std::chrono::steady_clock::now() - start > std::chrono::minutes(10)) { failures_.push_back("program list " + list + ": timeout"); break; }
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
            }
        }
        std::error_code ignored;
        std::filesystem::remove_all(directory, ignored);
        std::printf("shaders: %s: %zu listed, %zu built, %zu failed, %zu rejected entries\n", list.c_str(), s.listed, s.built, s.failed, s.rejected);
        if (s.failed) failures_.push_back("program list " + list + ": " + std::to_string(s.failed) + " programs failed to build");
    }

    EfbLayout efb_;
    DirectShading shading_ = DirectShading::exact;
    int divisor_ = 1;
    std::unique_ptr<GlesRenderer> renderer_;
    std::unique_ptr<std::uint8_t, Free> memory_;
    bool rgba6_ = false;
    std::set<std::tuple<unsigned, int, int, int, int, int, int>> defines_;
    std::uint64_t copies_ = 0, refused_ = 0, unsupported_ = 0, efb_steps_ = 0;
    std::vector<std::string> failures_;
    std::string error_;
};

} // namespace

int check_shaders(const std::vector<std::string>& lists) {
    try {
        Check check;
        return check.run(lists);
    } catch (const std::exception& e) {
        std::printf("FAILED shader check: %s\n", e.what());
        return 1;
    }
}
