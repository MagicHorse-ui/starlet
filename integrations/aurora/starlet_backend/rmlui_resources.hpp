#pragma once

#include "rmlui_recording.hpp"

#include <GLES3/gl31.h>
#include <RmlUi/Core/Vertex.h>

#include <vector>

// The resources RmlUi compiles on the main thread, which the GL thread uploads on first use.
namespace aurora::starlet_backend::rmlui {

constexpr int kMaxStops = 16;

struct Geometry {
  std::vector<Rml::Vertex> vertices;
  std::vector<int> indices;
  GLsizei index_count = 0;
  GLuint buffers[2] = {}; // GL thread
};

struct Gradient {
  int function = 0; // 0 linear, 1 radial, 2 conic; +3 repeating
  Vec2 p, v;
  int stops = 0;
  float positions[kMaxStops] = {};
  float colors[kMaxStops][4] = {};
};

struct Texture {
  int width = 0, height = 0;
  bool mipmaps = false;
  std::vector<Rml::byte> pixels; // premultiplied RGBA8, until the GL thread uploads it
  GLuint name = 0;               // GL thread
};

} // namespace aurora::starlet_backend::rmlui
