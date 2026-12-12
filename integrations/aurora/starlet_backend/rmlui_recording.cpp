#include "rmlui_recording.hpp"

#include <algorithm>
#include <iterator>

namespace aurora::starlet_backend::rmlui {
namespace {
constexpr std::array<float, 4> kNoTint{1.f, 1.f, 1.f, 1.f};

std::array<float, 4> tint_of(const std::vector<Filter>& filters) {
  std::array<float, 4> tint = kNoTint;
  for (const auto& filter : filters) {
    if (filter.kind == FilterKind::Opacity) {
      for (auto& c : tint) c *= filter.value;
    } else if (filter.brightness) {
      for (int c = 0; c < 3; ++c) tint[c] *= filter.value;
    }
  }
  return tint;
}

void scale(Draw& draw, const std::array<float, 4>& tint) {
  for (int c = 0; c < 4; ++c) draw.tint[c] *= tint[c];
}

// Hoisted layers that save a texture, without their composites into the window.
void keep_saved_layers(const std::vector<Command>& commands, std::vector<Command>& out) {
  for (std::size_t i = 0; i < commands.size(); ++i) {
    if (!commands[i].hoisted || !std::holds_alternative<Push>(commands[i].op)) continue;
    const int layer = commands[i].layer;
    std::size_t end = i;
    bool saves = false;
    while (end < commands.size() && !(std::holds_alternative<Pop>(commands[end].op) && commands[end].layer == layer)) {
      saves |= std::holds_alternative<SaveTexture>(commands[end].op);
      ++end;
    }
    if (saves && end < commands.size()) {
      out.insert(out.end(), commands.begin() + static_cast<std::ptrdiff_t>(i),
                 commands.begin() + static_cast<std::ptrdiff_t>(end) + 1);
    }
    i = end;
  }
}
} // namespace

int clip_depth(const ClipMask& mask) {
  int depth = 1;
  for (const auto& step : mask) depth = step.operation == ClipOperation::Intersect ? depth + 1 : 1;
  return depth;
}

void Recording::begin(int x, int y, int width, int height) {
  frame_ = std::make_shared<Frame>();
  frame_->commands.reserve(last_commands_);
  frame_->x = x;
  frame_->y = y;
  frame_->width = width;
  frame_->height = height;
  depth_ = 0;
  held_ = 0;
  starts_.assign(1, 0);
  folded_.assign(1, true);
  scissored_ = false;
  transform_.reset();
  clip_enabled_ = false;
  clip_.reset();
}

void Recording::publish() {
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
    frame.saved_layers.insert(frame.saved_layers.begin(), std::make_move_iterator(pending_->saved_layers.begin()),
                              std::make_move_iterator(pending_->saved_layers.end()));
    frame.dead_geometry.insert(frame.dead_geometry.end(), pending_->dead_geometry.begin(), pending_->dead_geometry.end());
    frame.dead_textures.insert(frame.dead_textures.end(), pending_->dead_textures.begin(), pending_->dead_textures.end());
  }
  pending_ = std::move(frame_);
}

bool Recording::pending_draws() const {
  return pending_ && (!pending_->commands.empty() || !pending_->prelude.empty() || !pending_->saved_layers.empty());
}

void Recording::clip_mask(ClipOperation operation, std::shared_ptr<Geometry> geometry, Vec2 translation) {
  if (!effects_) {
    return;
  }
  auto mask = operation == ClipOperation::Intersect && clip_ ? std::make_shared<ClipMask>(*clip_)
                                                             : std::make_shared<ClipMask>();
  if (mask->empty() && operation == ClipOperation::Intersect) {
    operation = ClipOperation::Set;
  }
  mask->push_back({operation, std::move(geometry), translation, transform_});
  clip_ = std::move(mask);
}

void Recording::draw(std::shared_ptr<Geometry> geometry, Vec2 translation, std::shared_ptr<Texture> texture,
                     std::shared_ptr<const Gradient> gradient) {
  if (!frame_) {
    return;
  }
  Draw draw{std::move(geometry), std::move(texture), std::move(gradient), transform_, clip(), translation, scissor()};
  frame_->commands.push_back({effects_ ? depth_ : 0, false, std::move(draw)});
}

int Recording::push_layer() {
  if (!frame_) {
    return 0;
  }
  ++depth_;
  starts_.resize(depth_ + 1);
  folded_.resize(depth_ + 1);
  starts_[depth_] = frame_->commands.size();
  folded_[depth_] = !effects_;
  if (effects_) {
    frame_->commands.push_back({depth_, false, Push{}});
  }
  return depth_;
}

