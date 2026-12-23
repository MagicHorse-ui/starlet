#pragma once

#include "starlet/gx/draw.hpp"
#include "starlet/gx/gpu_completion.hpp"
#include "starlet/gx/efb_clear.hpp"
#include "starlet/gx/efb_peek.hpp"
#include "starlet/gx/efb_alpha_fill.hpp"
#include "starlet/gx/efb_bloom.hpp"
#include "starlet/gx/display_copy.hpp"
#include "starlet/gx/texture_copy.hpp"
#include "starlet/gx/gles/direct.hpp"

#include <functional>

namespace starlet::gx {

struct GlesLimits {
    // The game's EFB frame; draws, copies and clears planned for another layout fail.
    EfbLayout efb;
    // 2 renders the EFB at half its width and height, with fast shading only. The game's coordinates and
    // the sizes of EFB and XFB copies stay the console's.
    int render_divisor = 1;
    // The shape the VI output is presented in: 4:3, a game's 16:9 mode, or a port's wider view.
    int aspect_width = 4, aspect_height = 3;
    std::size_t texture_bytes = 32 * 1024 * 1024;
    std::size_t programs = 128;
    std::size_t textures = 128;
    // GL tasks the recording thread may queue before it waits. A deeper queue raises throughput in
    // copy-heavy scenes and, when the GL thread stalls, input latency.
    std::size_t queued_tasks = 32;
    VertexCacheLimits geometry;
    GlesDirectLimits direct;
};
struct GlesStats {
    std::uint64_t draws = 0, submissions = 0, shader_compiles = 0, texture_uploads = 0;
    std::size_t texture_bytes = 0;
    std::uint64_t display_copies = 0, texture_copies = 0, presentations = 0, format_conversions = 0, late_depth_snapshots = 0, blooms = 0;
    // live_peeks and peek_waits wait for queued GL work. region_misses: peeks outside a
    // snapshot's read-back region, read from the retained snapshot.
    std::uint64_t peeks = 0, live_peeks = 0, peek_waits = 0, refused_snapshots = 0, region_misses = 0;
    // EFB attachments invalidated before a copy whose clear rewrites them.
    std::uint64_t invalidations = 0;
    // Resident texture copies rendered in the pass of the copy before them.
    std::uint64_t merged_copies = 0;
    // Resident copies into write_back ranges: written to memory, dropped (released, materialized
    // or overwritten by the game first), and landings that waited for their readback.
    std::uint64_t write_backs = 0, write_backs_dropped = 0, write_back_waits = 0;
    // Time for them: issuing the packing pass and readback on the GL thread, and copying the
    // mapped readback out on the owner thread (microseconds).
    std::uint64_t write_back_issue_us = 0, write_back_copy_us = 0;
    std::uint64_t known_copies = 0;
    // Frames ended after skip_frame(), and those of them that rendered anyway.
    std::uint64_t skipped_frames = 0, skipped_frames_rendered = 0;
    TextureCacheStats capture_cache;
    VertexCacheStats geometry_cache;
    GlesDirectStats direct;
};
// Requires a current GLES 3.1 context owned by the constructing thread, kept alive through
// destruction. SDL window, events and swap belong to the frontend. Original-GX numerical
// precision is not established. A failure after GL mutation latches: only stats and
// destruction remain available, since driver state cannot be rolled back. Validation
// failures before mutation are recoverable.
class GlesRenderer : public GpuCompletionBackend, public EfbClearBackend, public DisplayCopyBackend, public TextureCopyBackend, public EfbPeekBackend,
                     public EfbBloomBackend, public EfbAlphaFillBackend {
public:
    explicit GlesRenderer(GlesLimits = {});
    ~GlesRenderer();
    GlesRenderer(const GlesRenderer&) = delete;
    GlesRenderer& operator=(const GlesRenderer&) = delete;
    void clear(std::array<std::uint8_t, 3> color);
    void draw(const DrawPacket&);
    // Synchronous, ordered submission of at most 4096 owned snapshots. Validates
    // the entire batch before GL mutation; only fully compatible neighbors merge.
    void draw_batch(const DrawPacket*, std::size_t count);
    // Captures one single-primitive draw into a packet; merged draws are rejected.
    void draw(const State&, const Draw&, MemoryReader&, TextureCmprModel = TextureCmprModel::reject_unverified);
    // Direct path: reads all draw inputs before returning and defers GL submission until the
    // next EFB access, presentation or idle boundary. The only entry that accepts merged draws
    // (Limits::merge_primitives).
    void draw_direct(const State&, const Draw&, MemoryReader&, TextureCmprModel = TextureCmprModel::reject_unverified);
    void clear_efb(const EfbClear&) override;
    std::uint32_t peek_depth(int x, int y) override;
    std::uint32_t peek_color(int x, int y) override;
    // The EFB's packed depth as of now, read back without waiting for the GL work before it:
    // request returns a handle (-1 when every slot is held), value reads a pixel once it has
    // arrived (false before), wait blocks until then, release frees the handle. Requests with
    // no EFB write between them share one readback. Values equal peek_depth's.
    int request_depth_readback();
    bool depth_readback_value(int handle, int x, int y, std::uint32_t& value) const;
    void wait_depth_readback(int handle);
    void release_depth_readback(int handle);
    // With the direct path active, draw-sync callbacks are deferred against snapshots
    // of the EFB's packed D24 depth and colour; otherwise snapshot_efb declines.
    int snapshot_efb() override;
    int snapshot_efb(const EfbRegion&) override;
    // As snapshot_efb(region), at full resolution whatever GlesDirectLimits::snapshot_scale
    // says: its peeks answer exactly what peek_depth and peek_color would have.
    int snapshot_efb_exact(const EfbRegion&);
    bool snapshot_ready(int) const override;
    void wait_snapshot(int) override;
    bool peek_depth_snapshot(int index, int x, int y, std::uint32_t& value) const override;
    bool peek_color_snapshot(int index, int x, int y, std::uint32_t& value) const override;
    void select_snapshot(int) override;
    void release_snapshot(int) override;
    void retain_snapshot(int) override;
    // Moves ownership to the calling thread, which must have the GL context current.
    void adopt_thread();
    // Direct path: GL work moves to a submission thread that runs it in call order,
    // while the owner thread keeps recording draws. release() runs here first; bind()
    // and unbind() make the context current on, and release it from, that thread.
    // Presentation then calls the swap function there. stop_submission() submits
    // pending draws and joins; the owner must rebind the context afterwards.
    void start_submission(std::function<void()> release, std::function<void()> bind, std::function<void()> unbind);
    // Direct path, optional, before start_submission: present_framebuffer then only hands the finished
    // XFB texture over, and this thread draws the window and calls the swap function, so a swap that
    // blocks holds up no GL work until the next presentation. bind() makes a context current there
    // that shares objects with the renderer's and owns the window; the submission thread needs no
    // window. stop_submission() also ends this thread. present() is not available.
    void start_presentation(std::function<void()> bind, std::function<void()> unbind);
    void stop_submission();
    // Direct path, for a host that already runs GL on its own thread (another renderer's
    // worker, for example). Call on that thread with the context current: post must queue
    // a task to run there, after earlier posted tasks. Ownership stays on this thread until
    // the recording thread calls adopt_thread(). stop_submission() waits for posted tasks.
    void start_submission_on(std::function<void(std::function<void()>)> post);
    // Owner thread: submits this frame's GX work and retires the previous frame, without
    // presenting. With start_submission_on, the host then calls present_into on its GL thread
    // after the posted work, in task order.
    void end_frame();
    // Owner thread, once per frame after the previous end_frame, opt-in: the frame's draws are
    // recorded and its textures and programs update, but end_frame does not render them. A frame
    // that reads or writes the EFB through any other call (texture and display copies, offscreen
    // passes, clears, peeks, snapshots) or fills a segment renders fully, since later frames
    // may sample what it left. The frame is not presented either way.
    void skip_frame();
    // Host GL thread only: draws the frame's top-left source_width x source_height pixels (the
    // game's display-copy source) into rectangle (x, y, width, height) of the host's
    // framebuffer, lower-left origin, without swapping.
    void present_into(unsigned framebuffer, int source_width, int source_height, int x, int y, int width, int height);
    void set_swap(std::function<void()>);
    // Presentation (present, present_framebuffer, end_frame) first waits until the GPU has
    // finished the frame presented frames presentations earlier: 1 (the default) or 2. With 2
    // the GL thread queues a second frame before the first completes, a frame more of latency.
    // Peeks, readbacks and materialized copies still wait for all work before them.
    void set_frames_in_flight(unsigned frames);
    void release_snapshots() override;
    void present(int drawable_width, int drawable_height);
    void copy_display(const DisplayCopy&, std::uint8_t*, std::size_t) override;
    void copy_texture(const TextureCopy&, std::uint8_t*, std::size_t) override;
    // With the direct path active, copies stay GPU-resident, display copies are presented from
    // the GPU without writing XFB memory, and wait_until_idle only submits pending draws.
    // Consecutive resident copies that differ only in their target render in one pass.
    void copy_texture_resident(const TextureCopy&, std::uint8_t*, std::size_t, std::uint32_t token) override;
    // Direct path: a copy whose encoded bytes the caller computed. Earlier write-backs into its
    // memory land first, then memory takes contents at once; nothing is read back. A copy that
    // leaves the EFB as it is renders nothing: resident copies of the range are dropped as by a
    // host write, and lookups read memory. One that clears the EFB is kept resident as well, like
    // copy_texture_resident. Without the direct path, a plain copy.
    void copy_texture_known(const TextureCopy&, std::uint8_t*, std::size_t, std::uint32_t token, const std::uint8_t* contents);
    void release_resident(std::uint32_t token, std::size_t bytes) override;
    // Direct path, for host transfers on the game's behalf (DMA engines, card and disc
    // files; starlet::os::before_dma_read and before_dma_write), on the owner thread
    // after the GX commands that precede the transfer. Before a read, resident copies
    // with bytes in the range are materialized, waiting for the GL thread; before a
    // write, they are dropped, and copies the write covers in part keep their other bytes
    // on the GPU. Cache stores and flushes are neither: they leave copies resident.
    void before_dma_read(const void* data, std::size_t bytes);
    void before_dma_write(const void* data, std::size_t bytes);
    // Direct path, owner thread: resident copies into [token, token + bytes) also reach memory,
    // for a game whose CPU reads them (a console copy writes main memory). Each one is read back
    // without waiting (one-byte-per-texel copies issued together in one readback);
    // land_write_backs writes its bytes as materializing would. A copy into memory whose earlier
    // copy has not landed lands that one first, waiting for its readback if needed. on = false
    // drops the range. write_backs_issued counts the copies issued into such ranges;
    // land_write_backs writes those read back, in order, up to through, and is true once all of
    // them are written or dropped (wait: reads back and blocks until then).
    void write_back(std::uint32_t token, std::size_t bytes, bool on);
    std::uint64_t write_backs_issued() const;
    bool land_write_backs(std::uint64_t through, bool wait);
    // Any thread: whether resident copies may hold bytes of [data, data + bytes); the
    // calls above change nothing otherwise.
    bool resident_in(const void* data, std::size_t bytes) const;
    // With the direct path active, XFBs change only through display copies, so a retrace showing
    // the same XFB and extent as the last presentation returns false without presenting or
    // swapping; the previous image stays on screen.
    bool present_framebuffer(const FramebufferView&, int drawable_width, int drawable_height, bool black = false);
    void wait_until_idle() override;
    // Swaps the EFB colour for a cleared spare and back, so only the 160x114 and
    // 80x57 levels and one additive full-screen pass are drawn. Fast-shading
    // approximation: copies keep 8-bit channels and the 80x57 level samples the
    // 160x114 one directly instead of its box-filtered half.
    void begin_bloom() override;
    void end_bloom(const EfbBloom&) override;
    // Reads the alpha in place, so the fill stays in the render pass a copy would end. Needs fast
    // shading and framebuffer fetch.
    bool fills_by_alpha() const override;
    void fill_by_alpha(const EfbAlphaFill&) override;
    // Draws, clears and copies between these target a separate EFB-sized colour and depth
    // buffer, cleared to transparent black and the far plane; end_offscreen returns to the
    // EFB as it was. For ports whose PC code renders post-processing passes off screen
    // instead of in an EFB corner it saves and restores. Not nestable.
    void begin_offscreen();
    void end_offscreen();
    // RGBA8 rows from the lower-left.
    std::vector<std::uint8_t> readback();
    GlesStats stats() const;
    // A GL failure made the renderer unusable; draws rejected before submission do not.
    bool failed() const;
    // Owner thread; starts the direct path, and so its program builder, if no draw has yet.
    GlesProgramBuilderStats program_builder();
    void build_programs_in_background();
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace starlet::gx
