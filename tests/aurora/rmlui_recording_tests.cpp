#include "rmlui_recording.hpp"

#include <iostream>
#include <stdexcept>

namespace aurora::starlet_backend::rmlui {
struct Geometry {};
struct Texture {};
} // namespace aurora::starlet_backend::rmlui

using namespace aurora::starlet_backend::rmlui;
namespace {
void check(bool value, const char* message) { if (!value) throw std::runtime_error(message); }

Filter opacity(float value) {
    Filter filter;
    filter.kind = FilterKind::Opacity;
    filter.value = value;
    return filter;
}

Filter brightness(float value) {
    Filter filter;
    filter.kind = FilterKind::ColorMatrix;
    filter.brightness = true;
    filter.value = value;
    return filter;
}

Filter blur() {
    Filter filter;
    filter.kind = FilterKind::Blur;
    filter.value = 4.f;
    return filter;
}

void draw(Recording& recording) { recording.draw(std::make_shared<Geometry>(), {}, nullptr, nullptr); }

std::shared_ptr<Frame> record(Recording& recording, void (*body)(Recording&)) {
    recording.begin(0, 0, 640, 480);
    body(recording);
    recording.publish();
    return recording.take();
}

const Draw& draw_at(const Frame& frame, std::size_t i) { return std::get<Draw>(frame.commands.at(i).op); }

template <typename Op> bool is(const Frame& frame, std::size_t i) {
    return std::holds_alternative<Op>(frame.commands.at(i).op);
}

// RmlUi's box-shadow: a layer with the element's background and a blurred inner layer under a
// clip mask, saved as a texture.
void box_shadow(Recording& r) {
    r.enable_scissor(true);
    r.set_scissor({10, 10, 110, 60});
    const int layer = r.push_layer();
    draw(r);
    const int blurred = r.push_layer();
    r.enable_clip_mask(true);
    r.clip_mask(ClipOperation::SetInverse, std::make_shared<Geometry>(), {});
    draw(r);
    r.enable_clip_mask(false);
    r.composite(blurred, layer, false, {blur()});
    r.pop_layer();
    check(r.saveable_region().has_value(), "the box-shadow layer can be saved");
    r.save_texture(std::make_shared<Texture>());
    r.pop_layer();
}

void one_draw_with_opacity_folds() {
    Recording recording(true);
    const auto frame = record(recording, [](Recording& r) {
        const int layer = r.push_layer();
        draw(r);
        r.composite(layer, 0, false, {opacity(.5f)});
        r.pop_layer();
    });
    check(frame->commands.size() == 1 && is<Draw>(*frame, 0), "the layer folds into one draw");
    check(frame->commands[0].layer == 0, "the draw goes to the window");
    check(draw_at(*frame, 0).tint == std::array<float, 4>{.5f, .5f, .5f, .5f}, "opacity scales every channel");
    check(!frame->hoisted, "nothing renders offscreen");
}

void brightness_folds_many_draws() {
    Recording recording(true);
    const auto frame = record(recording, [](Recording& r) {
        const int layer = r.push_layer();
        draw(r);
        draw(r);
        r.composite(layer, 0, false, {brightness(.5f)});
        r.pop_layer();
    });
    check(frame->commands.size() == 2, "both draws fold into the window");
    for (std::size_t i = 0; i < 2; ++i) {
        check(draw_at(*frame, i).tint == std::array<float, 4>{.5f, .5f, .5f, 1.f}, "brightness keeps alpha");
    }
}

void opacity_over_two_draws_stays_a_layer() {
    Recording recording(true);
    const auto frame = record(recording, [](Recording& r) {
        const int layer = r.push_layer();
        draw(r);
        draw(r);
        r.composite(layer, 0, false, {opacity(.5f)});
        r.pop_layer();
    });
    check(frame->commands.size() == 5, "push, two draws, composite and pop");
    check(is<Push>(*frame, 0) && is<Composite>(*frame, 3) && is<Pop>(*frame, 4), "the layer is kept");
    check(draw_at(*frame, 1).tint == std::array<float, 4>{1.f, 1.f, 1.f, 1.f}, "overlapping draws are not scaled");
    check(frame->hoisted && frame->commands[0].hoisted, "a layer that reads nothing from the window is hoisted");
}

void box_shadow_is_hoisted() {
    Recording recording(true);
    const auto frame = record(recording, box_shadow);
    check(frame->hoisted, "the frame has hoisted layers");
    for (const auto& command : frame->commands) check(command.hoisted, "every box-shadow command is hoisted");
    const auto& composite = std::get<Composite>(frame->commands.at(4).op);
    check(composite.source == 2 && composite.destination == 1 && composite.filters, "the blur composite is kept");
    check(draw_at(*frame, 3).clip && clip_depth(*draw_at(*frame, 3).clip) == 1, "the inner draw is clipped");
}

void backdrop_is_not_hoisted() {
    Recording recording(true);
    const auto frame = record(recording, [](Recording& r) {
        const int layer = r.push_layer();
        r.composite(0, layer, true, {blur()});
        draw(r);
        r.composite(layer, 0, false, {});
        r.pop_layer();
    });
    check(!frame->hoisted, "a layer that reads the window renders in the window's pass");
    for (const auto& command : frame->commands) check(!command.hoisted, "no command is hoisted");
}

void layer_inside_a_backdrop_is_not_hoisted() {
    Recording recording(true);
    const auto frame = record(recording, [](Recording& r) {
        const int outer = r.push_layer();
        r.composite(0, outer, true, {});
        const int inner = r.push_layer();
        draw(r);
        draw(r);
        r.composite(inner, outer, false, {blur()});
        r.pop_layer();
        r.composite(outer, 0, false, {});
        r.pop_layer();
    });
    check(!frame->hoisted, "a nested layer composites into a layer that reads the window");
}

void mask_saved_inside_the_layer_hoists() {
    Recording recording(true);
    const auto frame = record(recording, [](Recording& r) {
        const int layer = r.push_layer();
        r.push_layer();
        draw(r);
        Filter mask;
        mask.kind = FilterKind::Mask;
        mask.mask = r.save_mask();
        check(mask.mask != nullptr, "the mask is saved");
        r.pop_layer();
        draw(r);
        draw(r);
        r.composite(layer, 0, false, {mask});
        r.pop_layer();
    });
    check(frame->commands[0].hoisted, "a mask image from inside the layer is ready before the window's pass");
}

void mask_saved_outside_the_layer_does_not_hoist() {
    Recording recording(true);
    const auto frame = record(recording, [](Recording& r) {
        r.push_layer();
        r.composite(0, 1, true, {});
        draw(r);
        Filter mask;
        mask.kind = FilterKind::Mask;
        mask.mask = r.save_mask();
        r.pop_layer();
        const int layer = r.push_layer();
        draw(r);
        draw(r);
        r.composite(layer, 0, false, {mask});
        r.pop_layer();
    });
    check(!frame->hoisted, "the mask is saved in the window's pass");
}

void held_targets_are_capped() {
    Recording recording(true);
    const auto frame = record(recording, [](Recording& r) {
        for (int i = 0; i < Recording::kMaxHeldTargets + 1; ++i) {
            const int layer = r.push_layer();
            draw(r);
            draw(r);
            r.composite(layer, 0, false, {blur()});
            r.pop_layer();
        }
    });
    int hoisted = 0;
    for (const auto& command : frame->commands) {
        hoisted += std::holds_alternative<Push>(command.op) && command.hoisted;
    }
    check(hoisted == Recording::kMaxHeldTargets, "layers past the cap render in the window's pass");
    check(!frame->commands.back().hoisted, "the last layer is not hoisted");
}

void unpresented_frames_keep_saved_layers() {
    Recording recording(true);
    recording.begin(0, 0, 640, 480);
    box_shadow(recording);
    const int layer = recording.push_layer();
    draw(recording);
    draw(recording);
    recording.composite(layer, 0, false, {blur()});
    recording.pop_layer();
    recording.publish();
    recording.begin(0, 0, 640, 480);
    recording.publish();
    const auto frame = recording.take();
    check(frame->commands.empty(), "the new frame draws nothing");
    check(frame->prelude.size() == 1, "one unpresented frame");
    const auto& prelude = frame->prelude[0];
    check(prelude.width == 640 && prelude.height == 480, "with its own viewport");
    check(prelude.commands.size() == 8, "the box-shadow layer is carried over");
    check(std::holds_alternative<Push>(prelude.commands.front().op) &&
              std::holds_alternative<Pop>(prelude.commands.back().op),
          "from its push to its pop");
    for (const auto& command : prelude.commands) {
        const auto* composite = std::get_if<Composite>(&command.op);
        check(composite == nullptr || composite->destination != 0, "nothing composites into the window");
    }
    check(recording.idle(), "the frame was taken");
}

// A layer saved as a texture that copies the window first, so it renders in the window's pass.
std::shared_ptr<Texture> save_backdrop(Recording& r) {
    r.enable_scissor(true);
    r.set_scissor({0, 0, 50, 50});
    const int layer = r.push_layer();
    r.composite(0, layer, true, {});
    draw(r);
    auto texture = std::make_shared<Texture>();
    r.save_texture(texture);
    r.pop_layer();
    r.enable_scissor(false);
    return texture;
}

void unpresented_frames_keep_layers_saved_in_the_window_pass() {
    Recording recording(true);
    recording.begin(0, 0, 320, 240);
    save_backdrop(recording);
    recording.publish();
    recording.begin(0, 0, 640, 480);
    recording.publish();
    const auto frame = recording.take();
    check(frame->prelude.size() == 1 && frame->prelude[0].width == 320, "the layer keeps its frame's viewport");
    bool saved = false;
    for (const auto& command : frame->prelude[0].commands) {
        saved = saved || std::holds_alternative<SaveTexture>(command.op);
    }
    check(saved, "a layer that is not hoisted still saves its texture");
}

void layers_reading_unsaved_textures_are_not_hoisted() {
    Recording recording(true);
    const auto frame = record(recording, [](Recording& r) {
        auto texture = save_backdrop(r);
        const int layer = r.push_layer();
        r.draw(std::make_shared<Geometry>(), {}, std::move(texture), nullptr);
        draw(r);
        r.composite(layer, 0, false, {blur()});
        r.pop_layer();
    });
    check(!frame->hoisted, "the texture is saved in the window's pass, after the hoisted layers");
}

void mask_images_count_as_held_targets() {
    Recording recording(true);
    const auto frame = record(recording, [](Recording& r) {
        for (int i = 0; i < Recording::kMaxHeldTargets; ++i) {
            r.push_layer();
            draw(r);
            check(r.save_mask() != nullptr, "masks up to the cap are saved");
            r.pop_layer();
        }
        r.push_layer();
        check(r.save_mask() == nullptr, "past the cap a mask is not saved");
        r.pop_layer();
        const int layer = r.push_layer();
        draw(r);
        draw(r);
        r.composite(layer, 0, false, {blur()});
        r.pop_layer();
    });
    check(!frame->commands.back().hoisted, "nor is a layer that would hold a target");
}

// Layers flattened after recording draw as effects off records them.
void flatten_matches_effects_off() {
    const auto body = [](Recording& r) {
        draw(r);
        box_shadow(r);
        const int layer = r.push_layer();
        draw(r);
        draw(r);
        r.composite(layer, 0, false, {opacity(.5f), blur()});
        r.pop_layer();
        r.composite(0, 0, false, {brightness(.5f)});
    };
    Recording on(true);
    const auto flat = record(on, body);
    check(flat->layered, "effects on records layers");
    flatten(*flat);
    Recording off(false);
    const auto expected = record(off, body);
    check(!flat->layered && !flat->hoisted && flat->prelude.empty(), "no layers are left");
    check(flat->commands.size() == expected->commands.size(), "the same draws reach the window");
    for (std::size_t i = 0; i < flat->commands.size(); ++i) {
        check(flat->commands[i].layer == 0 && !draw_at(*flat, i).clip, "unclipped, in the window");
        check(draw_at(*flat, i).tint == draw_at(*expected, i).tint, "with the same colours");
    }
    check(flat->saved_layers.size() == 1 && flat->saved_layers[0].draws.size() == expected->saved_layers[0].draws.size(),
          "the box-shadow draws into its texture");
}

void clip_depth_counts_intersections() {
    const auto step = [](ClipOperation operation) { return ClipStep{operation, nullptr, {}, nullptr}; };
    check(clip_depth({step(ClipOperation::Set)}) == 1, "set");
    check(clip_depth({step(ClipOperation::SetInverse), step(ClipOperation::Intersect), step(ClipOperation::Intersect)}) == 3,
          "each intersection adds one");
    check(clip_depth({step(ClipOperation::Set), step(ClipOperation::Intersect), step(ClipOperation::Set)}) == 1,
          "set starts over");

    Recording recording(true);
    const auto frame = record(recording, [](Recording& r) {
        r.enable_clip_mask(true);
        r.clip_mask(ClipOperation::Intersect, std::make_shared<Geometry>(), {});
        draw(r);
        r.clip_mask(ClipOperation::Intersect, std::make_shared<Geometry>(), {});
        draw(r);
        r.enable_clip_mask(false);
        draw(r);
    });
    check(draw_at(*frame, 0).clip->front().operation == ClipOperation::Set, "the first intersection sets the mask");
    check(clip_depth(*draw_at(*frame, 1).clip) == 2, "later intersections nest");
    check(draw_at(*frame, 0).clip->size() == 1, "earlier draws keep their mask");
    check(!draw_at(*frame, 2).clip, "a disabled mask clips nothing");
}

void effects_off_tints_from_the_source_layer() {
    Recording recording(false);
    const auto frame = record(recording, [](Recording& r) {
        draw(r);
        const int layer = r.push_layer();
        check(layer == 1, "layers still get handles");
        draw(r);
        r.composite(layer, 0, false, {opacity(.5f), blur()});
        r.composite(0, layer, true, {brightness(.5f)});
        r.pop_layer();
    });
    check(frame->commands.size() == 2 && is<Draw>(*frame, 0) && is<Draw>(*frame, 1), "only draws are recorded");
    check(!frame->hoisted, "nothing renders offscreen");
    check(draw_at(*frame, 0).tint == std::array<float, 4>{.5f, .5f, .5f, 1.f}, "the base layer tints every draw");
    check(draw_at(*frame, 1).tint == std::array<float, 4>{.25f, .25f, .25f, .5f}, "a layer tints its own draws");
}

void effects_off_saves_textures_from_draws() {
    Recording recording(false);
    const auto frame = record(recording, [](Recording& r) {
        draw(r);
        box_shadow(r);
    });
    check(frame->commands.size() == 1, "the box-shadow's draws leave the window");
    check(frame->saved_layers.size() == 1 && frame->saved_layers[0].draws.size() == 2, "they render into the texture");
    const Rect region = frame->saved_layers[0].region;
    check(region.left == 10 && region.top == 10 && region.width() == 100 && region.height() == 50, "over the scissor");
    check(!frame->saved_layers[0].draws[1].clip, "clip masks are ignored");

    recording.begin(0, 0, 640, 480);
    box_shadow(recording);
    recording.publish();
    recording.begin(0, 0, 640, 480);
    recording.publish();
    check(recording.take()->saved_layers.size() == 1, "an unpresented frame's textures are still rendered");
}

void effects_off_keeps_mask_draws() {
    Recording recording(false);
    const auto frame = record(recording, [](Recording& r) {
        r.push_layer();
        draw(r);
        check(r.save_mask() == nullptr, "no mask image");
        r.pop_layer();
    });
    check(frame->commands.size() == 1 && is<Draw>(*frame, 0), "the mask's draws stay");
}

void saving_needs_a_layer() {
    Recording recording(true);
    recording.begin(0, 0, 640, 480);
    recording.enable_scissor(true);
    recording.set_scissor({0, 0, 10, 10});
    check(!recording.saveable_region(), "the window cannot be saved");
    check(recording.save_mask() == nullptr, "nor masked");
    recording.push_layer();
    recording.set_scissor({0, 0, 0, 10});
    check(!recording.saveable_region(), "an empty scissor saves nothing");
}
} // namespace

int main() {
    try {
        one_draw_with_opacity_folds();
        brightness_folds_many_draws();
        opacity_over_two_draws_stays_a_layer();
        box_shadow_is_hoisted();
        backdrop_is_not_hoisted();
        layer_inside_a_backdrop_is_not_hoisted();
        mask_saved_inside_the_layer_hoists();
        mask_saved_outside_the_layer_does_not_hoist();
        held_targets_are_capped();
        unpresented_frames_keep_saved_layers();
        unpresented_frames_keep_layers_saved_in_the_window_pass();
        layers_reading_unsaved_textures_are_not_hoisted();
        mask_images_count_as_held_targets();
        flatten_matches_effects_off();
        clip_depth_counts_intersections();
        effects_off_tints_from_the_source_layer();
        effects_off_saves_textures_from_draws();
        effects_off_keeps_mask_draws();
        saving_needs_a_layer();
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
    return 0;
}
