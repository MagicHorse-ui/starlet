#pragma once

#include "aurora_commands.hpp"

#include <memory>

// RmlUi under AURORA_RENDERER=starlet, upstream tree with AURORA_ENABLE_RMLUI. RmlUi renders on
// the main thread into a recording; the GL thread draws the recording into the window's
// framebuffer after the game frame, in the same render pass, before the overlay and the swap.
// docs/Aurora-integration.md describes what UI effects on and off draw.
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
