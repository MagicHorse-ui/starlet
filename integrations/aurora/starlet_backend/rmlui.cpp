#include "rmlui.hpp"
#include "backend.hpp"

#include <cstdlib>
#include <cstring>

#if STARLET_AURORA_UPSTREAM && defined(AURORA_ENABLE_RMLUI)
#include "aurora_host.hpp"
#include "rmlui/RuntimeTextureProvider.hpp"
#include "rmlui_resources.hpp"

#include <RmlUi/Core/Context.h>
#include <RmlUi/Core/DecorationTypes.h>
#include <RmlUi/Core/ElementDocument.h>
#include <RmlUi/Core/FileInterface.h>
#include <RmlUi/Core/Core.h>
#include <RmlUi/Core/RenderInterface.h>
#include <SDL3/SDL_iostream.h>
#include <SDL3/SDL_surface.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <utility>
#include <vector>

namespace aurora::starlet_backend::rmlui {
namespace {
Module Log("aurora::starlet::rmlui");

static_assert(static_cast<int>(ClipOperation::Set) == static_cast<int>(Rml::ClipMaskOperation::Set) &&
              static_cast<int>(ClipOperation::SetInverse) == static_cast<int>(Rml::ClipMaskOperation::SetInverse) &&
              static_cast<int>(ClipOperation::Intersect) == static_cast<int>(Rml::ClipMaskOperation::Intersect));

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

Matrix column_major(const Rml::Matrix4f& matrix) {
  const Rml::ColumnMajorMatrix4f columns(matrix);
  Matrix out;
  std::copy_n(columns.data(), out.size(), out.begin());
  return out;
}

Rect rect(Rml::Rectanglei r) { return {r.Left(), r.Top(), r.Right(), r.Bottom()}; }

Filter compile_filter(const Rml::String& name, const Rml::Dictionary& parameters, bool& valid) {
  Filter filter;
  valid = true;
  const auto rows = [](std::array<float, 3> r, std::array<float, 3> g, std::array<float, 3> b) {
    return Rml::Matrix4f::FromRows({r[0], r[1], r[2], 0.f}, {g[0], g[1], g[2], 0.f}, {b[0], b[1], b[2], 0.f},
                                   {0.f, 0.f, 0.f, 1.f});
  };
  Rml::Matrix4f matrix = Rml::Matrix4f::Identity();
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
    const auto offset = Rml::Get(parameters, "offset", Rml::Vector2f(0.f));
    filter.offset = {offset.x, offset.y};
  } else if (name == "brightness") {
    filter.brightness = true;
    filter.value = value;
    matrix = Rml::Matrix4f::Diag(value, value, value, 1.f);
  } else if (name == "contrast") {
    const float grey = .5f - .5f * value;
    matrix = Rml::Matrix4f::Diag(value, value, value, 1.f);
    matrix.SetColumn(3, Rml::Vector4f(grey, grey, grey, 1.f));
  } else if (name == "invert") {
    const float v = Rml::Math::Clamp(value, 0.f, 1.f);
    const float inverted = 1.f - 2.f * v;
    matrix = Rml::Matrix4f::Diag(inverted, inverted, inverted, 1.f);
    matrix.SetColumn(3, Rml::Vector4f(v, v, v, 1.f));
  } else if (name == "grayscale") {
    const float r = 1.f - value, x = .2126f * value, y = .7152f * value, z = .0722f * value;
    matrix = rows({x + r, y, z}, {x, y + r, z}, {x, y, z + r});
  } else if (name == "sepia") {
    const float r = 1.f - value;
    matrix = rows({.393f * value + r, .769f * value, .189f * value}, {.349f * value, .686f * value + r, .168f * value},
                  {.272f * value, .534f * value, .131f * value + r});
  } else if (name == "hue-rotate") {
    const float s = Rml::Math::Sin(value), c = Rml::Math::Cos(value);
    matrix = rows({.213f + .787f * c - .213f * s, .715f - .715f * c - .715f * s, .072f - .072f * c + .928f * s},
                  {.213f - .213f * c + .143f * s, .715f + .285f * c + .140f * s, .072f - .072f * c - .283f * s},
                  {.213f - .213f * c - .787f * s, .715f - .715f * c + .715f * s, .072f + .928f * c + .072f * s});
  } else if (name == "saturate") {
    matrix = rows({.213f + .787f * value, .715f - .715f * value, .072f - .072f * value},
                  {.213f - .213f * value, .715f + .285f * value, .072f - .072f * value},
                  {.213f - .213f * value, .715f - .715f * value, .072f + .928f * value});
  } else {
    valid = false;
  }
  filter.matrix = column_major(matrix);
  return filter;
}

std::shared_ptr<Texture> load_png(const Rml::String& source) {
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

// Main thread. RmlUi renders through this into a Recording the GL thread replays.
class Recorder final : public Rml::RenderInterface {
public:
  explicit Recorder(bool effects) : recording_(effects), effects_(effects) {}

  void record(Rml::Context& context, int x, int y, int width, int height) {
    bool visible = false;
    for (int i = 0; i < context.GetNumDocuments() && !visible; ++i) {
      visible = context.GetDocument(i)->IsVisible();
    }
    visible = visible && width > 0 && height > 0;
    // With effects on, one empty frame after the UI hides lets the GL thread free its offscreen targets.
    if (!visible && recording_.idle() && (!effects_ || !shown_)) {
      return;
    }
    shown_ = visible;
    recording_.begin(x, y, width, height);
    if (visible) {
      context.Render();
    }
    recording_.publish();
  }

  std::shared_ptr<Frame> take() { return recording_.take(); }
  bool pending_draws() const { return recording_.pending_draws(); }

  Rml::CompiledGeometryHandle CompileGeometry(Rml::Span<const Rml::Vertex> vertices, Rml::Span<const int> indices) override {
    auto geometry = std::make_shared<Geometry>();
    geometry->vertices.assign(vertices.begin(), vertices.end());
    geometry->indices.assign(indices.begin(), indices.end());
    geometry->index_count = static_cast<GLsizei>(indices.size());
    return hold(std::move(geometry));
  }

  void RenderGeometry(Rml::CompiledGeometryHandle geometry, Rml::Vector2f translation, Rml::TextureHandle texture) override {
    draw(geometry, translation, texture, nullptr);
  }

  void ReleaseGeometry(Rml::CompiledGeometryHandle geometry) override {
    auto* holder = &held<Geometry>(geometry);
    recording_.release(std::move(*holder));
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
    recording_.release(std::move(*holder));
    delete holder;
  }

  void EnableScissorRegion(bool enable) override { recording_.enable_scissor(enable); }
  void SetScissorRegion(Rml::Rectanglei region) override { recording_.set_scissor(rect(region)); }

  void EnableClipMask(bool enable) override { recording_.enable_clip_mask(enable); }

  void RenderToClipMask(Rml::ClipMaskOperation operation, Rml::CompiledGeometryHandle geometry,
                        Rml::Vector2f translation) override {
    if (geometry == 0) {
      return;
    }
    recording_.clip_mask(static_cast<ClipOperation>(operation), held<Geometry>(geometry), {translation.x, translation.y});
  }

  void SetTransform(const Rml::Matrix4f* transform) override {
    recording_.set_transform(transform != nullptr ? std::make_shared<const Matrix>(column_major(*transform)) : nullptr);
  }

  Rml::LayerHandle PushLayer() override { return static_cast<Rml::LayerHandle>(recording_.push_layer()); }

  void CompositeLayers(Rml::LayerHandle source, Rml::LayerHandle destination, Rml::BlendMode blend,
                       Rml::Span<const Rml::CompiledFilterHandle> handles) override {
    std::vector<Filter> filters;
    for (const auto handle : handles) {
      if (handle != 0) filters.push_back(*reinterpret_cast<const Filter*>(handle));
    }
    recording_.composite(static_cast<int>(source), static_cast<int>(destination), blend == Rml::BlendMode::Replace,
                         std::move(filters));
  }

  void PopLayer() override { recording_.pop_layer(); }

  Rml::TextureHandle SaveLayerAsTexture() override {
    const auto region = recording_.saveable_region();
    if (!region) {
      return {};
    }
    auto texture = std::make_shared<Texture>();
    texture->width = region->width();
    texture->height = region->height();
    recording_.save_texture(texture);
    return hold(std::move(texture));
  }

  Rml::CompiledFilterHandle SaveLayerAsMaskImage() override {
    auto mask = recording_.save_mask();
    if (!mask) {
      return {};
    }
    auto* filter = new Filter();
    filter->kind = FilterKind::Mask;
    filter->mask = std::move(mask);
    return reinterpret_cast<Rml::CompiledFilterHandle>(filter);
  }

  Rml::CompiledFilterHandle CompileFilter(const Rml::String& name, const Rml::Dictionary& parameters) override {
    bool valid = false;
    Filter filter = compile_filter(name, parameters, valid);
    if (!valid) {
      if (std::find(unsupported_.begin(), unsupported_.end(), name) == unsupported_.end()) {
        unsupported_.push_back(name);
        Log.warn("RmlUi filter {} is not supported", name);
      }
      return {};
    }
    return reinterpret_cast<Rml::CompiledFilterHandle>(new Filter(std::move(filter)));
  }

  void ReleaseFilter(Rml::CompiledFilterHandle filter) override { delete reinterpret_cast<Filter*>(filter); }

  Rml::CompiledShaderHandle CompileShader(const Rml::String& name, const Rml::Dictionary& parameters) override {
    auto gradient = std::make_shared<Gradient>();
    const bool repeating = Rml::Get(parameters, "repeating", false);
    Rml::Vector2f p, v;
    if (name == "linear-gradient") {
      gradient->function = 0;
      p = Rml::Get(parameters, "p0", Rml::Vector2f(0.f));
      v = Rml::Get(parameters, "p1", Rml::Vector2f(0.f)) - p;
    } else if (name == "radial-gradient") {
      gradient->function = 1;
      p = Rml::Get(parameters, "center", Rml::Vector2f(0.f));
      v = Rml::Vector2f(1.f) / Rml::Get(parameters, "radius", Rml::Vector2f(1.f));
    } else if (name == "conic-gradient") {
      gradient->function = 2;
      p = Rml::Get(parameters, "center", Rml::Vector2f(0.f));
      const float angle = Rml::Get(parameters, "angle", 0.f);
      v = {Rml::Math::Cos(angle), Rml::Math::Sin(angle)};
    } else {
      Log.warn("RmlUi shader {} is not supported", name);
      return {};
    }
    gradient->p = {p.x, p.y};
    gradient->v = {v.x, v.y};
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
    draw(geometry, translation, texture, held<const Gradient>(shader));
  }

  void ReleaseShader(Rml::CompiledShaderHandle shader) override { delete &held<const Gradient>(shader); }

private:
  void draw(Rml::CompiledGeometryHandle geometry, Rml::Vector2f translation, Rml::TextureHandle texture,
            std::shared_ptr<const Gradient> gradient) {
    if (geometry == 0) {
      return;
    }
    recording_.draw(held<Geometry>(geometry), {translation.x, translation.y},
                    texture != 0 ? held<Texture>(texture) : nullptr, std::move(gradient));
  }

  Recording recording_;
  const bool effects_;
  bool shown_ = false;
  std::vector<Rml::String> unsupported_;
};

Recorder& recorder() {
  // RmlUi releases its resources during Rml::Shutdown, which may run after static destruction starts.
  static auto* instance = new Recorder(effects());
  return *instance;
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

Rml::RenderInterface* rmlui_interface() { return enabled() ? &recorder() : nullptr; }

void rmlui_record(Rml::Context& context, int x, int y, int width, int height) {
  recorder().record(context, x, y, width, height);
}

} // namespace aurora::starlet_backend::rmlui

namespace aurora::starlet_backend {
Rml::RenderInterface* rmlui_interface() { return rmlui::rmlui_interface(); }
void rmlui_record(Rml::Context& context, int x, int y, int width, int height) {
  rmlui::rmlui_record(context, x, y, width, height);
}
} // namespace aurora::starlet_backend
#endif
