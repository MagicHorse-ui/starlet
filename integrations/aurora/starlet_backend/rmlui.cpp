// Layers, filters, clip masks and gradients follow RmlUi's GL3 renderer
// (Backends/RmlUi_Renderer_GL3.cpp), which carries this notice:
//
// Copyright (c) 2008-2014 CodePoint Ltd, Shift Technology Ltd, and contributors
// Copyright (c) 2019-2026 The RmlUi Team, and contributors
//
// Permission is hereby granted, free of charge, to any person obtaining a copy
// of this software and associated documentation files (the "Software"), to deal
// in the Software without restriction, including without limitation the rights
// to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
// copies of the Software, and to permit persons to whom the Software is
// furnished to do so, subject to the following conditions:
//
// The above copyright notice and this permission notice shall be included in all
// copies or substantial portions of the Software.
//
// THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
// IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
// FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
// AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
// LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
// OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
// SOFTWARE.

#include "rmlui.hpp"
#include "backend.hpp"

#include <cstdlib>
#include <cstring>

#if STARLET_AURORA_UPSTREAM && defined(AURORA_ENABLE_RMLUI)
#include "aurora_host.hpp"
#include "rmlui/RuntimeTextureProvider.hpp"
#include "ui_blur.hpp"

#include <GLES3/gl31.h>
#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/DecorationTypes.h>
#include <RmlUi/Core/ElementDocument.h>
#include <RmlUi/Core/FileInterface.h>
#include <RmlUi/Core/Core.h>
#include <RmlUi/Core/RenderInterface.h>
#include <RmlUi/Core/Vertex.h>
#include <SDL3/SDL_iostream.h>
#include <SDL3/SDL_surface.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <type_traits>
#include <utility>
#include <vector>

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
  Rml::Vector2f p, v;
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

struct ClipStep {
  Rml::ClipMaskOperation operation = Rml::ClipMaskOperation::Set;
  std::shared_ptr<Geometry> geometry;
  Rml::Vector2f translation;
  std::shared_ptr<const Rml::Matrix4f> transform;
};
using ClipMask = std::vector<ClipStep>;

// A layer saved as a mask image. The GL thread fills in the offscreen target holding it.
struct MaskImage {
  int target = -1;
};

enum class FilterKind : std::uint8_t { Opacity, Blur, DropShadow, ColorMatrix, Mask };

struct Filter {
  FilterKind kind = FilterKind::Opacity;
  float value = 1.f; // opacity, blur sigma or drop-shadow sigma
  bool brightness = false;
  Rml::Vector2f offset;
  std::array<float, 4> color{};
  Rml::Matrix4f matrix = Rml::Matrix4f::Identity();
  std::shared_ptr<MaskImage> mask;
};

enum class Op : std::uint8_t { Draw, Push, Pop, Composite, SaveTexture, SaveMask };

struct Command {
  Op op = Op::Draw;
  // Runs before the window's render pass: part of a layer that reads nothing drawn into the window.
  bool hoisted = false;
  int layer = 0; // 0 is the window; draws go into it, Push and Pop name the layer they add or remove
  std::shared_ptr<Geometry> geometry;
  std::shared_ptr<Texture> texture;
  std::shared_ptr<const Gradient> gradient;
  std::shared_ptr<const Rml::Matrix4f> transform;
  std::shared_ptr<const ClipMask> clip;
  Rml::Vector2f translation;
  Rml::Rectanglei scissor;
  bool scissored = false;
  std::array<float, 4> tint{1.f, 1.f, 1.f, 1.f};
  int source = 0, destination = 0;
  Rml::BlendMode blend = Rml::BlendMode::Blend;
  std::shared_ptr<const std::vector<Filter>> filters;
  std::shared_ptr<MaskImage> mask; // SaveMask
  int held = -1;                   // GL thread: target a hoisted composite left for the window's pass
};

struct Frame {
  int x = 0, y = 0, width = 0, height = 0;
  std::vector<Command> commands;
  // Layers saved as textures by frames that were never presented.
  std::vector<Command> prelude;
  bool hoisted = false;
  std::vector<std::shared_ptr<Geometry>> dead_geometry;
  std::vector<std::shared_ptr<Texture>> dead_textures;
};

namespace {
Module Log("aurora::starlet::rmlui");

constexpr std::size_t kNone = std::numeric_limits<std::size_t>::max();

template <typename T> std::shared_ptr<T>& held(std::uintptr_t handle) {
  return *reinterpret_cast<std::shared_ptr<T>*>(handle);
}
template <typename T> std::uintptr_t hold(std::shared_ptr<T> object) {
  return reinterpret_cast<std::uintptr_t>(new std::shared_ptr<T>(std::move(object)));
}

void premultiply(Rml::byte* texels, std::size_t size) {
  for (std::size_t i = 0; i + 3 < size; i += 4) {
    const unsigned alpha = texels[i + 3];
    for (std::size_t c = 0; c < 3; ++c) {
      texels[i + c] = static_cast<Rml::byte>(texels[i + c] * alpha / 255);
    }
  }
}

Filter compile_filter(const Rml::String& name, const Rml::Dictionary& parameters, bool& valid) {
  Filter filter;
  valid = true;
  const auto rows = [](std::array<float, 3> r, std::array<float, 3> g, std::array<float, 3> b) {
    return Rml::Matrix4f::FromRows({r[0], r[1], r[2], 0.f}, {g[0], g[1], g[2], 0.f}, {b[0], b[1], b[2], 0.f},
                                   {0.f, 0.f, 0.f, 1.f});
  };
  filter.kind = FilterKind::ColorMatrix;
  const float value = Rml::Get(parameters, "value", 1.f);
  if (name == "opacity") {
    filter.kind = FilterKind::Opacity;
    filter.value = value;
  } else if (name == "blur") {
    filter.kind = FilterKind::Blur;
    filter.value = Rml::Get(parameters, "sigma", 1.f);
  } else if (name == "drop-shadow") {
    filter.kind = FilterKind::DropShadow;
    filter.value = Rml::Get(parameters, "sigma", 0.f);
    const auto colour = Rml::Get(parameters, "color", Rml::Colourb()).ToPremultiplied();
    for (int i = 0; i < 4; ++i) filter.color[i] = colour[i] / 255.f;
    filter.offset = Rml::Get(parameters, "offset", Rml::Vector2f(0.f));
  } else if (name == "brightness") {
    filter.brightness = true;
    filter.value = value;
    filter.matrix = Rml::Matrix4f::Diag(value, value, value, 1.f);
  } else if (name == "contrast") {
    const float grey = .5f - .5f * value;
    filter.matrix = Rml::Matrix4f::Diag(value, value, value, 1.f);
    filter.matrix.SetColumn(3, Rml::Vector4f(grey, grey, grey, 1.f));
  } else if (name == "invert") {
    const float v = Rml::Math::Clamp(value, 0.f, 1.f);
    const float inverted = 1.f - 2.f * v;
    filter.matrix = Rml::Matrix4f::Diag(inverted, inverted, inverted, 1.f);
    filter.matrix.SetColumn(3, Rml::Vector4f(v, v, v, 1.f));
  } else if (name == "grayscale") {
    const float r = 1.f - value, x = .2126f * value, y = .7152f * value, z = .0722f * value;
    filter.matrix = rows({x + r, y, z}, {x, y + r, z}, {x, y, z + r});
  } else if (name == "sepia") {
    const float r = 1.f - value;
    filter.matrix = rows({.393f * value + r, .769f * value, .189f * value}, {.349f * value, .686f * value + r, .168f * value},
                         {.272f * value, .534f * value, .131f * value + r});
  } else if (name == "hue-rotate") {
    const float s = Rml::Math::Sin(value), c = Rml::Math::Cos(value);
    filter.matrix = rows({.213f + .787f * c - .213f * s, .715f - .715f * c - .715f * s, .072f - .072f * c + .928f * s},
                         {.213f - .213f * c + .143f * s, .715f + .285f * c + .140f * s, .072f - .072f * c - .283f * s},
                         {.213f - .213f * c - .787f * s, .715f - .715f * c + .715f * s, .072f + .928f * c + .072f * s});
  } else if (name == "saturate") {
    filter.matrix = rows({.213f + .787f * value, .715f - .715f * value, .072f - .072f * value},
                         {.213f - .213f * value, .715f + .285f * value, .072f - .072f * value},
                         {.213f - .213f * value, .715f - .715f * value, .072f + .928f * value});
  } else {
    valid = false;
  }
  return filter;
}

// Main thread. RmlUi renders through this; each frame's draws and layer operations go into a
// Frame the GL thread replays.
class Recorder final : public Rml::RenderInterface {
public:
  explicit Recorder(bool effects) : effects_(effects) {}

  void begin(int x, int y, int width, int height) {
    frame_ = std::make_shared<Frame>();
    frame_->commands.reserve(last_commands_);
    frame_->x = x;
    frame_->y = y;
    frame_->width = width;
    frame_->height = height;
    depth_ = 0;
    pushes_.assign(1, kNone);
    folded_.assign(1, false);
    scissored_ = false;
    transform_.reset();
    clip_enabled_ = false;
    clip_.reset();
  }

