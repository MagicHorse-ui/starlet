#pragma once

#include "aurora_commands.hpp"

#include <memory>

// RmlUi under AURORA_RENDERER=starlet, upstream tree with AURORA_ENABLE_RMLUI. RmlUi renders on
// the main thread into a recording; the GL thread draws the recording into the window's
// framebuffer after the game frame, in the same render pass, before the overlay and the swap.
//
// With UI effects on (the default; AURORA_STARLET_UI_EFFECTS=0 turns them off), layers render
// into offscreen targets the size of the UI viewport, as in RmlUi's GL3 renderer: filters
// (blur, drop-shadow, colour matrices, opacity), backdrop-filter, mask-image and clip masks in
// the stencil buffer. A layer that only scales its draws' colours (opacity of a single draw,
// brightness) is folded into its parent and never drawn offscreen. Layers that read nothing from
// the window, such as box-shadow, render before the window's pass.
//
// With effects off, layers are never drawn offscreen: opacity and brightness scale the colours of
// the layer's draws, other filters, clip masks and mask images are ignored, and box-shadow draws
// straight into its texture, without blur.
namespace aurora::starlet_backend::rmlui {

struct Frame;

#if STARLET_AURORA_UPSTREAM && defined(AURORA_ENABLE_RMLUI)
// Whether layers, filters and clip masks render; read once from AURORA_STARLET_UI_EFFECTS.
bool effects();
// Main thread, when a frame is handed to the GL thread: the UI recorded since the last call, or
// null when nothing was recorded.
std::shared_ptr<Frame> take_frame();
// Main thread: true when a recorded frame waits that has something to draw.
bool frame_pending();
// GL thread, before the window's framebuffer is bound: renders layers that read nothing from the
// window.
void prepare(Frame& frame);
// GL thread, after the game frame is drawn into the default framebuffer. Releases the GL objects
// of geometry and textures that RmlUi released before the frame was taken.
void draw(Frame& frame, int surface_width, int surface_height);
// GL thread, before the context is released.
void shutdown_gl();
#else
inline bool effects() { return false; }
inline std::shared_ptr<Frame> take_frame() { return nullptr; }
inline bool frame_pending() { return false; }
inline void prepare(Frame&) {}
inline void draw(Frame&, int, int) {}
inline void shutdown_gl() {}
#endif

} // namespace aurora::starlet_backend::rmlui
