#pragma once

// GLSL ES 3.00 programs for RmlUi. Gradients, filters, compositing and blur follow RmlUi's GL3
// renderer. Copyright (c) 2019-2026 The RmlUi Team, and contributors. MIT License, see rmlui_gl.cpp.

#include "ui_blur.hpp"

namespace aurora::starlet_backend::rmlui {

inline constexpr const char* kVertex = R"(#version 300 es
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

inline constexpr const char* kTextured = R"(#version 300 es
precision mediump float;
uniform sampler2D u_texture;
uniform vec4 u_tint;
in vec2 v_uv;
in vec4 v_color;
out vec4 o_color;
void main() { o_color = v_color * texture(u_texture, v_uv) * u_tint; }
)";

inline constexpr const char* kGradient = R"(#version 300 es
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
inline constexpr const char* kQuad = R"(#version 300 es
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

inline constexpr const char* kPassthrough = R"(#version 300 es
precision mediump float;
uniform sampler2D u_texture;
uniform vec4 u_tint;
in vec2 v_uv;
out vec4 o_color;
void main() { o_color = texture(u_texture, v_uv) * u_tint; }
)";

// Premultiplied colours, no alpha transform: the constant column is scaled by alpha.
inline constexpr const char* kColorMatrix = R"(#version 300 es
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

inline constexpr const char* kBlendMask = R"(#version 300 es
precision mediump float;
uniform sampler2D u_texture;
uniform sampler2D u_mask;
in vec2 v_uv;
out vec4 o_color;
void main() { o_color = texture(u_texture, v_uv) * texture(u_mask, v_uv).a; }
)";

inline constexpr const char* kDropShadow = R"(#version 300 es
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

inline constexpr const char* kBlurVertex = R"(#version 300 es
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

inline constexpr const char* kBlur = R"(#version 300 es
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

} // namespace aurora::starlet_backend::rmlui