  // Nothing drawn, nothing to free and nothing waiting: the GL thread has no work this frame.
  bool idle() const { return !pending_ && dead_geometry_.empty() && dead_textures_.empty(); }

  void publish() {
    auto& frame = *frame_;
    last_commands_ = frame.commands.size();
    frame.dead_geometry = std::move(dead_geometry_);
    frame.dead_textures = std::move(dead_textures_);
    dead_geometry_.clear();
    dead_textures_.clear();
    if (pending_) {
      // The earlier frame was never presented; its saved layers and releases still have to reach the GL thread.
      frame.prelude = std::move(pending_->prelude);
      keep_saved_layers(pending_->commands, frame.prelude);
      frame.dead_geometry.insert(frame.dead_geometry.end(), pending_->dead_geometry.begin(),
                                 pending_->dead_geometry.end());
      frame.dead_textures.insert(frame.dead_textures.end(), pending_->dead_textures.begin(),
                                 pending_->dead_textures.end());
    }
    pending_ = std::move(frame_);
  }

  std::shared_ptr<Frame> take() { return std::move(pending_); }
  bool pending_draws() const { return pending_ && (!pending_->commands.empty() || !pending_->prelude.empty()); }

  bool shown = false;

  Rml::CompiledGeometryHandle CompileGeometry(Rml::Span<const Rml::Vertex> vertices, Rml::Span<const int> indices) override {
    auto geometry = std::make_shared<Geometry>();
    geometry->vertices.assign(vertices.begin(), vertices.end());
    geometry->indices.assign(indices.begin(), indices.end());
    geometry->index_count = static_cast<GLsizei>(indices.size());
    return hold(std::move(geometry));
  }

  void RenderGeometry(Rml::CompiledGeometryHandle geometry, Rml::Vector2f translation, Rml::TextureHandle texture) override {
    push(geometry, translation, texture, nullptr);
  }

  void ReleaseGeometry(Rml::CompiledGeometryHandle geometry) override {
    auto* holder = &held<Geometry>(geometry);
    dead_geometry_.push_back(std::move(*holder));
    delete holder;
  }

  Rml::TextureHandle LoadTexture(Rml::Vector2i& dimensions, const Rml::String& source) override {
    if (const auto runtime = aurora::rmlui::load_runtime_texture(source)) {
      const std::size_t size = std::size_t{runtime->width} * runtime->height * 4;
      if (runtime->width == 0 || runtime->height == 0 || runtime->rgba8.size() < size) {
        Log.error("Runtime texture provider returned an invalid texture for {}", source);
        return {};
      }
      auto texture = std::make_shared<Texture>();
      texture->width = static_cast<int>(runtime->width);
      texture->height = static_cast<int>(runtime->height);
      texture->mipmaps = runtime->generateMipmaps;
      const auto* texels = reinterpret_cast<const Rml::byte*>(runtime->rgba8.data());
      texture->pixels.assign(texels, texels + size);
      if (!runtime->premultipliedAlpha) {
        premultiply(texture->pixels.data(), size);
      }
      dimensions = {texture->width, texture->height};
      return hold(std::move(texture));
    }
    auto texture = load_png(source);
    if (!texture) {
      Log.error("Could not load texture {}", source);
      return {};
    }
    dimensions = {texture->width, texture->height};
    return hold(std::move(texture));
  }

  Rml::TextureHandle GenerateTexture(Rml::Span<const Rml::byte> source, Rml::Vector2i dimensions) override {
    auto texture = std::make_shared<Texture>();
    texture->width = dimensions.x;
    texture->height = dimensions.y;
    texture->pixels.assign(source.begin(), source.end());
    return hold(std::move(texture));
  }

  void ReleaseTexture(Rml::TextureHandle texture) override {
    auto* holder = &held<Texture>(texture);
    dead_textures_.push_back(std::move(*holder));
    delete holder;
  }

  void EnableScissorRegion(bool enable) override { scissored_ = enable; }
  void SetScissorRegion(Rml::Rectanglei region) override { scissor_ = region; }

  void EnableClipMask(bool enable) override { clip_enabled_ = enable; }

  void RenderToClipMask(Rml::ClipMaskOperation operation, Rml::CompiledGeometryHandle geometry,
                        Rml::Vector2f translation) override {
    if (!effects_ || geometry == 0) {
      return;
    }
    auto mask = operation == Rml::ClipMaskOperation::Intersect && clip_ ? std::make_shared<ClipMask>(*clip_)
                                                                         : std::make_shared<ClipMask>();
    if (mask->empty() && operation == Rml::ClipMaskOperation::Intersect) {
      operation = Rml::ClipMaskOperation::Set;
    }
    mask->push_back({operation, held<Geometry>(geometry), translation, transform_});
    clip_ = std::move(mask);
  }

  void SetTransform(const Rml::Matrix4f* transform) override {
    transform_ = transform != nullptr ? std::make_shared<const Rml::Matrix4f>(*transform) : nullptr;
  }

  Rml::LayerHandle PushLayer() override {
    if (!frame_) {
      return {};
    }
    ++depth_;
    pushes_.resize(depth_ + 1);
    folded_.resize(depth_ + 1);
    pushes_[depth_] = frame_->commands.size();
    folded_[depth_] = false;
    Command command;
    command.op = Op::Push;
    command.layer = depth_;
    frame_->commands.push_back(std::move(command));
    return static_cast<Rml::LayerHandle>(depth_);
  }

  void CompositeLayers(Rml::LayerHandle source, Rml::LayerHandle destination, Rml::BlendMode blend,
                       Rml::Span<const Rml::CompiledFilterHandle> handles) override {
    if (!frame_) {
      return;
    }
    const int from = static_cast<int>(source), to = static_cast<int>(destination);
    std::vector<Filter> filters;
    for (const auto handle : handles) {
      if (handle != 0) filters.push_back(*reinterpret_cast<const Filter*>(handle));
    }
    if (!effects_) {
      // Without effects a layer is never drawn offscreen: opacity and brightness scale its draws' colours.
      if (from > 0 && from <= depth_) fold(from, tint_of(filters));
      return;
    }
    if (from > 0 && from == depth_ && to == from - 1 && blend == Rml::BlendMode::Blend && foldable(from, filters)) {
      fold(from, tint_of(filters));
      return;
    }
    Command command;
    command.op = Op::Composite;
    command.layer = depth_;
    command.source = from;
    command.destination = to;
    command.blend = blend;
    if (!filters.empty()) command.filters = std::make_shared<const std::vector<Filter>>(std::move(filters));
    command.scissor = scissor_;
    command.scissored = scissored_;
    command.clip = clip();
    frame_->commands.push_back(std::move(command));
  }

  void PopLayer() override {
    if (!frame_ || depth_ == 0) {
      return;
    }
    if (!folded_[depth_]) {
      Command command;
      command.op = Op::Pop;
      command.layer = depth_;
      frame_->commands.push_back(std::move(command));
      hoist(depth_);
    }
    --depth_;
  }

  Rml::TextureHandle SaveLayerAsTexture() override {
    if (!frame_ || !scissored_ || scissor_.Width() <= 0 || scissor_.Height() <= 0) {
      return {};
    }
    auto texture = std::make_shared<Texture>();
    texture->width = scissor_.Width();
    texture->height = scissor_.Height();
    Command command;
    command.op = Op::SaveTexture;
    command.layer = depth_;
    command.texture = texture;
    command.scissor = scissor_;
    frame_->commands.push_back(std::move(command));
    return hold(std::move(texture));
  }

  Rml::CompiledFilterHandle SaveLayerAsMaskImage() override {
    if (!frame_ || depth_ == 0) {
      return {};
    }
    if (!effects_) {
      // The mask's own draws are dropped with the layer; the masked content is drawn unmasked.
      auto& commands = frame_->commands;
      if (!folded_[depth_]) {
        commands.erase(commands.begin() + static_cast<std::ptrdiff_t>(pushes_[depth_]), commands.end());
        folded_[depth_] = true;
      }
      return {};
    }
    auto mask = std::make_shared<MaskImage>();
    Command command;
    command.op = Op::SaveMask;
    command.layer = depth_;
    command.mask = mask;
    frame_->commands.push_back(std::move(command));
    auto* filter = new Filter();
    filter->kind = FilterKind::Mask;
    filter->mask = std::move(mask);
    return reinterpret_cast<Rml::CompiledFilterHandle>(filter);
  }

  Rml::CompiledFilterHandle CompileFilter(const Rml::String& name, const Rml::Dictionary& parameters) override {
    bool valid = false;
    Filter filter = compile_filter(name, parameters, valid);
    if (!valid) {
      Log.warn("RmlUi filter {} is not supported", name);
      return {};
    }
    return reinterpret_cast<Rml::CompiledFilterHandle>(new Filter(std::move(filter)));
  }

  void ReleaseFilter(Rml::CompiledFilterHandle filter) override { delete reinterpret_cast<Filter*>(filter); }

