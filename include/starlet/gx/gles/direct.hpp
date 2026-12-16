#pragma once

#include "starlet/gx/gles/program_builder.hpp"
#include "starlet/gx/gles/program_cache.hpp"
#include "starlet/gx/direct.hpp"
#include "starlet/gx/texture_copy.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace starlet::gx {

struct GlesDirectLimits {
    // Decoded textures kept for later frames. Those drawn in this frame or the previous one stay
    // up to texture_bytes_in_use: evicting them would decode and upload them again every frame.
    std::size_t texture_bytes = 32 * 1024 * 1024, texture_bytes_in_use = 96 * 1024 * 1024;
    std::size_t textures = 1024;
    std::size_t programs = 256;
    // Pending segment payload before an implicit submission.
    std::size_t segment_bytes = 16 * 1024 * 1024;
    // Converted indexed geometry reused while its FIFO bytes and consumed array
    // spans are unchanged; both are compared on every use.
    std::size_t geometry_bytes = 32 * 1024 * 1024;
    std::size_t geometries = 8192;
    // Smallest indexed draw kept as resident geometry; smaller ones stream. Resident draws
    // can be instanced, which suits games that repeat small models (Pikmin 2's title).
    unsigned geometry_min_vertices = 8;
    // Hash texture sources on every use instead of once per frame.
    bool verify_textures = false;
    DirectShading shading = DirectShading::exact;
    // EFB pixels per draw-sync snapshot sample along each axis (1, 2 or 4); 0 keeps
    // quarter resolution under fast shading and full resolution otherwise.
    int snapshot_scale = 0;
    // How scissors reaching past the viewport are drawn; see GuardBand.
    GuardBand guard_band = GuardBand::reject;
    // Whether viewports off the pixel grid are refused or rounded; see FractionalViewport.
    FractionalViewport fractional_viewport = FractionalViewport::reject;
    // Directory for linked program binaries kept across runs; empty disables it.
    // With fast shading, the words of every linked program are added to programs.list there.
    std::string program_cache;
    // Program lists built into the cache in the background; see GlesProgramBuilder.
    std::vector<std::string> program_lists;
    // Fast shading with a cache: programs missing from it are built in the background while
    // their draws are skipped. Otherwise the GL thread compiles them before the draw.
    bool background_programs = true;
    // A program its draws have waited for unready_link_ms since its request, and that no builder
    // worker has started, is linked by the GL thread itself: one frame as long as the link
    // instead of a longer gap. 0 always waits.
    // A scene that needs many new programs at once would stall for all their links (seconds
    // on Mali), so the GL thread links again only unready_link_interval_ms after its last
    // link ended; meanwhile those draws wait for the builder.
    unsigned unready_link_ms = 67, unready_link_interval_ms = 500;
    GlesProgramBuilderPolicy builder_policy;
    // For destination memory whose writes nobody reports, such as a recompiled game's RAM:
    // resident copies stamp up to 64 32-byte blocks spread over their destination (first
    // and last included) and are sampled or materialized only while every stamp is
    // intact. A game that reuses the memory breaks a stamp, and its bytes then stay.
    bool stamp_resident_copies = false;
    // Fast shading: batched draws whose vertices share one eye depth compute fog per vertex
    // (batched_vertex_fog). Off keeps every fog per fragment.
    bool vertex_fog = false;
};
// An EFB texture copy held only on the GPU: texture holds the texels the copy's
// sample format decodes, so memory at destination is stale until materialized.
struct GlesResidentCopy {
    std::uint32_t token = 0;
    std::size_t bytes = 0;
    unsigned texture = 0;
    unsigned framebuffer = 0; // Renders into texture; attached once, as reattachment revalidates on Mali.
    TextureCopy plan;
    std::uint8_t* destination = nullptr;
    std::size_t capacity = 0;
    // Nonzero when the destination is stamped; see GlesDirectLimits::stamp_resident_copies.
    std::uint64_t stamp = 0;
    // Written-back copies (GlesRenderer::write_back) are not stamped. write_back is their sequence
    // number; expected, the bytes their memory holds while the game leaves it alone: what it held
    // when the copy was made, then the copy's own bytes once they landed.
    std::uint64_t write_back = 0;
    std::shared_ptr<const std::vector<std::uint8_t>> expected;
    bool landed = false;
    // The frame its memory last compared equal to expected (lookups compare once a frame).
    mutable std::uint64_t verified = ~std::uint64_t{0};
    // Sorted, disjoint byte ranges [first, second) from destination that newer copies
    // replaced: the copy neither owns nor writes them.
    std::vector<std::pair<std::size_t, std::size_t>> covered;
    // The tile rows the copy writes (texture_copy_rows); none means all its bytes.
    TextureCopyRows rows;
    // Creation order among resident copies.
    std::uint64_t serial = 0;
    // A host transfer wrote some of the covered bytes: memory, not a newer copy, holds them.
    bool written = false;
    void write_stamps() const;
    // Whether the destination's 32-byte block still holds its stamp.
    bool stamped(std::size_t block) const;
    // Unstamped, or every stamped block outside the covered ranges still holds its stamp; for a
    // written-back copy, memory outside the covered ranges still holds the expected bytes.
    bool intact() const;
    // Whether [begin, end) from destination is covered.
    bool covers(std::size_t begin, std::size_t end) const;
    // Adds [begin, end) from destination to the covered ranges; true once they span the bytes
    // the copy writes.
    bool cover(std::size_t begin, std::size_t end);
    // Whether the copy writes a byte of [begin, end) from destination that is not covered.
    bool owns(std::size_t begin, std::size_t end) const;
    // Calls f(begin, end) for each range of bytes the copy writes and no newer copy covers,
    // in order, until f returns false; returns false then.
    template<class F> bool each_owned(F f) const;
};
template<class F> bool GlesResidentCopy::each_owned(F f) const {
    const bool contiguous = !rows.count || rows.bytes >= rows.stride;
    const std::size_t count = contiguous ? 1 : rows.count;
    for (std::size_t row = 0; row < count; ++row) {
        std::size_t from = contiguous ? 0 : row * rows.stride;
        const std::size_t to = contiguous ? bytes : std::min(bytes, from + rows.bytes);
        for (const auto& r : covered) {
            if (r.second <= from) continue;
            if (r.first >= to) break;
            if (from < r.first && !f(from, r.first)) return false;
            from = std::max(from, r.second);
        }
        if (from < to && !f(from, to)) return false;
    }
    return true;
}
struct GlesDirectStats {
    std::uint64_t draws = 0, zero_area = 0, submissions = 0, segments = 0, vertex_bytes = 0;
    std::uint64_t resident_copies = 0, resident_hits = 0, materialized = 0;
    // Resident copies a host transfer wrote over, wholly or in part (before_write).
    std::uint64_t dma_overwritten = 0;
    // Host transfers that reached a resident byte and were settled here (before_read and
    // before_write calls); other transfers never reach the renderer.
    std::uint64_t dma_settled = 0;
    // GPU copies of a resident copy's top-left part made for smaller lookups (counted in resident_hits too).
    std::uint64_t resident_crops = 0;
    // CI4/CI8 lookups over a resident I4/I8 copy whose palette was applied on the GPU (counted in resident_hits too).
    std::uint64_t resident_palettes = 0;
    // Lookups over memory that resident copies partly replace, composed on the GPU from the
    // memory texture and the copies (counted in resident_hits too), and those that could not be
    // and materialized the copies instead.
    std::uint64_t resident_composed = 0, resident_fallbacks = 0;
    std::uint64_t geometry_hits = 0, geometry_misses = 0, geometry_validated_bytes = 0;
    std::uint64_t static_stream_bytes = 0;
    std::uint64_t stream_reuses = 0, stream_updates = 0, stream_verified = 0;
    std::size_t geometry_bytes = 0, geometries = 0;
    // Draws discard_draws() dropped; counted on the GL thread.
    std::uint64_t dropped_draws = 0;
    std::uint64_t program_misses = 0, state_plans = 0, batched_draws = 0, culled_draws = 0, culled_clusters = 0;
    std::uint64_t state_hits = 0, state_misses = 0, program_hits = 0;
    std::uint64_t state_reuses = 0, raster_plan_hits = 0, texture_plan_hits = 0;
    std::uint64_t raster_snapshots = 0, state_snapshot_bytes = 0;
    // GXMatrices blocks recorded; GXTransform and GXPost blocks recorded; bytes of uniform
    // buffer data handed to the GL thread.
    std::uint64_t uniform_blocks = 0, shared_blocks = 0, uniform_bytes = 0;
    std::uint64_t texture_uploads = 0, texture_validations = 0, texture_hash_bytes = 0, texture_mutations = 0;
    // Mutated textures updated in place from their changed rows, and those rows' texels.
    std::uint64_t texture_row_updates = 0, texture_row_texels = 0;
    std::size_t texture_bytes = 0, textures = 0, programs = 0;
    // Time the GL thread spent compiling, linking or loading programs.
    std::uint64_t program_link_us = 0;
    // Draws skipped while the program builder compiled their program.
    std::uint64_t unready_draws = 0;
    // Programs whose draws were skipped, once ready, by how long they waited since the
    // request: within 33, 67, 133 and 267 ms, and longer; the longest wait. Those the GL
    // thread linked itself after unready_link_ms, and its longest such link.
    std::array<std::uint64_t, 5> program_waits{};
    std::uint64_t program_wait_max_ms = 0, fallback_links = 0, fallback_link_max_ms = 0;
    // Generated programs the driver refused to compile or link; their draws are skipped.
    std::uint64_t rejected_programs = 0;
    // Draws added as instances to the previous resident draw.
    std::uint64_t instanced_draws = 0;
    // Batched draws whose alpha test keeps failing fragments with alpha 0 (batched_zero_alpha).
    std::uint64_t zero_alpha_draws = 0;
    // Batched draws that computed fog per vertex (batched_vertex_fog).
    std::uint64_t vertex_fog_draws = 0;
    // Segments drawn as strip tiles (see StripTile).
    std::uint64_t strip_tiles = 0;
    // Texture resolutions (cache lookups, validation, decoding) the draws needed.
    std::uint64_t texture_lookups = 0;
    GlesProgramCacheStats program_cache;
};