void Recording::composite(int source, int destination, bool replace, std::vector<Filter> filters) {
  if (!frame_) {
    return;
  }
  auto& commands = frame_->commands;
  if (!effects_) {
    // Scales every draw since the source layer started; the base layer's start is the frame's.
    const auto tint = tint_of(filters);
    if (tint == kNoTint) return;
    const std::size_t start = source > 0 && source <= depth_ ? starts_[source] : 0;
    for (std::size_t i = start; i < commands.size(); ++i) {
      if (auto* draw = std::get_if<Draw>(&commands[i].op)) scale(*draw, tint);
    }
    return;
  }
  if (source > 0 && source == depth_ && destination == source - 1 && !replace && foldable(source, filters)) {
    fold(source, tint_of(filters));
    return;
  }
  Composite composite{source, destination, replace, nullptr, scissor(), clip()};
  if (!filters.empty()) composite.filters = std::make_shared<const std::vector<Filter>>(std::move(filters));
  commands.push_back({depth_, false, std::move(composite)});
}

void Recording::pop_layer() {
  if (!frame_ || depth_ == 0) {
    return;
  }
  if (!folded_[depth_]) {
    frame_->commands.push_back({depth_, false, Pop{}});
    hoist(depth_);
  }
  --depth_;
}

std::optional<Rect> Recording::saveable_region() const {
  if (!frame_ || depth_ == 0 || !scissored_ || scissor_.width() <= 0 || scissor_.height() <= 0) {
    return std::nullopt;
  }
  return scissor_;
}

void Recording::save_texture(std::shared_ptr<Texture> texture) {
  auto& commands = frame_->commands;
  if (!effects_) {
    SavedLayer layer{std::move(texture), scissor_, {}};
    const auto start = commands.begin() + static_cast<std::ptrdiff_t>(starts_[depth_]);
    for (auto it = start; it != commands.end(); ++it) {
      if (auto* draw = std::get_if<Draw>(&it->op)) layer.draws.push_back(std::move(*draw));
    }
    commands.erase(start, commands.end());
    frame_->saved_layers.push_back(std::move(layer));
    return;
  }
  commands.push_back({depth_, false, SaveTexture{std::move(texture), scissor_}});
}

std::shared_ptr<MaskImage> Recording::save_mask() {
  if (!effects_ || !frame_ || depth_ == 0) {
    return nullptr;
  }
  auto mask = std::make_shared<MaskImage>();
  frame_->commands.push_back({depth_, false, SaveMask{mask}});
  return mask;
}

// Scaling the draws' colours gives the composited result exactly for brightness, and for opacity
// when one draw is all the layer holds.
bool Recording::foldable(int layer, const std::vector<Filter>& filters) const {
  const auto& commands = frame_->commands;
  std::size_t draws = 0;
  for (std::size_t i = content_start(layer); i < commands.size(); ++i) {
    if (!std::holds_alternative<Draw>(commands[i].op)) return false;
    ++draws;
  }
  for (const auto& filter : filters) {
    const bool exact = filter.brightness || (filter.kind == FilterKind::Opacity && draws <= 1);
    if (!exact) return false;
  }
  return true;
}

void Recording::fold(int layer, const std::array<float, 4>& tint) {
  auto& commands = frame_->commands;
  for (std::size_t i = content_start(layer); i < commands.size(); ++i) {
    auto& command = commands[i];
    if (command.layer != layer) continue;
    command.layer = layer - 1;
    if (auto* draw = std::get_if<Draw>(&command.op)) scale(*draw, tint);
  }
  if (!folded_[layer]) {
    commands.erase(commands.begin() + static_cast<std::ptrdiff_t>(starts_[layer]));
    folded_[layer] = true;
  }
}

// A layer that reads nothing from the window, and whose result goes only into the window or a
// saved texture or mask, renders before the window's pass.
void Recording::hoist(int layer) {
  auto& commands = frame_->commands;
  const std::size_t start = starts_[layer];
  std::vector<const MaskImage*> masks;
  int held = 0;
  for (std::size_t i = start; i < commands.size(); ++i) {
    if (const auto* save = std::get_if<SaveMask>(&commands[i].op)) masks.push_back(save->mask.get());
    const auto* composite = std::get_if<Composite>(&commands[i].op);
    if (composite == nullptr) continue;
    if (composite->source == 0 || (layer > 1 && composite->destination < layer)) return;
    held += composite->destination == 0 ? 1 : 0;
    if (!composite->filters) continue;
    for (const auto& filter : *composite->filters) {
      if (filter.kind == FilterKind::Mask && std::find(masks.begin(), masks.end(), filter.mask.get()) == masks.end()) {
        return;
      }
    }
  }
  if (held_ + held > kMaxHeldTargets) return;
  held_ += held;
  for (std::size_t i = start; i < commands.size(); ++i) commands[i].hoisted = true;
  frame_->hoisted = true;
}

} // namespace aurora::starlet_backend::rmlui