  Rml::CompiledShaderHandle CompileShader(const Rml::String& name, const Rml::Dictionary& parameters) override {
    auto gradient = std::make_shared<Gradient>();
    const bool repeating = Rml::Get(parameters, "repeating", false);
    if (name == "linear-gradient") {
      gradient->function = 0;
      gradient->p = Rml::Get(parameters, "p0", Rml::Vector2f(0.f));
      gradient->v = Rml::Get(parameters, "p1", Rml::Vector2f(0.f)) - gradient->p;
    } else if (name == "radial-gradient") {
      gradient->function = 1;
      gradient->p = Rml::Get(parameters, "center", Rml::Vector2f(0.f));
      gradient->v = Rml::Vector2f(1.f) / Rml::Get(parameters, "radius", Rml::Vector2f(1.f));
    } else if (name == "conic-gradient") {
      gradient->function = 2;
      gradient->p = Rml::Get(parameters, "center", Rml::Vector2f(0.f));
      const float angle = Rml::Get(parameters, "angle", 0.f);
      gradient->v = {Rml::Math::Cos(angle), Rml::Math::Sin(angle)};
    } else {
      Log.warn("RmlUi shader {} is not supported", name);
      return {};
    }
    gradient->function += repeating ? 3 : 0;
    if (const auto it = parameters.find("color_stop_list");
        it != parameters.end() && it->second.GetType() == Rml::Variant::COLORSTOPLIST) {
      const auto& stops = it->second.GetReference<Rml::ColorStopList>();
      gradient->stops = std::min(static_cast<int>(stops.size()), kMaxStops);
      for (int i = 0; i < gradient->stops; ++i) {
        gradient->positions[i] = stops[i].position.number;
        const auto colour = stops[i].color;
        gradient->colors[i][0] = colour.red / 255.f;
        gradient->colors[i][1] = colour.green / 255.f;
        gradient->colors[i][2] = colour.blue / 255.f;
        gradient->colors[i][3] = colour.alpha / 255.f;
      }
    }
    return hold<const Gradient>(std::move(gradient));
  }

  void RenderShader(Rml::CompiledShaderHandle shader, Rml::CompiledGeometryHandle geometry, Rml::Vector2f translation,
                    Rml::TextureHandle texture) override {
    push(geometry, translation, texture, held<const Gradient>(shader));
  }

  void ReleaseShader(Rml::CompiledShaderHandle shader) override { delete &held<const Gradient>(shader); }

private:
  std::shared_ptr<const ClipMask> clip() const { return clip_enabled_ ? clip_ : nullptr; }

  std::size_t content_start(int layer) const { return pushes_[layer] + (folded_[layer] ? 0 : 1); }

  static std::array<float, 4> tint_of(const std::vector<Filter>& filters) {
    std::array<float, 4> tint{1.f, 1.f, 1.f, 1.f};
    for (const auto& filter : filters) {
      if (filter.kind == FilterKind::Opacity) {
        for (auto& c : tint) c *= filter.value;
      } else if (filter.brightness) {
        for (int c = 0; c < 3; ++c) tint[c] *= filter.value;
      }
    }
    return tint;
  }

  // Scaling the draws' colours gives the composited result exactly for brightness, and for opacity
  // when one draw is all the layer holds.
  bool foldable(int layer, const std::vector<Filter>& filters) const {
    const auto& commands = frame_->commands;
    std::size_t draws = 0;
    for (std::size_t i = content_start(layer); i < commands.size(); ++i) {
      if (commands[i].op != Op::Draw) return false;
      ++draws;
    }
    for (const auto& filter : filters) {
      const bool exact = filter.brightness || (filter.kind == FilterKind::Opacity && draws <= 1);
      if (!exact) return false;
    }
    return true;
  }

  void fold(int layer, const std::array<float, 4>& tint) {
    auto& commands = frame_->commands;
    for (std::size_t i = content_start(layer); i < commands.size(); ++i) {
      auto& command = commands[i];
      if (command.layer != layer) continue;
      command.layer = layer - 1;
      if (command.op == Op::Draw) {
        for (int c = 0; c < 4; ++c) command.tint[c] *= tint[c];
      }
    }
    if (!folded_[layer]) {
      commands.erase(commands.begin() + static_cast<std::ptrdiff_t>(pushes_[layer]));
      folded_[layer] = true;
    }
  }

  // A layer that reads nothing from the window, and whose result goes only into the window or a
  // saved texture, renders before the window's pass.
  void hoist(int layer) {
    auto& commands = frame_->commands;
    const std::size_t start = pushes_[layer];
    if (commands[start].hoisted) return;
    std::vector<const MaskImage*> masks;
    for (std::size_t i = start; i < commands.size(); ++i) {
      const auto& c = commands[i];
      if (c.op == Op::SaveMask) masks.push_back(c.mask.get());
      if (c.op != Op::Composite) continue;
      if (c.source == 0 || (layer > 1 && c.destination < layer)) return;
      if (!c.filters) continue;
      for (const auto& f : *c.filters) {
        if (f.kind == FilterKind::Mask && std::find(masks.begin(), masks.end(), f.mask.get()) == masks.end()) return;
      }
    }
    for (std::size_t i = start; i < commands.size(); ++i) commands[i].hoisted = true;
    frame_->hoisted = true;
  }

  // Hoisted layers that save a texture, without their composites into the window.
  static void keep_saved_layers(const std::vector<Command>& commands, std::vector<Command>& out) {
    for (std::size_t i = 0; i < commands.size(); ++i) {
      if (!commands[i].hoisted || commands[i].op != Op::Push) continue;
      const int layer = commands[i].layer;
      std::size_t end = i;
      bool saves = false;
      while (end < commands.size() && !(commands[end].op == Op::Pop && commands[end].layer == layer)) {
        saves |= commands[end].op == Op::SaveTexture;
        ++end;
      }
      if (saves && end < commands.size()) {
        out.insert(out.end(), commands.begin() + static_cast<std::ptrdiff_t>(i),
                   commands.begin() + static_cast<std::ptrdiff_t>(end) + 1);
      }
      i = end;
    }
  }

  void push(Rml::CompiledGeometryHandle geometry, Rml::Vector2f translation, Rml::TextureHandle texture,
            std::shared_ptr<const Gradient> gradient) {
    if (!frame_ || geometry == 0) {
      return;
    }
    Command command;
    command.layer = depth_;
    command.geometry = held<Geometry>(geometry);
    if (texture != 0) command.texture = held<Texture>(texture);
    command.gradient = std::move(gradient);
    command.transform = transform_;
    command.clip = clip();
    command.translation = translation;
    command.scissor = scissor_;
    command.scissored = scissored_;
    frame_->commands.push_back(std::move(command));
  }

  static std::shared_ptr<Texture> load_png(const Rml::String& source) {
    auto* files = Rml::GetFileInterface();
    const Rml::FileHandle file = files != nullptr ? files->Open(source) : Rml::FileHandle{};
    if (file == Rml::FileHandle{}) {
      return nullptr;
    }
    std::vector<Rml::byte> data(files->Length(file));
    const std::size_t read = files->Read(data.data(), data.size(), file);
    files->Close(file);
    SDL_IOStream* stream = SDL_IOFromConstMem(data.data(), read);
    SDL_Surface* loaded = stream != nullptr ? SDL_LoadPNG_IO(stream, true) : nullptr;
    SDL_Surface* rgba = loaded != nullptr ? SDL_ConvertSurface(loaded, SDL_PIXELFORMAT_RGBA32) : nullptr;
    if (loaded != nullptr) SDL_DestroySurface(loaded);
    if (rgba == nullptr) {
      Log.warn("Could not decode image {}: {}", source, SDL_GetError());
      return nullptr;
    }
    auto texture = std::make_shared<Texture>();
    texture->width = rgba->w;
    texture->height = rgba->h;
    const std::size_t row = std::size_t{static_cast<unsigned>(rgba->w)} * 4;
    texture->pixels.resize(row * rgba->h);
    for (int y = 0; y < rgba->h; ++y) {
      std::memcpy(texture->pixels.data() + row * y, static_cast<const Rml::byte*>(rgba->pixels) + std::size_t(rgba->pitch) * y,
                  row);
    }
    SDL_DestroySurface(rgba);
    premultiply(texture->pixels.data(), texture->pixels.size());
    return texture;
  }

  const bool effects_;
  std::shared_ptr<Frame> frame_, pending_;
  std::size_t last_commands_ = 0;
  int depth_ = 0;
  std::vector<std::size_t> pushes_; // command index of each live layer's Push
  std::vector<bool> folded_;        // the layer's Push was removed and its draws go to its parent
  Rml::Rectanglei scissor_;
  bool scissored_ = false;
  std::shared_ptr<const Rml::Matrix4f> transform_;
  bool clip_enabled_ = false;
  std::shared_ptr<const ClipMask> clip_;
  std::vector<std::shared_ptr<Geometry>> dead_geometry_;
  std::vector<std::shared_ptr<Texture>> dead_textures_;
};

Recorder& recorder() {
  // RmlUi releases its resources during Rml::Shutdown, which may run after static destruction starts.
  static auto* instance = new Recorder(effects());
  return *instance;
}

// GL thread.
constexpr const char* kVertex = R"(#version 300 es
uniform vec2 u_translate;
uniform mat4 u_transform;
layout(location = 0) in vec2 a_position;
layout(location = 1) in vec4 a_color;
layout(location = 2) in vec2 a_uv;
out vec2 v_uv;
out vec4 v_color;
void main() {
  v_uv = a_uv;
  v_color = a_color;
  gl_Position = u_transform * vec4(a_position + u_translate, 0.0, 1.0);
}
)";

