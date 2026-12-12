#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <variant>
#include <vector>

// What RmlUi's render interface records on the main thread for the GL thread to draw, and the
// bookkeeping of its layers. No RmlUi or GL types appear here.
namespace aurora::starlet_backend::rmlui {

// Defined by the GL side; the recording only holds them.
struct Geometry;
struct Texture;
struct Gradient;

using Matrix = std::array<float, 16>; // column-major

struct Vec2 {
  float x = 0.f, y = 0.f;
};

struct Rect {
  int left = 0, top = 0, right = 0, bottom = 0;
  int width() const { return right - left; }
  int height() const { return bottom - top; }
};

enum class ClipOperation : std::uint8_t { Set, SetInverse, Intersect };

struct ClipStep {
  ClipOperation operation = ClipOperation::Set;
  std::shared_ptr<Geometry> geometry;
  Vec2 translation;
  std::shared_ptr<const Matrix> transform;
};
using ClipMask = std::vector<ClipStep>;

// The stencil value a clip mask leaves where it passes.
int clip_depth(const ClipMask& mask);

enum class FilterKind : std::uint8_t { Opacity, Blur, DropShadow, ColorMatrix, Mask };

// A layer saved as a mask image. The GL thread fills in the offscreen target holding it.
struct MaskImage {
  int target = -1;
};

struct Filter {
  FilterKind kind = FilterKind::Opacity;
  float value = 1.f;       // opacity, blur sigma or drop-shadow sigma; brightness's factor
  bool brightness = false; // a colour matrix that scales the colours by value
  Vec2 offset;
  std::array<float, 4> color{};
  Matrix matrix{};
  std::shared_ptr<MaskImage> mask;
};

struct Draw {
  std::shared_ptr<Geometry> geometry;
  std::shared_ptr<Texture> texture;
  std::shared_ptr<const Gradient> gradient;
  std::shared_ptr<const Matrix> transform;
  std::shared_ptr<const ClipMask> clip;
  Vec2 translation;
  std::optional<Rect> scissor;
  std::array<float, 4> tint{1.f, 1.f, 1.f, 1.f};
};

struct Push {};
struct Pop {};

struct Composite {
  int source = 0, destination = 0;
  bool replace = false;
  std::shared_ptr<const std::vector<Filter>> filters;
  std::optional<Rect> scissor;
  std::shared_ptr<const ClipMask> clip;
  int held = -1; // GL thread: the target a hoisted composite into the window left for the window's pass
};

struct SaveTexture {
  std::shared_ptr<Texture> texture;
  Rect region;
};

struct SaveMask {
  std::shared_ptr<MaskImage> mask;
};

struct Command {
  int layer = 0;        // 0 is the window; Push and Pop name the layer they add or remove
  bool hoisted = false; // runs before the window's pass: part of a layer that reads nothing from the window
  std::variant<Draw, Push, Pop, Composite, SaveTexture, SaveMask> op;
};

// A layer saved as a texture with effects off: its draws render straight into the texture.
struct SavedLayer {
  std::shared_ptr<Texture> texture;
  Rect region;
  std::vector<Draw> draws;
};

struct Frame {
  int x = 0, y = 0, width = 0, height = 0;
  std::vector<Command> commands;
  // Hoisted layers saved as textures by frames that were never presented.
  std::vector<Command> prelude;
  std::vector<SavedLayer> saved_layers;
  bool hoisted = false;
  std::vector<std::shared_ptr<Geometry>> dead_geometry;
  std::vector<std::shared_ptr<Texture>> dead_textures;
};

// Main thread. With effects on, layers are recorded as in RmlUi's GL3 renderer, except that a
// layer whose composite only scales its draws' colours is folded into its parent, and layers that
// read nothing from the window are hoisted before the window's pass. With effects off, layers are
// not recorded: compositing one with opacity or brightness scales its draws' colours, a layer saved
// as a texture moves its draws into it, and clip masks and mask images are ignored.
class Recording {
public:
  // Hoisted layers that composite into the window each keep an offscreen target until the window's
  // pass; past this many, layers render in the window's pass instead.
  static constexpr int kMaxHeldTargets = 2;

  explicit Recording(bool effects) : effects_(effects) {}

  void begin(int x, int y, int width, int height);
  // Nothing drawn, nothing to free and nothing waiting: the GL thread has no work.
  bool idle() const { return !pending_ && dead_geometry_.empty() && dead_textures_.empty(); }
  void publish();
  std::shared_ptr<Frame> take() { return std::move(pending_); }
  // A frame waits that has something to draw.
  bool pending_draws() const;

  void release(std::shared_ptr<Geometry> geometry) { dead_geometry_.push_back(std::move(geometry)); }
  void release(std::shared_ptr<Texture> texture) { dead_textures_.push_back(std::move(texture)); }

  void enable_scissor(bool enable) { scissored_ = enable; }
  void set_scissor(Rect region) { scissor_ = region; }
  void enable_clip_mask(bool enable) { clip_enabled_ = enable; }
  void clip_mask(ClipOperation operation, std::shared_ptr<Geometry> geometry, Vec2 translation);
  void set_transform(std::shared_ptr<const Matrix> transform) { transform_ = std::move(transform); }

  void draw(std::shared_ptr<Geometry> geometry, Vec2 translation, std::shared_ptr<Texture> texture,
            std::shared_ptr<const Gradient> gradient);
  // The handle of the new layer, 0 outside a frame.
  int push_layer();
  void composite(int source, int destination, bool replace, std::vector<Filter> filters);
  void pop_layer();
  // The region a texture saved from the top layer now would hold: the scissor, when a layer is
  // pushed and the scissor is not empty.
  std::optional<Rect> saveable_region() const;
  // Requires saveable_region().
  void save_texture(std::shared_ptr<Texture> texture);
  // Null when the layer cannot be saved as a mask; its draws then stay in the layer.
  std::shared_ptr<MaskImage> save_mask();

private:
  std::optional<Rect> scissor() const { return scissored_ ? std::optional<Rect>(scissor_) : std::nullopt; }
  std::shared_ptr<const ClipMask> clip() const { return clip_enabled_ ? clip_ : nullptr; }
  std::size_t content_start(int layer) const { return starts_[layer] + (folded_[layer] ? 0 : 1); }
  bool foldable(int layer, const std::vector<Filter>& filters) const;
  void fold(int layer, const std::array<float, 4>& tint);
  void hoist(int layer);

  const bool effects_;
  std::shared_ptr<Frame> frame_, pending_;
  std::size_t last_commands_ = 0;
  int depth_ = 0;
  int held_ = 0;                    // window composites of hoisted layers this frame
  std::vector<std::size_t> starts_; // command index where each live layer starts: its Push, if it has one
  std::vector<bool> folded_;        // the layer has no Push and its draws go to its parent
  Rect scissor_;
  bool scissored_ = false;
  std::shared_ptr<const Matrix> transform_;
  bool clip_enabled_ = false;
  std::shared_ptr<const ClipMask> clip_;
  std::vector<std::shared_ptr<Geometry>> dead_geometry_;
  std::vector<std::shared_ptr<Texture>> dead_textures_;
};

} // namespace aurora::starlet_backend::rmlui