// Whether the GL thread links a program the builder has not delivered yet: once its draws
// have waited link_ms since the request, when link_ms is set, and no sooner than interval_ms
// after its previous such link. Otherwise they are skipped.
// since_link: time since the GL thread's last such link ended, against interval_ms.
bool link_unready_program(bool requested, std::chrono::milliseconds waited, unsigned link_ms,
                          std::chrono::milliseconds since_link = std::chrono::milliseconds::max(), unsigned interval_ms = 0);

// Owner-thread direct draw path. Each draw is fully read from State and source
// memory before returning, without GL calls: texture uploads, program links and
// geometry buffers are queued with the draws, and flush() hands the segment to
// Target::execute, which callers invoke before any other EFB access. Texture
// sources are content-hashed once per frame (or on every use when verifying) and
// on overlap with CPU writes reported through invalidate().
class GlesDirect {
public:
    // A segment that draws only inside one strip rectangle and whose first draw covers it, so
    // nothing the strip held there is read. depth: that draw also writes the depth.
    struct StripTile { RasterRect rectangle; bool depth = false; };
    struct TilePlace { unsigned framebuffer = 0; int column = 0; };
    struct Target {
        unsigned framebuffer = 0; // GLuint of the EFB.
        // The EFB color texture alone: segments that never read or write depth render
        // here, so tilers neither load nor store the depth buffer for them.
        unsigned color_framebuffer = 0;
        // Converts the EFB backing to the requested pixel format; true if GL state changed.
        std::function<bool(bool rgba6)> format;
        // Writes a resident copy's exact bytes to its destination memory, outside its
        // covered ranges, after all previously submitted GL work.
        std::function<void(const GlesResidentCopy&)> materialize;
        // Runs GL work on the context's thread after previously submitted work, waiting
        // for it when asked. Unset: inline on the calling thread.
        std::function<void(std::function<void()>, bool wait)> execute;
        // The EFB rows below the displayed frame, for draws whose scissor lies there.
        unsigned strip_framebuffer = 0;
        // The framebuffers are 1/divisor of the EFB's size; see GlesLimits::render_divisor.
        int divisor = 1;
        // GL thread, before draws into the strip: runs the clears waiting for it with the strip
        // bound, so they start its pass. True if it ran any; the strip is then bound and the
        // scissor, colour and depth masks changed.
        std::function<bool()> strip_clears;
        // GL thread, before a segment's draws: runs what waits for the EFB, and for the strip when
        // the segment draws there. Work through execute, which never needs it, leaves it waiting.
        std::function<void(bool strip)> before_draws;
        // GL thread: the target that holds strip tiles, and the column where this one goes.
        std::function<TilePlace(const StripTile&)> strip_tile;
        // GL thread, before a use of a resident copy's texture: renders that copy if it still waits.
        std::function<void(unsigned texture)> settle_copy;
        // Any thread: the sources of a program listed by link_internal, or none for unknown words.
        std::function<std::optional<GlesInternalPrograms::Sources>(const std::vector<std::uint32_t>& words)> internal_sources;
    };
    GlesDirect(GlesDirectLimits, FramebufferFetch, Target);
    ~GlesDirect();
    GlesDirect(const GlesDirect&) = delete;
    GlesDirect& operator=(const GlesDirect&) = delete;
    void draw(const State&, const Draw&, MemoryReader&, TextureCmprModel);
    // GL thread: links one of the renderer's own programs through the cache in program_cache/internal.
    // words, unless empty, adds it to programs.list so that the next run builds it before its first use.
    unsigned link_internal(const std::vector<std::uint32_t>& words, const std::string& vertex, const std::string& fragment);
    void flush();
    // As flush(), but the draws recorded since the last flush are not rendered. Their textures,
    // programs and geometry still reach the GL side, so later draws find the caches as recorded.
    void discard_draws();
    // Flushes that handed draws to the GL thread, for telling whether anything rendered since.
    std::uint64_t rendered_flushes() const;
    void next_frame();
    // CPU bytes in [data, data+size) changed; textures decoded from them are stale.
    void invalidate(const void* data, std::size_t size);
    // Registers the copy at token as GPU-resident and returns its destination-sized
    // RGBA8 texture and a framebuffer with it attached, for the caller to render into. Overlapped resident copies are
    // replaced; partly overlapped ones keep their other bytes on the GPU. Call after flush(),
    // and flush() again before rendering into the target: its creation is queued.
    struct ResidentTarget { unsigned texture = 0, framebuffer = 0; };
    // write_back: nonzero for a copy that will also reach memory (GlesRenderer::write_back), its
    // sequence number; it is not stamped, and land_write_back writes its bytes. landed: memory
    // already holds the copy's bytes (GlesRenderer::copy_texture_known); it is not stamped either.
    ResidentTarget resident_copy(const TextureCopy&, std::uint32_t token, std::uint8_t* destination, std::size_t capacity,
                                 std::uint64_t write_back = 0, bool landed = false);
    // The written-back copy write_back at token, read back as RGBA8 texels (encoded: as its own
    // bytes): its bytes are stored outside its covered ranges as materializing would. False when
    // it is gone (replaced, released, materialized) or the game changed its memory first; nothing
    // is written then.
    bool land_write_back(std::uint32_t token, std::uint64_t write_back, std::vector<std::uint8_t> texels, bool encoded);
    // The token range no longer names memory; its resident copies are dropped.
    void release(std::uint32_t token, std::size_t bytes);
    // A host transfer (DMA on the game's behalf) is about to read [data, data + size):
    // resident copies holding bytes there are materialized first.
    void before_read(const void* data, std::size_t size);
    // A host transfer is about to write [data, data + size): resident copies there are
    // dropped without materializing; partly covered ones keep their other bytes.
    void before_write(const void* data, std::size_t size);
    // Any thread: whether a resident copy may hold bytes of [data, data + size).
    bool resident_in(const void* data, std::size_t size) const;
    GlesDirectStats stats() const;
    // The program builder's progress; not running without one.
    GlesProgramBuilderStats program_builder() const;
    // Ends the builder's start-up phase; see GlesProgramBuilder::background.
    void build_programs_in_background();
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace starlet::gx