constexpr const char* kTextured = R"(#version 300 es
precision mediump float;
uniform sampler2D u_texture;
uniform vec4 u_tint;
in vec2 v_uv;
in vec4 v_color;
out vec4 o_color;
void main() { o_color = v_color * texture(u_texture, v_uv) * u_tint; }
)";

constexpr const char* kGradient = R"(#version 300 es
precision highp float;
#define MAX_STOPS 16
uniform int u_function;
uniform vec2 u_p;
uniform vec2 u_v;
uniform vec4 u_stop_colors[MAX_STOPS];
uniform float u_stop_positions[MAX_STOPS];
uniform int u_stops;
uniform vec4 u_tint;
in vec2 v_uv;
in vec4 v_color;
out vec4 o_color;
void main() {
  float t = 0.0;
  int f = u_function % 3;
  if (f == 0) {
    t = dot(u_v, v_uv - u_p) / dot(u_v, u_v);
  } else if (f == 1) {
    t = length(u_v * (v_uv - u_p));
  } else {
    vec2 V = mat2(u_v.x, -u_v.y, u_v.y, u_v.x) * (v_uv - u_p);
    t = 0.5 + atan(-V.x, V.y) / (2.0 * 3.14159265);
  }
  if (u_function >= 3) {
    float t0 = u_stop_positions[0];
    float t1 = u_stop_positions[u_stops - 1];
    t = t0 + mod(t - t0, t1 - t0);
  }
  vec4 color = u_stop_colors[0];
  for (int i = 1; i < u_stops; i++) {
    color = mix(color, u_stop_colors[i], smoothstep(u_stop_positions[i - 1], u_stop_positions[i], t));
  }
  o_color = v_color * color * u_tint;
}
)";

// Full-target quads for compositing and filters; a_position is already in clip space.
constexpr const char* kQuad = R"(#version 300 es
uniform vec2 u_uv_offset;
uniform vec2 u_uv_scale;
layout(location = 0) in vec2 a_position;
layout(location = 2) in vec2 a_uv;
out vec2 v_uv;
void main() {
  v_uv = a_uv * u_uv_scale + u_uv_offset;
  gl_Position = vec4(a_position, 0.0, 1.0);
}
)";

constexpr const char* kPassthrough = R"(#version 300 es
precision mediump float;
uniform sampler2D u_texture;
uniform vec4 u_tint;
in vec2 v_uv;
out vec4 o_color;
void main() { o_color = texture(u_texture, v_uv) * u_tint; }
)";

// Premultiplied colours, no alpha transform: the constant column is scaled by alpha.
constexpr const char* kColorMatrix = R"(#version 300 es
precision mediump float;
uniform sampler2D u_texture;
uniform mat4 u_color_matrix;
in vec2 v_uv;
out vec4 o_color;
void main() {
  vec4 color = texture(u_texture, v_uv);
  o_color = vec4(vec3(u_color_matrix * color), color.a);
}
)";

constexpr const char* kBlendMask = R"(#version 300 es
precision mediump float;
uniform sampler2D u_texture;
uniform sampler2D u_mask;
in vec2 v_uv;
out vec4 o_color;
void main() { o_color = texture(u_texture, v_uv) * texture(u_mask, v_uv).a; }
)";

constexpr const char* kDropShadow = R"(#version 300 es
precision highp float;
uniform sampler2D u_texture;
uniform vec2 u_tex_min;
uniform vec2 u_tex_max;
uniform vec4 u_color;
in vec2 v_uv;
out vec4 o_color;
void main() {
  vec2 inside = step(u_tex_min, v_uv) * step(v_uv, u_tex_max);
  o_color = texture(u_texture, v_uv).a * inside.x * inside.y * u_color;
}
)";

constexpr const char* kBlurVertex = R"(#version 300 es
#define BLUR_SIZE 7
#define BLUR_NUM_WEIGHTS 4
uniform vec2 u_texel_offset;
layout(location = 0) in vec2 a_position;
layout(location = 2) in vec2 a_uv;
out vec2 v_uvs[BLUR_SIZE];
void main() {
  for (int i = 0; i < BLUR_SIZE; i++) v_uvs[i] = a_uv - float(i - BLUR_NUM_WEIGHTS + 1) * u_texel_offset;
  gl_Position = vec4(a_position, 0.0, 1.0);
}
)";

constexpr const char* kBlur = R"(#version 300 es
precision highp float;
#define BLUR_SIZE 7
#define BLUR_NUM_WEIGHTS 4
uniform sampler2D u_texture;
uniform float u_weights[BLUR_NUM_WEIGHTS];
uniform vec2 u_tex_min;
uniform vec2 u_tex_max;
in vec2 v_uvs[BLUR_SIZE];
out vec4 o_color;
void main() {
  vec4 color = vec4(0.0);
  for (int i = 0; i < BLUR_SIZE; i++) {
    vec2 inside = step(u_tex_min, v_uvs[i]) * step(v_uvs[i], u_tex_max);
    color += texture(u_texture, v_uvs[i]) * inside.x * inside.y * u_weights[abs(i - BLUR_NUM_WEIGHTS + 1)];
  }
  o_color = color;
}
)";
static_assert(ui_blur::kSize == 7 && ui_blur::kWeights == 4, "kBlur and kBlurVertex hard-code the blur size");

struct Program {
  GLuint name = 0;
  GLint translate = -1, transform = -1, tint = -1;
  GLint function = -1, p = -1, v = -1, stop_colors = -1, stop_positions = -1, stops = -1;
  GLint uv_offset = -1, uv_scale = -1, texel_offset = -1, weights = -1, tex_min = -1, tex_max = -1, color = -1,
        color_matrix = -1;
};

struct Target {
  GLuint texture = 0, framebuffer = 0;
  bool stencil = false;
};

enum class Use : std::uint8_t { Free, Busy, Held };

struct Gl {
  bool ready = false, failed = false;
  Program textured, gradient, passthrough, color_matrix, blend_mask, drop_shadow, blur;
  GLuint vertex_array = 0, white = 0, framebuffer = 0;
  Geometry quad;
  int window_stencil = -1; // stencil bits of the window's framebuffer, -1 until read
  bool reported_no_stencil = false, target_stencil_failed = false;
  int width = 0, height = 0;
  std::vector<Target> targets;
  std::vector<Use> uses;
  std::size_t peak = 0;
  GLuint stencil = 0;
  std::size_t stencil_bytes = 0;
  std::shared_ptr<const ClipMask> layer_clip, window_clip;
  int layer_test = 0, window_test = 0;
  bool used = false;
  int idle = 0;
} gl;

GLuint compile(GLenum type, const char* source) {
  const GLuint shader = glCreateShader(type);
  glShaderSource(shader, 1, &source, nullptr);
  glCompileShader(shader);
  GLint ok = GL_FALSE;
  glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
  if (ok != GL_TRUE) {
    char log[1024] = {};
    glGetShaderInfoLog(shader, sizeof(log), nullptr, log);
    Log.error("RmlUi shader failed to compile: {}", log);
    glDeleteShader(shader);
    return 0;
  }
  return shader;
}

bool link(Program& program, const char* vertex_source, const char* fragment_source) {
  const GLuint vertex = compile(GL_VERTEX_SHADER, vertex_source);
  const GLuint fragment = compile(GL_FRAGMENT_SHADER, fragment_source);
  if (vertex == 0 || fragment == 0) {
    return false;
  }
  program.name = glCreateProgram();
  glAttachShader(program.name, vertex);
  glAttachShader(program.name, fragment);
  glLinkProgram(program.name);
  glDeleteShader(vertex);
  glDeleteShader(fragment);
  GLint ok = GL_FALSE;
  glGetProgramiv(program.name, GL_LINK_STATUS, &ok);
  if (ok != GL_TRUE) {
    char log[1024] = {};
    glGetProgramInfoLog(program.name, sizeof(log), nullptr, log);
    Log.error("RmlUi program failed to link: {}", log);
    return false;
  }
  const auto at = [&](const char* uniform) { return glGetUniformLocation(program.name, uniform); };
  program.translate = at("u_translate");
  program.transform = at("u_transform");
  program.tint = at("u_tint");
  program.function = at("u_function");
  program.p = at("u_p");
  program.v = at("u_v");
  program.stop_colors = at("u_stop_colors");
  program.stop_positions = at("u_stop_positions");
  program.stops = at("u_stops");
  program.uv_offset = at("u_uv_offset");
  program.uv_scale = at("u_uv_scale");
  program.texel_offset = at("u_texel_offset");
  program.weights = at("u_weights");
  program.tex_min = at("u_tex_min");
  program.tex_max = at("u_tex_max");
  program.color = at("u_color");
  program.color_matrix = at("u_color_matrix");
  glUseProgram(program.name);
  glUniform1i(at("u_texture"), 0);
  glUniform1i(at("u_mask"), 1);
  return true;
}

bool ready() {
  if (gl.ready || gl.failed) {
    return gl.ready;
  }
  gl.failed = true;
  if (!link(gl.textured, kVertex, kTextured) || !link(gl.gradient, kVertex, kGradient)) {
    return false;
  }
  if (effects() && (!link(gl.passthrough, kQuad, kPassthrough) || !link(gl.color_matrix, kQuad, kColorMatrix) ||
                    !link(gl.blend_mask, kQuad, kBlendMask) || !link(gl.drop_shadow, kQuad, kDropShadow) ||
                    !link(gl.blur, kBlurVertex, kBlur))) {
    return false;
  }
  glGenVertexArrays(1, &gl.vertex_array);
  glGenFramebuffers(1, &gl.framebuffer);
  glGenTextures(1, &gl.white);
  glBindTexture(GL_TEXTURE_2D, gl.white);
  const std::uint32_t white = 0xffffffff;
  glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, &white);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
  const auto corner = [](float x, float y) {
    Rml::Vertex v;
    v.position = {x, y};
    v.colour = Rml::ColourbPremultiplied(255);
    v.tex_coord = {(x + 1.f) / 2.f, (y + 1.f) / 2.f};
    return v;
  };
  gl.quad.vertices = {corner(-1.f, -1.f), corner(1.f, -1.f), corner(1.f, 1.f), corner(-1.f, 1.f)};
  gl.quad.indices = {0, 1, 2, 0, 2, 3};
  gl.quad.index_count = 6;
  gl.failed = false;
  gl.ready = true;
  return true;
}

// The GL state the UI changes, put back afterwards for Starlet's renderer and the overlay.
struct SavedState {
  GLint program, vertex_array, array_buffer, active_texture, texture, texture1, sampler, sampler1, draw_framebuffer,
      read_framebuffer, renderbuffer, unpack_buffer;
  GLint unpack_row_length, unpack_skip_rows, unpack_skip_pixels, unpack_alignment;
  GLint viewport[4], scissor_box[4];
  GLint blend_src_rgb, blend_dst_rgb, blend_src_alpha, blend_dst_alpha, blend_eq_rgb, blend_eq_alpha;
  GLint stencil[2][6], stencil_writemask[2], clear_stencil;
  GLfloat clear_color[4];
  GLboolean blend, scissor, depth, stencil_test, cull, color_mask[4];

  void save() {
    glGetIntegerv(GL_CURRENT_PROGRAM, &program);
    glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &vertex_array);
    glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &array_buffer);
    glGetIntegerv(GL_ACTIVE_TEXTURE, &active_texture);
    glActiveTexture(GL_TEXTURE1);
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &texture1);
    glGetIntegerv(GL_SAMPLER_BINDING, &sampler1);
    glActiveTexture(GL_TEXTURE0);
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &texture);
    glGetIntegerv(GL_SAMPLER_BINDING, &sampler);
    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &draw_framebuffer);
    glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &read_framebuffer);
    glGetIntegerv(GL_RENDERBUFFER_BINDING, &renderbuffer);
    glGetIntegerv(GL_PIXEL_UNPACK_BUFFER_BINDING, &unpack_buffer);
    glGetIntegerv(GL_UNPACK_ROW_LENGTH, &unpack_row_length);
    glGetIntegerv(GL_UNPACK_SKIP_ROWS, &unpack_skip_rows);
    glGetIntegerv(GL_UNPACK_SKIP_PIXELS, &unpack_skip_pixels);
    glGetIntegerv(GL_UNPACK_ALIGNMENT, &unpack_alignment);
    glGetIntegerv(GL_VIEWPORT, viewport);
    glGetIntegerv(GL_SCISSOR_BOX, scissor_box);
    glGetIntegerv(GL_BLEND_SRC_RGB, &blend_src_rgb);
    glGetIntegerv(GL_BLEND_DST_RGB, &blend_dst_rgb);
    glGetIntegerv(GL_BLEND_SRC_ALPHA, &blend_src_alpha);
    glGetIntegerv(GL_BLEND_DST_ALPHA, &blend_dst_alpha);
    glGetIntegerv(GL_BLEND_EQUATION_RGB, &blend_eq_rgb);
    glGetIntegerv(GL_BLEND_EQUATION_ALPHA, &blend_eq_alpha);
    constexpr GLenum kStencil[2][6] = {
        {GL_STENCIL_FUNC, GL_STENCIL_REF, GL_STENCIL_VALUE_MASK, GL_STENCIL_FAIL, GL_STENCIL_PASS_DEPTH_FAIL,
         GL_STENCIL_PASS_DEPTH_PASS},
        {GL_STENCIL_BACK_FUNC, GL_STENCIL_BACK_REF, GL_STENCIL_BACK_VALUE_MASK, GL_STENCIL_BACK_FAIL,
         GL_STENCIL_BACK_PASS_DEPTH_FAIL, GL_STENCIL_BACK_PASS_DEPTH_PASS}};
    for (int face = 0; face < 2; ++face) {
      for (int i = 0; i < 6; ++i) glGetIntegerv(kStencil[face][i], &stencil[face][i]);
    }
    glGetIntegerv(GL_STENCIL_WRITEMASK, &stencil_writemask[0]);
    glGetIntegerv(GL_STENCIL_BACK_WRITEMASK, &stencil_writemask[1]);
    glGetIntegerv(GL_STENCIL_CLEAR_VALUE, &clear_stencil);
    glGetFloatv(GL_COLOR_CLEAR_VALUE, clear_color);
    blend = glIsEnabled(GL_BLEND);
    scissor = glIsEnabled(GL_SCISSOR_TEST);
    depth = glIsEnabled(GL_DEPTH_TEST);
    stencil_test = glIsEnabled(GL_STENCIL_TEST);
    cull = glIsEnabled(GL_CULL_FACE);
    glGetBooleanv(GL_COLOR_WRITEMASK, color_mask);
  }

  void restore() const {
    glUseProgram(static_cast<GLuint>(program));
    glBindVertexArray(static_cast<GLuint>(vertex_array));
    glBindBuffer(GL_ARRAY_BUFFER, static_cast<GLuint>(array_buffer));
    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(texture1));
    glBindSampler(1, static_cast<GLuint>(sampler1));
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(texture));
    glBindSampler(0, static_cast<GLuint>(sampler));
    glActiveTexture(static_cast<GLenum>(active_texture));
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, static_cast<GLuint>(draw_framebuffer));
    glBindFramebuffer(GL_READ_FRAMEBUFFER, static_cast<GLuint>(read_framebuffer));
    glBindRenderbuffer(GL_RENDERBUFFER, static_cast<GLuint>(renderbuffer));
    glBindBuffer(GL_PIXEL_UNPACK_BUFFER, static_cast<GLuint>(unpack_buffer));
    glPixelStorei(GL_UNPACK_ROW_LENGTH, unpack_row_length);
    glPixelStorei(GL_UNPACK_SKIP_ROWS, unpack_skip_rows);
    glPixelStorei(GL_UNPACK_SKIP_PIXELS, unpack_skip_pixels);
    glPixelStorei(GL_UNPACK_ALIGNMENT, unpack_alignment);
    glViewport(viewport[0], viewport[1], viewport[2], viewport[3]);
    glScissor(scissor_box[0], scissor_box[1], scissor_box[2], scissor_box[3]);
    glBlendFuncSeparate(blend_src_rgb, blend_dst_rgb, blend_src_alpha, blend_dst_alpha);
    glBlendEquationSeparate(blend_eq_rgb, blend_eq_alpha);
    constexpr GLenum kFaces[2] = {GL_FRONT, GL_BACK};
    for (int face = 0; face < 2; ++face) {
      const auto& s = stencil[face];
      glStencilFuncSeparate(kFaces[face], static_cast<GLenum>(s[0]), s[1], static_cast<GLuint>(s[2]));
      glStencilOpSeparate(kFaces[face], static_cast<GLenum>(s[3]), static_cast<GLenum>(s[4]), static_cast<GLenum>(s[5]));
      glStencilMaskSeparate(kFaces[face], static_cast<GLuint>(stencil_writemask[face]));
    }
    glClearStencil(clear_stencil);
    glClearColor(clear_color[0], clear_color[1], clear_color[2], clear_color[3]);
    const auto set = [](GLenum capability, GLboolean on) { on ? glEnable(capability) : glDisable(capability); };
    set(GL_BLEND, blend);
    set(GL_SCISSOR_TEST, scissor);
    set(GL_DEPTH_TEST, depth);
    set(GL_STENCIL_TEST, stencil_test);
    set(GL_CULL_FACE, cull);
    glColorMask(color_mask[0], color_mask[1], color_mask[2], color_mask[3]);
  }
};

void begin_state() {
  glBindVertexArray(gl.vertex_array);
  glActiveTexture(GL_TEXTURE1);
  glBindSampler(1, 0);
  glActiveTexture(GL_TEXTURE0);
  glBindSampler(0, 0);
  glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
  glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
  glPixelStorei(GL_UNPACK_SKIP_ROWS, 0);
  glPixelStorei(GL_UNPACK_SKIP_PIXELS, 0);
  glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
  glEnable(GL_BLEND);
  glBlendEquation(GL_FUNC_ADD);
  glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
  glDisable(GL_DEPTH_TEST);
  glDisable(GL_STENCIL_TEST);
  glStencilMask(0xff);
  glDisable(GL_CULL_FACE);
  glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
}

void bind_texture(Texture* texture) {
  if (texture == nullptr) {
    glBindTexture(GL_TEXTURE_2D, gl.white);
    return;
  }
  if (texture->name == 0 && !texture->pixels.empty()) {
    glGenTextures(1, &texture->name);
    glBindTexture(GL_TEXTURE_2D, texture->name);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, texture->width, texture->height, 0, GL_RGBA, GL_UNSIGNED_BYTE,
                 texture->pixels.data());
    if (texture->mipmaps) glGenerateMipmap(GL_TEXTURE_2D);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, texture->mipmaps ? GL_LINEAR_MIPMAP_LINEAR : GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    texture->pixels = {};
    return;
  }
  glBindTexture(GL_TEXTURE_2D, texture->name != 0 ? texture->name : gl.white);
}

void bind_geometry(Geometry& geometry) {
  if (geometry.buffers[0] == 0) {
    glGenBuffers(2, geometry.buffers);
    glBindBuffer(GL_ARRAY_BUFFER, geometry.buffers[0]);
    glBufferData(GL_ARRAY_BUFFER, static_cast<GLsizeiptr>(geometry.vertices.size() * sizeof(Rml::Vertex)),
                 geometry.vertices.data(), GL_STATIC_DRAW);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, geometry.buffers[1]);
    glBufferData(GL_ELEMENT_ARRAY_BUFFER, static_cast<GLsizeiptr>(geometry.indices.size() * sizeof(int)),
                 geometry.indices.data(), GL_STATIC_DRAW);
    geometry.vertices = {};
    geometry.indices = {};
  } else {
    glBindBuffer(GL_ARRAY_BUFFER, geometry.buffers[0]);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, geometry.buffers[1]);
  }
  constexpr auto stride = static_cast<GLsizei>(sizeof(Rml::Vertex));
  glEnableVertexAttribArray(0);
  glEnableVertexAttribArray(1);
  glEnableVertexAttribArray(2);
  glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, stride, reinterpret_cast<void*>(offsetof(Rml::Vertex, position)));
  glVertexAttribPointer(1, 4, GL_UNSIGNED_BYTE, GL_TRUE, stride, reinterpret_cast<void*>(offsetof(Rml::Vertex, colour)));
  glVertexAttribPointer(2, 2, GL_FLOAT, GL_FALSE, stride, reinterpret_cast<void*>(offsetof(Rml::Vertex, tex_coord)));
}

void destroy_targets() {
  for (const auto& target : gl.targets) {
    glDeleteFramebuffers(1, &target.framebuffer);
    glDeleteTextures(1, &target.texture);
  }
  if (gl.stencil != 0) glDeleteRenderbuffers(1, &gl.stencil);
  gl.stencil = 0;
  gl.stencil_bytes = 0;
  gl.targets.clear();
  gl.uses.clear();
  gl.layer_clip.reset();
  gl.peak = 0;
  gl.idle = 0;
}

std::size_t target_bytes() {
  return gl.targets.size() * std::size_t(gl.width) * std::size_t(gl.height) * 4 + gl.stencil_bytes;
}

int acquire() {
  gl.used = true;
  for (std::size_t i = 0; i < gl.uses.size(); ++i) {
    if (gl.uses[i] == Use::Free) {
      gl.uses[i] = Use::Busy;
      return static_cast<int>(i);
    }
  }
  Target target;
  glGenTextures(1, &target.texture);
  glBindTexture(GL_TEXTURE_2D, target.texture);
  glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, gl.width, gl.height);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
  glGenFramebuffers(1, &target.framebuffer);
  glBindFramebuffer(GL_DRAW_FRAMEBUFFER, target.framebuffer);
  glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, target.texture, 0);
  gl.targets.push_back(target);
  gl.uses.push_back(Use::Busy);
  if (gl.targets.size() > gl.peak) {
    gl.peak = gl.targets.size();
    Log.info("RmlUi layers use {} offscreen targets of {}x{}, {} KiB", gl.peak, gl.width, gl.height,
             target_bytes() / 1024);
  }
  return static_cast<int>(gl.targets.size() - 1);
}

void hold_target(int target) {
  if (target >= 0) gl.uses[target] = Use::Held;
}

void release_target(int target) {
  if (target >= 0 && gl.uses[target] == Use::Busy) gl.uses[target] = Use::Free;
}

bool attach_stencil(Target& target) {
  if (target.stencil || gl.target_stencil_failed) {
    return target.stencil;
  }
  if (gl.stencil == 0) {
    glGenRenderbuffers(1, &gl.stencil);
    glBindRenderbuffer(GL_RENDERBUFFER, gl.stencil);
    glRenderbufferStorage(GL_RENDERBUFFER, GL_STENCIL_INDEX8, gl.width, gl.height);
    gl.stencil_bytes = std::size_t(gl.width) * std::size_t(gl.height);
  }
  glBindFramebuffer(GL_DRAW_FRAMEBUFFER, target.framebuffer);
  glFramebufferRenderbuffer(GL_DRAW_FRAMEBUFFER, GL_STENCIL_ATTACHMENT, GL_RENDERBUFFER, gl.stencil);
  if (glCheckFramebufferStatus(GL_DRAW_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
    glFramebufferRenderbuffer(GL_DRAW_FRAMEBUFFER, GL_STENCIL_ATTACHMENT, GL_RENDERBUFFER, 0);
    gl.target_stencil_failed = true;
    Log.warn("RmlUi offscreen targets cannot take a stencil buffer; clip masks fall back to rectangles");
    return false;
  }
  target.stencil = true;
  return true;
}

enum class Phase : std::uint8_t { Prelude, Prepare, Window };

struct Pass {
  int width = 0, height = 0; // UI viewport
  int x = 0, y = 0;          // the viewport's lower-left corner in the window
  Rml::Matrix4f projection;
  std::vector<int> layers{-1}; // target of each live layer, -1 for the window
  int bound = -2;
  const Program* program = nullptr;
  int primary = -1, secondary = -1, tertiary = -1;

  Pass(int w, int h, int left, int bottom)
      : width(w), height(h), x(left), y(bottom),
        projection(Rml::Matrix4f::ProjectOrtho(0.f, static_cast<float>(w), static_cast<float>(h), 0.f, -10000.f, 10000.f)) {}

  int target_of(int layer) const { return layer >= 0 && layer < static_cast<int>(layers.size()) ? layers[layer] : -1; }

  void bind(int target) {
    if (bound == target) return;
    if (target < 0) {
      glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
      glViewport(x, y, width, height);
    } else {
      glBindFramebuffer(GL_DRAW_FRAMEBUFFER, gl.targets[target].framebuffer);
      glViewport(0, 0, width, height);
    }
    bound = target;
  }

  void use(const Program& p) {
    if (program == &p) return;
    glUseProgram(p.name);
    program = &p;
  }

  void scissor(int target, bool on, Rml::Rectanglei r) const {
    if (!on) {
      glDisable(GL_SCISSOR_TEST);
      return;
    }
    glEnable(GL_SCISSOR_TEST);
    const int ox = target < 0 ? x : 0, oy = target < 0 ? y : 0;
    glScissor(ox + r.Left(), oy + height - r.Bottom(), std::max(r.Width(), 0), std::max(r.Height(), 0));
  }

  void scissor_flipped(Rml::Rectanglei r) const {
    glEnable(GL_SCISSOR_TEST);
    glScissor(r.Left(), r.Top(), std::max(r.Width(), 0), std::max(r.Height(), 0));
  }

  Rml::Rectanglei flipped(const Command& c) const {
    const auto full = Rml::Rectanglei::FromSize({width, height});
    if (!c.scissored) return full;
    const auto r = Rml::Rectanglei::FromCorners({c.scissor.Left(), height - c.scissor.Bottom()},
                                                {c.scissor.Right(), height - c.scissor.Top()});
    return r.Valid() && r.Intersects(full) ? r.Intersect(full) : Rml::Rectanglei::FromSize({0, 0});
  }

  void quad(Rml::Vector2f uv_offset = {}, Rml::Vector2f uv_scale = Rml::Vector2f(1.f)) {
    glUniform2f(program->uv_offset, uv_offset.x, uv_offset.y);
    glUniform2f(program->uv_scale, uv_scale.x, uv_scale.y);
    bind_geometry(gl.quad);
    glDrawElements(GL_TRIANGLES, gl.quad.index_count, GL_UNSIGNED_INT, nullptr);
  }

  void sample(int target) const { glBindTexture(GL_TEXTURE_2D, gl.targets[target].texture); }

  int ensure(int& slot) {
    if (slot < 0) slot = acquire();
    return slot;
  }

  void geometry(Geometry& g, const Rml::Matrix4f* transform, Rml::Vector2f translation) {
    const Rml::Matrix4f m = transform ? projection * *transform : projection;
    glUniformMatrix4fv(program->transform, 1, GL_FALSE, m.data());
    glUniform2f(program->translate, translation.x, translation.y);
    bind_geometry(g);
    glDrawElements(GL_TRIANGLES, g.index_count, GL_UNSIGNED_INT, nullptr);
  }

  // Renders the clip mask into the bound target's stencil buffer when it holds another, then tests
  // against it.
  void clip(int target, const std::shared_ptr<const ClipMask>& mask) {
    if (!mask) {
      glDisable(GL_STENCIL_TEST);
      return;
    }
    bool has_stencil = false;
    if (target < 0) {
      if (gl.window_stencil < 0) {
        GLint bits = 0;
        glGetIntegerv(GL_STENCIL_BITS, &bits);
        gl.window_stencil = bits;
      }
      has_stencil = gl.window_stencil > 0;
      if (!has_stencil && !std::exchange(gl.reported_no_stencil, true)) {
        Log.warn("The window has no stencil buffer; RmlUi clip masks fall back to rectangles");
      }
    } else {
      has_stencil = attach_stencil(gl.targets[target]);
      bound = -2;
      bind(target);
    }
    if (!has_stencil) {
      glDisable(GL_STENCIL_TEST);
      return;
    }
    auto& holds = target < 0 ? gl.window_clip : gl.layer_clip;
    int& test = target < 0 ? gl.window_test : gl.layer_test;
    glEnable(GL_STENCIL_TEST);
    if (holds != mask) {
      glDisable(GL_SCISSOR_TEST);
      glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);
      use(gl.textured);
      glUniform4f(program->tint, 1.f, 1.f, 1.f, 1.f);
      glBindTexture(GL_TEXTURE_2D, gl.white);
      test = 1;
      for (const auto& step : *mask) {
        switch (step.operation) {
        case Rml::ClipMaskOperation::Set:
        case Rml::ClipMaskOperation::SetInverse: {
          const bool inverse = step.operation == Rml::ClipMaskOperation::SetInverse;
          glClearStencil(inverse ? 1 : 0);
          glClear(GL_STENCIL_BUFFER_BIT);
          glStencilOp(GL_KEEP, GL_KEEP, GL_REPLACE);
          glStencilFunc(GL_ALWAYS, inverse ? 0 : 1, 0xff);
          test = 1;
          break;
        }
        case Rml::ClipMaskOperation::Intersect:
          glStencilOp(GL_KEEP, GL_KEEP, GL_INCR);
          glStencilFunc(GL_ALWAYS, 0, 0xff);
          ++test;
          break;
        }
        geometry(*step.geometry, step.transform.get(), step.translation);
      }
      glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
      glStencilOp(GL_KEEP, GL_KEEP, GL_KEEP);
      holds = mask;
    }
    glStencilFunc(GL_EQUAL, test, 0xff);
  }

  void draw(const Command& c) {
    const int target = target_of(c.layer);
    bind(target);
    clip(target, c.clip);
    const Program& p = c.gradient ? gl.gradient : gl.textured;
    use(p);
    glUniform4fv(p.tint, 1, c.tint.data());
    if (c.gradient) {
      const Gradient& g = *c.gradient;
      glUniform1i(p.function, g.function);
      glUniform2f(p.p, g.p.x, g.p.y);
      glUniform2f(p.v, g.v.x, g.v.y);
      glUniform1i(p.stops, std::max(g.stops, 1));
      glUniform4fv(p.stop_colors, kMaxStops, &g.colors[0][0]);
      glUniform1fv(p.stop_positions, kMaxStops, g.positions);
    } else {
      bind_texture(c.texture.get());
    }
    scissor(target, c.scissored, c.scissor);
    geometry(*c.geometry, c.transform.get(), c.translation);
  }

  void push(const Command& c) {
    const int target = acquire();
    if (static_cast<int>(layers.size()) <= c.layer) layers.resize(c.layer + 1, -1);
    layers[c.layer] = target;
    bind(target);
    glDisable(GL_SCISSOR_TEST);
    glClearColor(0.f, 0.f, 0.f, 0.f);
    glClear(GL_COLOR_BUFFER_BIT);
  }

  void pop(const Command& c) {
    release_target(target_of(c.layer));
    if (c.layer > 0 && c.layer < static_cast<int>(layers.size())) layers.resize(c.layer);
  }

  void copy(int source, int destination, const Command* scissored) {
    bind(destination);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, source < 0 ? 0 : gl.targets[source].framebuffer);
    if (scissored != nullptr) {
      scissor(destination, scissored->scissored, scissored->scissor);
    } else {
      glDisable(GL_SCISSOR_TEST);
    }
    const int sx = source < 0 ? x : 0, sy = source < 0 ? y : 0;
    glBlitFramebuffer(sx, sy, sx + width, sy + height, 0, 0, width, height, GL_COLOR_BUFFER_BIT, GL_NEAREST);
  }

  void blur(float sigma, int source_destination, int temp, Rml::Rectanglei window) {
    const auto params = ui_blur::parameters(sigma);
    Rml::Rectanglei region = window;
    use(gl.passthrough);
    glUniform4f(program->tint, 1.f, 1.f, 1.f, 1.f);
    scissor_flipped(region);
    // Halve with bilinear filtering first, so that large radii blur at a reduced resolution.
    glViewport(0, 0, width / 2, height / 2);
    bound = -2;
    const Rml::Vector2f uv_scale = {width % 2 == 1 ? 1.f - 1.f / static_cast<float>(width) : 1.f,
                                    height % 2 == 1 ? 1.f - 1.f / static_cast<float>(height) : 1.f};
    for (int i = 0; i < params.levels; ++i) {
      region.p0 = (region.p0 + Rml::Vector2i(1)) / 2;
      region.p1 = Rml::Math::Max(region.p1 / 2, region.p0);
      const bool from_source = i % 2 == 0;
      sample(from_source ? source_destination : temp);
      glBindFramebuffer(GL_DRAW_FRAMEBUFFER, gl.targets[from_source ? temp : source_destination].framebuffer);
      scissor_flipped(region);
      quad({}, uv_scale);
    }
    glViewport(0, 0, width, height);
    if (params.levels % 2 == 0) {
      sample(source_destination);
      glBindFramebuffer(GL_DRAW_FRAMEBUFFER, gl.targets[temp].framebuffer);
      quad();
    }
    use(gl.blur);
    const auto weights = ui_blur::weights(params.sigma);
    glUniform1fv(program->weights, ui_blur::kWeights, weights.data());
    glUniform2f(program->tex_min, (region.p0.x + .5f) / width, (region.p0.y + .5f) / height);
    glUniform2f(program->tex_max, (region.p1.x - .5f) / width, (region.p1.y - .5f) / height);
    glUniform2f(program->uv_offset, 0.f, 0.f);
    glUniform2f(program->uv_scale, 1.f, 1.f);
    sample(temp);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, gl.targets[source_destination].framebuffer);
    glUniform2f(program->texel_offset, 0.f, 1.f / height);
    quad();
    sample(source_destination);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, gl.targets[temp].framebuffer);
    // A transparent border keeps linear upscaling from pulling in texels outside the region.
    scissor_flipped(region.Extend(1));
    glClear(GL_COLOR_BUFFER_BIT);
    scissor_flipped(region);
    glUniform2f(program->texel_offset, 1.f / width, 0.f);
    quad();
    // Upscale into the window region, then again by an exact power of two where that differs, which
    // keeps the result from jittering at high pass levels.
    scissor_flipped(window);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, gl.targets[temp].framebuffer);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, gl.targets[source_destination].framebuffer);
    glBlitFramebuffer(region.p0.x, region.p0.y, region.p1.x, region.p1.y, window.p0.x, window.p0.y, window.p1.x,
                      window.p1.y, GL_COLOR_BUFFER_BIT, GL_LINEAR);
    const Rml::Vector2i target_min = region.p0 * (1 << params.levels), target_max = region.p1 * (1 << params.levels);
    if (target_min != window.p0 || target_max != window.p1) {
      glBlitFramebuffer(region.p0.x, region.p0.y, region.p1.x, region.p1.y, target_min.x, target_min.y, target_max.x,
                        target_max.y, GL_COLOR_BUFFER_BIT, GL_LINEAR);
    }
    bound = source_destination;
  }

  void filter(const std::vector<Filter>& filters, Rml::Rectanglei window) {
    glDisable(GL_STENCIL_TEST);
    for (const auto& f : filters) {
      scissor_flipped(window);
      switch (f.kind) {
      case FilterKind::Opacity:
      case FilterKind::ColorMatrix:
      case FilterKind::Mask: {
        if (f.kind == FilterKind::Mask && (!f.mask || f.mask->target < 0)) break;
        const Program& p = f.kind == FilterKind::Opacity ? gl.passthrough
                           : f.kind == FilterKind::Mask  ? gl.blend_mask
                                                         : gl.color_matrix;
        use(p);
        if (f.kind == FilterKind::Opacity) {
          glUniform4f(p.tint, f.value, f.value, f.value, f.value);
        } else if (f.kind == FilterKind::ColorMatrix) {
          constexpr bool transpose = std::is_same_v<Rml::Matrix4f, Rml::RowMajorMatrix4f>;
          glUniformMatrix4fv(p.color_matrix, 1, transpose, f.matrix.data());
        } else {
          glActiveTexture(GL_TEXTURE1);
          sample(f.mask->target);
          glActiveTexture(GL_TEXTURE0);
        }
        glDisable(GL_BLEND);
        sample(primary);
        bind(ensure(secondary));
        quad();
        glEnable(GL_BLEND);
        std::swap(primary, secondary);
        break;
      }
      case FilterKind::Blur:
        glDisable(GL_BLEND);
        blur(f.value, primary, ensure(secondary), window);
        glEnable(GL_BLEND);
        break;
      case FilterKind::DropShadow: {
        use(gl.drop_shadow);
        glDisable(GL_BLEND);
        glUniform4fv(program->color, 1, f.color.data());
        glUniform2f(program->tex_min, (window.p0.x + .5f) / width, (window.p0.y + .5f) / height);
        glUniform2f(program->tex_max, (window.p1.x - .5f) / width, (window.p1.y - .5f) / height);
        sample(primary);
        bind(ensure(secondary));
        quad(f.offset / Rml::Vector2f(-static_cast<float>(width), static_cast<float>(height)));
        if (f.value >= .5f) {
          blur(f.value, secondary, ensure(tertiary), window);
        }
        use(gl.passthrough);
        glUniform4f(program->tint, 1.f, 1.f, 1.f, 1.f);
        bound = -2;
        bind(secondary);
        scissor_flipped(window);
        sample(primary);
        glEnable(GL_BLEND);
        quad();
        std::swap(primary, secondary);
        break;
      }
      }
    }
  }

  void blit_in(int input, int destination, const Command& c) {
    bind(destination);
    clip(destination, c.clip);
    use(gl.passthrough);
    glUniform4f(program->tint, 1.f, 1.f, 1.f, 1.f);
    scissor(destination, c.scissored, c.scissor);
    sample(input);
    if (c.blend == Rml::BlendMode::Replace) glDisable(GL_BLEND);
    quad();
    if (c.blend == Rml::BlendMode::Replace) glEnable(GL_BLEND);
  }

  int filtered(const Command& c) {
    const int source = target_of(c.source);
    if (!c.filters && source >= 0) {
      return source;
    }
    copy(source, ensure(primary), &c);
    if (c.filters) filter(*c.filters, flipped(c));
    return primary;
  }

  void composite(Command& c, Phase phase) {
    if (phase != Phase::Window && c.destination == 0) {
      if (phase == Phase::Prelude) return;
      const int result = filtered(c);
      hold_target(result);
      if (result == primary) primary = -1;
      c.held = result;
      return;
    }
    const int result = filtered(c);
    blit_in(result, target_of(c.destination), c);
  }

  void save_texture(const Command& c) {
    Texture& texture = *c.texture;
    if (texture.name != 0) return;
    glGenTextures(1, &texture.name);
    glBindTexture(GL_TEXTURE_2D, texture.name);
    glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, texture.width, texture.height);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, gl.framebuffer);
    glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, texture.name, 0);
    bound = -2;
    const int source = target_of(c.layer);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, source < 0 ? 0 : gl.targets[source].framebuffer);
    glDisable(GL_SCISSOR_TEST);
    const int sx = source < 0 ? x : 0, sy = source < 0 ? y : 0;
    const Rml::Rectanglei r = c.scissor;
    // Texture row 0 is the region's top.
    glBlitFramebuffer(sx + r.Left(), sy + height - r.Bottom(), sx + r.Right(), sy + height - r.Top(), 0, texture.height,
                      texture.width, 0, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, 0, 0);
  }

  void save_mask(const Command& c) {
    const int target = acquire();
    hold_target(target);
    copy(target_of(c.layer), target, nullptr);
    c.mask->target = target;
  }

  void run(std::vector<Command>& commands, Phase phase) {
    for (auto& c : commands) {
      if (phase == Phase::Window && c.hoisted) {
        if (c.op == Op::Composite && c.destination == 0 && c.held >= 0) blit_in(c.held, -1, c);
        continue;
      }
      if (phase == Phase::Prepare && !c.hoisted) continue;
      switch (c.op) {
      case Op::Draw: draw(c); break;
      case Op::Push: push(c); break;
      case Op::Pop: pop(c); break;
      case Op::Composite: composite(c, phase); break;
      case Op::SaveTexture: save_texture(c); break;
      case Op::SaveMask: save_mask(c); break;
      }
    }
  }

  void release_temporaries() {
    for (int* slot : {&primary, &secondary, &tertiary}) {
      release_target(*slot);
      *slot = -1;
    }
  }
};

void fit_targets(int width, int height) {
  if (gl.width == width && gl.height == height) return;
  destroy_targets();
  gl.width = width;
  gl.height = height;
}

void release(Frame& frame) {
  for (auto& geometry : frame.dead_geometry) {
    if (geometry->buffers[0] != 0) glDeleteBuffers(2, geometry->buffers);
    geometry->buffers[0] = geometry->buffers[1] = 0;
  }
  for (auto& texture : frame.dead_textures) {
    if (texture->name != 0) glDeleteTextures(1, &texture->name);
    texture->name = 0;
  }
  frame.dead_geometry.clear();
  frame.dead_textures.clear();
}
} // namespace

bool effects() {
  static const bool on = [] {
    const char* value = std::getenv("AURORA_STARLET_UI_EFFECTS");
    return !(value && std::strcmp(value, "0") == 0);
  }();
  return on;
}

std::shared_ptr<Frame> take_frame() { return recorder().take(); }

bool frame_pending() { return recorder().pending_draws(); }

void prepare(Frame& frame) {
  if ((frame.prelude.empty() && !frame.hoisted) || frame.width <= 0 || frame.height <= 0 || !ready()) {
    return;
  }
  SavedState saved;
  saved.save();
  begin_state();
  fit_targets(frame.width, frame.height);
  Pass pass(frame.width, frame.height, 0, 0);
  pass.run(frame.prelude, Phase::Prelude);
  frame.prelude.clear();
  pass.run(frame.commands, Phase::Prepare);
  pass.release_temporaries();
  saved.restore();
}

void draw(Frame& frame, int surface_width, int surface_height) {
  (void)surface_width;
  if (frame.commands.empty() && frame.dead_geometry.empty() && frame.dead_textures.empty() && gl.targets.empty()) {
    return;
  }
  if (!ready()) {
    return;
  }
  SavedState saved;
  saved.save();
  begin_state();
  if (!frame.commands.empty() && frame.width > 0 && frame.height > 0) {
    fit_targets(frame.width, frame.height);
    Pass pass(frame.width, frame.height, frame.x, surface_height - frame.y - frame.height);
    gl.window_clip.reset();
    pass.run(frame.commands, Phase::Window);
  }
  // Nothing outlives the frame; targets go back to the pool, and the pool goes when the UI stops using it.
  std::fill(gl.uses.begin(), gl.uses.end(), Use::Free);
  gl.layer_clip.reset();
  gl.window_clip.reset();
  gl.idle = std::exchange(gl.used, false) ? 0 : gl.idle + 1;
  if (!gl.targets.empty() && (frame.commands.empty() || gl.idle > 600)) {
    destroy_targets();
  }
  release(frame);
  saved.restore();
}

void shutdown_gl() {
  destroy_targets();
  for (Program* p : {&gl.textured, &gl.gradient, &gl.passthrough, &gl.color_matrix, &gl.blend_mask, &gl.drop_shadow,
                     &gl.blur}) {
    if (p->name != 0) glDeleteProgram(p->name);
  }
  if (gl.quad.buffers[0] != 0) glDeleteBuffers(2, gl.quad.buffers);
  if (gl.vertex_array != 0) glDeleteVertexArrays(1, &gl.vertex_array);
  if (gl.framebuffer != 0) glDeleteFramebuffers(1, &gl.framebuffer);
  if (gl.white != 0) glDeleteTextures(1, &gl.white);
  gl = {};
}

Rml::RenderInterface* rmlui_interface() { return enabled() ? &recorder() : nullptr; }

void rmlui_record(Rml::Context& context, int x, int y, int width, int height) {
  Recorder& r = recorder();
  bool visible = false;
  for (int i = 0; i < context.GetNumDocuments() && !visible; ++i) {
    visible = context.GetDocument(i)->IsVisible();
  }
  visible = visible && width > 0 && height > 0;
  // One empty frame after the UI hides lets the GL thread free its offscreen targets.
  if (!visible && r.idle() && !r.shown) {
    return;
  }
  r.shown = visible;
  r.begin(x, y, width, height);
  if (visible) {
    context.Render();
  }
  r.publish();
}

} // namespace aurora::starlet_backend::rmlui

namespace aurora::starlet_backend {
Rml::RenderInterface* rmlui_interface() { return rmlui::rmlui_interface(); }
void rmlui_record(Rml::Context& context, int x, int y, int width, int height) {
  rmlui::rmlui_record(context, x, y, width, height);
}
} // namespace aurora::starlet_backend
#endif
