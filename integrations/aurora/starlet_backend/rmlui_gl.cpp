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

#if STARLET_AURORA_UPSTREAM && defined(AURORA_ENABLE_RMLUI)
#include "aurora_host.hpp"
#include "rmlui_resources.hpp"
#include "rmlui_shaders.hpp"
#include "ui_blur.hpp"

#include <RmlUi/Core/Types.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <utility>
#include <variant>
#include <vector>

namespace aurora::starlet_backend::rmlui {
namespace {
Module Log("aurora::starlet::rmlui");

enum ProgramId : std::uint8_t { kTexturedProgram, kGradientProgram, kPassthroughProgram, kColorMatrixProgram,
                                kBlendMaskProgram, kDropShadowProgram, kBlurProgram, kPrograms };

struct ProgramSource {
  const char* name;
  const char* vertex;
  const char* fragment;
};

constexpr ProgramSource kProgramSources[kPrograms] = {
    {"textured", kVertex, kTextured},          {"gradient", kVertex, kGradient},
    {"passthrough", kQuad, kPassthrough},      {"color matrix", kQuad, kColorMatrix},
    {"mask", kQuad, kBlendMask},               {"drop-shadow", kQuad, kDropShadow},
    {"blur", kBlurVertex, kBlur},
};

struct Program {
  GLuint name = 0;
  bool failed = false;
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
  bool ready = false;
  std::array<Program, kPrograms> programs;
  GLuint vertex_array = 0, white = 0, framebuffer = 0;
  Geometry quad;
  int window_stencil = -1; // stencil bits of the window's framebuffer, -1 until read
  bool reported_no_stencil = false, target_stencil_failed = false, reported_flat = false;
  int width = 0, height = 0;
  std::vector<Target> targets;
  std::vector<Use> uses;
  std::vector<std::pair<const MaskImage*, int>> masks; // target of each mask image saved this frame
  std::vector<int> held; // targets hoisted composites into the window leave for the window's pass, in order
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

bool link(Program& program, const ProgramSource& source) {
  const GLuint vertex = compile(GL_VERTEX_SHADER, source.vertex);
  const GLuint fragment = vertex != 0 ? compile(GL_FRAGMENT_SHADER, source.fragment) : 0;
  if (fragment == 0) {
    if (vertex != 0) glDeleteShader(vertex);
    return false;
  }
  const GLuint name = glCreateProgram();
  glAttachShader(name, vertex);
  glAttachShader(name, fragment);
  glLinkProgram(name);
  glDeleteShader(vertex);
  glDeleteShader(fragment);
  GLint ok = GL_FALSE;
  glGetProgramiv(name, GL_LINK_STATUS, &ok);
  if (ok != GL_TRUE) {
    char log[1024] = {};
    glGetProgramInfoLog(name, sizeof(log), nullptr, log);
    Log.error("RmlUi program failed to link: {}", log);
    glDeleteProgram(name);
    return false;
  }
  program.name = name;
  const auto at = [&](const char* uniform) { return glGetUniformLocation(name, uniform); };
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
  glProgramUniform1i(name, at("u_texture"), 0);
  glProgramUniform1i(name, at("u_mask"), 1);
  return true;
}

// Links on first use. A program that fails is not tried again, and what needs it is not drawn.
const Program* program(ProgramId id) {
  Program& p = gl.programs[id];
  if (p.name == 0 && !p.failed && !link(p, kProgramSources[id])) {
    p.failed = true;
    Log.error("RmlUi {} program is unavailable", kProgramSources[id].name);
  }
  return p.failed ? nullptr : &p;
}

void ready() {
  if (gl.ready) {
    return;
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
  gl.ready = true;
}

// The GL state the UI changes, put back for Starlet's renderer and the overlay when it goes out of
// scope. State that only offscreen layers, clip masks and mask images change is saved the first
// time extend() is called.
class SavedState {
public:
  SavedState() {
    glGetIntegerv(GL_CURRENT_PROGRAM, &program_);
    glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &vertex_array_);
    glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &array_buffer_);
    glGetIntegerv(GL_ACTIVE_TEXTURE, &active_texture_);
    glActiveTexture(GL_TEXTURE0);
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &texture_);
    glGetIntegerv(GL_SAMPLER_BINDING, &sampler_);
    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &draw_framebuffer_);
    glGetIntegerv(GL_PIXEL_UNPACK_BUFFER_BINDING, &unpack_buffer_);
    glGetIntegerv(GL_UNPACK_ROW_LENGTH, &unpack_row_length_);
    glGetIntegerv(GL_UNPACK_SKIP_ROWS, &unpack_skip_rows_);
    glGetIntegerv(GL_UNPACK_SKIP_PIXELS, &unpack_skip_pixels_);
    glGetIntegerv(GL_UNPACK_ALIGNMENT, &unpack_alignment_);
    glGetIntegerv(GL_VIEWPORT, viewport_);
    glGetIntegerv(GL_SCISSOR_BOX, scissor_box_);
    glGetIntegerv(GL_BLEND_SRC_RGB, &blend_src_rgb_);
    glGetIntegerv(GL_BLEND_DST_RGB, &blend_dst_rgb_);
    glGetIntegerv(GL_BLEND_SRC_ALPHA, &blend_src_alpha_);
    glGetIntegerv(GL_BLEND_DST_ALPHA, &blend_dst_alpha_);
    glGetIntegerv(GL_BLEND_EQUATION_RGB, &blend_eq_rgb_);
    glGetIntegerv(GL_BLEND_EQUATION_ALPHA, &blend_eq_alpha_);
    blend_ = glIsEnabled(GL_BLEND);
    scissor_ = glIsEnabled(GL_SCISSOR_TEST);
    depth_ = glIsEnabled(GL_DEPTH_TEST);
    stencil_test_ = glIsEnabled(GL_STENCIL_TEST);
    cull_ = glIsEnabled(GL_CULL_FACE);
    glGetBooleanv(GL_COLOR_WRITEMASK, color_mask_);
  }

  SavedState(const SavedState&) = delete;
  SavedState& operator=(const SavedState&) = delete;

  void extend() {
    if (std::exchange(extended_, true)) return;
    glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &read_framebuffer_);
    glGetIntegerv(GL_RENDERBUFFER_BINDING, &renderbuffer_);
    GLint active = 0;
    glGetIntegerv(GL_ACTIVE_TEXTURE, &active);
    glActiveTexture(GL_TEXTURE1);
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &texture1_);
    glGetIntegerv(GL_SAMPLER_BINDING, &sampler1_);
    glActiveTexture(static_cast<GLenum>(active));
    constexpr GLenum kStencil[2][6] = {
        {GL_STENCIL_FUNC, GL_STENCIL_REF, GL_STENCIL_VALUE_MASK, GL_STENCIL_FAIL, GL_STENCIL_PASS_DEPTH_FAIL,
         GL_STENCIL_PASS_DEPTH_PASS},
        {GL_STENCIL_BACK_FUNC, GL_STENCIL_BACK_REF, GL_STENCIL_BACK_VALUE_MASK, GL_STENCIL_BACK_FAIL,
         GL_STENCIL_BACK_PASS_DEPTH_FAIL, GL_STENCIL_BACK_PASS_DEPTH_PASS}};
    for (int face = 0; face < 2; ++face) {
      for (int i = 0; i < 6; ++i) glGetIntegerv(kStencil[face][i], &stencil_[face][i]);
    }
    glGetIntegerv(GL_STENCIL_WRITEMASK, &stencil_writemask_[0]);
    glGetIntegerv(GL_STENCIL_BACK_WRITEMASK, &stencil_writemask_[1]);
    glGetIntegerv(GL_STENCIL_CLEAR_VALUE, &clear_stencil_);
    glGetFloatv(GL_COLOR_CLEAR_VALUE, clear_color_);
  }

  ~SavedState() {
    if (extended_) {
      glBindFramebuffer(GL_READ_FRAMEBUFFER, static_cast<GLuint>(read_framebuffer_));
      glBindRenderbuffer(GL_RENDERBUFFER, static_cast<GLuint>(renderbuffer_));
      glActiveTexture(GL_TEXTURE1);
      glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(texture1_));
      glBindSampler(1, static_cast<GLuint>(sampler1_));
      constexpr GLenum kFaces[2] = {GL_FRONT, GL_BACK};
      for (int face = 0; face < 2; ++face) {
        const auto& s = stencil_[face];
        glStencilFuncSeparate(kFaces[face], static_cast<GLenum>(s[0]), s[1], static_cast<GLuint>(s[2]));
        glStencilOpSeparate(kFaces[face], static_cast<GLenum>(s[3]), static_cast<GLenum>(s[4]),
                            static_cast<GLenum>(s[5]));
        glStencilMaskSeparate(kFaces[face], static_cast<GLuint>(stencil_writemask_[face]));
      }
      glClearStencil(clear_stencil_);
      glClearColor(clear_color_[0], clear_color_[1], clear_color_[2], clear_color_[3]);
    }
    glUseProgram(static_cast<GLuint>(program_));
    glBindVertexArray(static_cast<GLuint>(vertex_array_));
    glBindBuffer(GL_ARRAY_BUFFER, static_cast<GLuint>(array_buffer_));
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(texture_));
    glBindSampler(0, static_cast<GLuint>(sampler_));
    glActiveTexture(static_cast<GLenum>(active_texture_));
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, static_cast<GLuint>(draw_framebuffer_));
    glBindBuffer(GL_PIXEL_UNPACK_BUFFER, static_cast<GLuint>(unpack_buffer_));
    glPixelStorei(GL_UNPACK_ROW_LENGTH, unpack_row_length_);
    glPixelStorei(GL_UNPACK_SKIP_ROWS, unpack_skip_rows_);
    glPixelStorei(GL_UNPACK_SKIP_PIXELS, unpack_skip_pixels_);
    glPixelStorei(GL_UNPACK_ALIGNMENT, unpack_alignment_);
    glViewport(viewport_[0], viewport_[1], viewport_[2], viewport_[3]);
    glScissor(scissor_box_[0], scissor_box_[1], scissor_box_[2], scissor_box_[3]);
    glBlendFuncSeparate(blend_src_rgb_, blend_dst_rgb_, blend_src_alpha_, blend_dst_alpha_);
    glBlendEquationSeparate(blend_eq_rgb_, blend_eq_alpha_);
    const auto set = [](GLenum capability, GLboolean on) { on ? glEnable(capability) : glDisable(capability); };
    set(GL_BLEND, blend_);
    set(GL_SCISSOR_TEST, scissor_);
    set(GL_DEPTH_TEST, depth_);
    set(GL_STENCIL_TEST, stencil_test_);
    set(GL_CULL_FACE, cull_);
    glColorMask(color_mask_[0], color_mask_[1], color_mask_[2], color_mask_[3]);
  }

private:
  GLint program_, vertex_array_, array_buffer_, active_texture_, texture_, sampler_, draw_framebuffer_, unpack_buffer_;
  GLint unpack_row_length_, unpack_skip_rows_, unpack_skip_pixels_, unpack_alignment_;
  GLint viewport_[4], scissor_box_[4];
  GLint blend_src_rgb_, blend_dst_rgb_, blend_src_alpha_, blend_dst_alpha_, blend_eq_rgb_, blend_eq_alpha_;
  GLboolean blend_, scissor_, depth_, stencil_test_, cull_, color_mask_[4];
  bool extended_ = false;
  GLint read_framebuffer_ = 0, renderbuffer_ = 0, texture1_ = 0, sampler1_ = 0;
  GLint stencil_[2][6] = {}, stencil_writemask_[2] = {}, clear_stencil_ = 0;
  GLfloat clear_color_[4] = {};
};

// Scissor and stencil tests are off afterwards; Pass tracks them from there.
void begin_state() {
  glBindVertexArray(gl.vertex_array);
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
  glDisable(GL_SCISSOR_TEST);
  glDisable(GL_CULL_FACE);
  glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
}

void texture_parameters(GLenum min_filter) {
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, min_filter);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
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
    texture_parameters(texture->mipmaps ? GL_LINEAR_MIPMAP_LINEAR : GL_LINEAR);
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
  gl.masks.clear();
  gl.held.clear();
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
  texture_parameters(GL_LINEAR);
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

// Binds the target's framebuffer.
bool attach_stencil(Target& target) {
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

void uniform_matrix(GLint location, const Rml::ColumnMajorMatrix4f& matrix) {
  glUniformMatrix4fv(location, 1, GL_FALSE, matrix.data());
}

Rml::ColumnMajorMatrix4f matrix_of(const Matrix& matrix) { return Rml::ColumnMajorMatrix4f::FromColumnMajor(matrix.data()); }

enum class Phase : std::uint8_t { Prelude, Prepare, Window };

constexpr int kWindow = -1, kUnbound = -2, kSavedTexture = -3;

// Replays commands. Layer targets are the size of the UI viewport, with row 0 at the bottom; a saved
// texture has row 0 at the top of its region.
class Pass {
public:
  Pass(SavedState& state, int width, int height, int left, int bottom)
      : state_(state), width_(width), height_(height), x_(left), y_(bottom),
        projection_(Rml::ColumnMajorMatrix4f::ProjectOrtho(0.f, static_cast<float>(width), static_cast<float>(height),
                                                           0.f, -10000.f, 10000.f)) {}

  void run(const std::vector<Command>& commands, Phase phase) {
    phase_ = phase;
    for (const auto& c : commands) {
      if (phase == Phase::Prepare && !c.hoisted) continue;
      const auto* draw = std::get_if<Draw>(&c.op);
      if (draw == nullptr || draw->clip) state_.extend();
      if (phase == Phase::Window && c.hoisted) {
        const auto* composite = std::get_if<Composite>(&c.op);
        if (composite != nullptr && composite->destination == 0 && next_held_ < gl.held.size()) {
          blit_in(gl.held[next_held_++], kWindow, *composite);
        }
        continue;
      }
      std::visit([&](const auto& op) { execute(c.layer, op); }, c.op);
    }
  }

  // Draws a layer saved with effects off straight into its texture.
  void render_saved(SavedLayer& layer) {
    if (effects()) state_.extend();
    Texture& texture = *layer.texture;
    glGenTextures(1, &texture.name);
    glBindTexture(GL_TEXTURE_2D, texture.name);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, texture.width, texture.height, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    texture_parameters(GL_LINEAR);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, gl.framebuffer);
    glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, texture.name, 0);
    glViewport(0, 0, texture.width, texture.height);
    bound_ = kSavedTexture;
    scissor_test(false);
    glClearColor(0.f, 0.f, 0.f, 0.f);
    glClear(GL_COLOR_BUFFER_BIT);
    const Rect r = layer.region;
    const auto projection = Rml::ColumnMajorMatrix4f::ProjectOrtho(
        static_cast<float>(r.left), static_cast<float>(r.right), static_cast<float>(r.top),
        static_cast<float>(r.bottom), -10000.f, 10000.f);
    saved_origin_ = {r.left, r.top};
    for (const auto& draw : layer.draws) render(draw, projection);
    glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, 0, 0);
    bound_ = kUnbound;
  }

  void release_temporaries() {
    for (int* slot : {&primary_, &secondary_, &tertiary_}) {
      release_target(*slot);
      *slot = -1;
    }
  }

private:
  int target_of(int layer) const {
    return layer >= 0 && layer < static_cast<int>(layers_.size()) ? layers_[layer] : kWindow;
  }

  void bind(int target) {
    if (bound_ == target) return;
    if (target < 0) {
      glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
      glViewport(x_, y_, width_, height_);
    } else {
      glBindFramebuffer(GL_DRAW_FRAMEBUFFER, gl.targets[target].framebuffer);
      glViewport(0, 0, width_, height_);
    }
    bound_ = target;
  }

  bool use(ProgramId id) {
    const Program* p = rmlui::program(id);
    if (p == nullptr) return false;
    if (program_ != p) glUseProgram(p->name);
    program_ = p;
    return true;
  }

  void scissor_test(bool on) {
    if (on == scissor_on_) return;
    on ? glEnable(GL_SCISSOR_TEST) : glDisable(GL_SCISSOR_TEST);
    scissor_on_ = on;
  }

  void stencil_test(bool on) {
    if (on == stencil_on_) return;
    on ? glEnable(GL_STENCIL_TEST) : glDisable(GL_STENCIL_TEST);
    stencil_on_ = on;
  }

  void scissor_box(int x, int y, int width, int height) {
    const std::array<int, 4> box{x, y, std::max(width, 0), std::max(height, 0)};
    scissor_test(true);
    if (box == scissor_box_) return;
    glScissor(box[0], box[1], box[2], box[3]);
    scissor_box_ = box;
  }

  // A scissor region in UI coordinates, on the bound framebuffer.
  void scissor(const std::optional<Rect>& region) {
    if (!region) {
      scissor_test(false);
      return;
    }
    const Rect& r = *region;
    if (bound_ == kSavedTexture) {
      scissor_box(r.left - saved_origin_[0], r.top - saved_origin_[1], r.width(), r.height());
      return;
    }
    const int ox = bound_ == kWindow ? x_ : 0, oy = bound_ == kWindow ? y_ : 0;
    scissor_box(ox + r.left, oy + height_ - r.bottom, r.width(), r.height());
  }

  // A region of a layer target, in its pixels with row 0 at the bottom.
  void scissor_pixels(const Rect& r) { scissor_box(r.left, r.top, r.width(), r.height()); }

  // The scissor region of a composite in target pixels, the whole target when it has none.
  Rect pixels_of(const Composite& c) const {
    if (!c.scissor) return {0, 0, width_, height_};
    const Rect& s = *c.scissor;
    const Rect r{std::max(s.left, 0), std::max(height_ - s.bottom, 0), std::min(s.right, width_),
                 std::min(height_ - s.top, height_)};
    return r.empty() ? Rect{} : r;
  }

  void quad(Rml::Vector2f uv_offset = {}, Rml::Vector2f uv_scale = Rml::Vector2f(1.f)) {
    glUniform2f(program_->uv_offset, uv_offset.x, uv_offset.y);
    glUniform2f(program_->uv_scale, uv_scale.x, uv_scale.y);
    bind_geometry(gl.quad);
    glDrawElements(GL_TRIANGLES, gl.quad.index_count, GL_UNSIGNED_INT, nullptr);
  }

  void sample(int target) const { glBindTexture(GL_TEXTURE_2D, gl.targets[target].texture); }

  int ensure(int& slot) {
    if (slot < 0) slot = acquire();
    return slot;
  }

  void geometry(Geometry& g, const Matrix* transform, Vec2 translation, const Rml::ColumnMajorMatrix4f& projection) {
    uniform_matrix(program_->transform, transform != nullptr ? projection * matrix_of(*transform) : projection);
    glUniform2f(program_->translate, translation.x, translation.y);
    bind_geometry(g);
    glDrawElements(GL_TRIANGLES, g.index_count, GL_UNSIGNED_INT, nullptr);
  }

  // Renders the clip mask into the bound target's stencil buffer when it holds another, then tests
  // against it.
  void clip(int target, const std::shared_ptr<const ClipMask>& mask) {
    if (!mask) {
      stencil_test(false);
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
      Target& t = gl.targets[target];
      has_stencil = t.stencil;
      if (!has_stencil && !gl.target_stencil_failed) {
        has_stencil = attach_stencil(t);
        bound_ = kUnbound;
        bind(target);
      }
    }
    if (!has_stencil || !use(kTexturedProgram)) {
      stencil_test(false);
      return;
    }
    auto& holds = target < 0 ? gl.window_clip : gl.layer_clip;
    int& test = target < 0 ? gl.window_test : gl.layer_test;
    stencil_test(true);
    if (holds != mask) {
      scissor_test(false);
      glStencilMask(0xff);
      glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);
      glUniform4f(program_->tint, 1.f, 1.f, 1.f, 1.f);
      glBindTexture(GL_TEXTURE_2D, gl.white);
      for (const auto& step : *mask) {
        switch (step.operation) {
        case ClipOperation::Set:
        case ClipOperation::SetInverse: {
          const bool inverse = step.operation == ClipOperation::SetInverse;
          glClearStencil(inverse ? 1 : 0);
          glClear(GL_STENCIL_BUFFER_BIT);
          glStencilOp(GL_KEEP, GL_KEEP, GL_REPLACE);
          glStencilFunc(GL_ALWAYS, inverse ? 0 : 1, 0xff);
          break;
        }
        case ClipOperation::Intersect:
          glStencilOp(GL_KEEP, GL_KEEP, GL_INCR);
          glStencilFunc(GL_ALWAYS, 0, 0xff);
          break;
        }
        geometry(*step.geometry, step.transform.get(), step.translation, projection_);
      }
      glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
      glStencilOp(GL_KEEP, GL_KEEP, GL_KEEP);
      holds = mask;
      test = clip_depth(*mask);
      stencil_ref_ = -1;
    }
    if (stencil_ref_ != test) {
      glStencilFunc(GL_EQUAL, test, 0xff);
      stencil_ref_ = test;
    }
  }

  void render(const Draw& d, const Rml::ColumnMajorMatrix4f& projection) {
    if (!use(d.gradient ? kGradientProgram : kTexturedProgram)) return;
    glUniform4fv(program_->tint, 1, d.tint.data());
    if (d.gradient) {
      const Gradient& g = *d.gradient;
      glUniform1i(program_->function, g.function);
      glUniform2f(program_->p, g.p.x, g.p.y);
      glUniform2f(program_->v, g.v.x, g.v.y);
      glUniform1i(program_->stops, std::max(g.stops, 1));
      glUniform4fv(program_->stop_colors, kMaxStops, &g.colors[0][0]);
      glUniform1fv(program_->stop_positions, kMaxStops, g.positions);
    } else {
      bind_texture(d.texture.get());
    }
    scissor(d.scissor);
    geometry(*d.geometry, d.transform.get(), d.translation, projection);
  }

  void execute(int layer, const Draw& d) {
    const int target = target_of(layer);
    bind(target);
    clip(target, d.clip);
    render(d, projection_);
  }

  void execute(int layer, const Push&) {
    const int target = acquire();
    if (static_cast<int>(layers_.size()) <= layer) layers_.resize(layer + 1, kWindow);
    layers_[layer] = target;
    bind(target);
    scissor_test(false);
    glClearColor(0.f, 0.f, 0.f, 0.f);
    glClear(GL_COLOR_BUFFER_BIT);
  }

  void execute(int layer, const Pop&) {
    release_target(target_of(layer));
    if (layer > 0 && layer < static_cast<int>(layers_.size())) layers_.resize(layer);
  }

  void execute(int, const Composite& c) {
    if (phase_ == Phase::Prelude && (c.destination == 0 || c.source == 0)) return;
    if (phase_ == Phase::Prepare && c.destination == 0) {
      const int result = filtered(c);
      hold_target(result);
      if (result == primary_) primary_ = -1;
      gl.held.push_back(result);
      return;
    }
    blit_in(filtered(c), target_of(c.destination), c);
  }

  void execute(int layer, const SaveTexture& c) {
    Texture& texture = *c.texture;
    if (texture.name != 0) return;
    glGenTextures(1, &texture.name);
    glBindTexture(GL_TEXTURE_2D, texture.name);
    glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, texture.width, texture.height);
    texture_parameters(GL_LINEAR);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, gl.framebuffer);
    glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, texture.name, 0);
    bound_ = kUnbound;
    const int source = target_of(layer);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, source < 0 ? 0 : gl.targets[source].framebuffer);
    scissor_test(false);
    const int sx = source < 0 ? x_ : 0, sy = source < 0 ? y_ : 0;
    const Rect r = c.region;
    // Texture row 0 is the region's top.
    glBlitFramebuffer(sx + r.left, sy + height_ - r.bottom, sx + r.right, sy + height_ - r.top, 0, texture.height,
                      texture.width, 0, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, 0, 0);
  }

  void execute(int layer, const SaveMask& c) {
    const int target = acquire();
    hold_target(target);
    copy(target_of(layer), target, nullptr);
    gl.masks.emplace_back(c.mask.get(), target);
  }

  static int mask_target(const MaskImage* mask) {
    for (const auto& [image, target] : gl.masks) {
      if (image == mask) return target;
    }
    return -1;
  }

  void copy(int source, int destination, const Composite* scissored) {
    bind(destination);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, source < 0 ? 0 : gl.targets[source].framebuffer);
    scissor(scissored != nullptr ? scissored->scissor : std::nullopt);
    const int sx = source < 0 ? x_ : 0, sy = source < 0 ? y_ : 0;
    glBlitFramebuffer(sx, sy, sx + width_, sy + height_, 0, 0, width_, height_, GL_COLOR_BUFFER_BIT, GL_NEAREST);
  }

  void blur(float sigma, int source_destination, int temp, Rect window) {
    const auto params = ui_blur::parameters(sigma);
    Rect region = window;
    use(kPassthroughProgram);
    glUniform4f(program_->tint, 1.f, 1.f, 1.f, 1.f);
    scissor_pixels(region);
    glViewport(0, 0, width_ / 2, height_ / 2);
    bound_ = kUnbound;
    const Rml::Vector2f uv_scale = {width_ % 2 == 1 ? 1.f - 1.f / static_cast<float>(width_) : 1.f,
                                    height_ % 2 == 1 ? 1.f - 1.f / static_cast<float>(height_) : 1.f};
    for (int i = 0; i < params.levels; ++i) {
      region.left = (region.left + 1) / 2;
      region.top = (region.top + 1) / 2;
      region.right = std::max(region.right / 2, region.left);
      region.bottom = std::max(region.bottom / 2, region.top);
      const bool from_source = i % 2 == 0;
      sample(from_source ? source_destination : temp);
      glBindFramebuffer(GL_DRAW_FRAMEBUFFER, gl.targets[from_source ? temp : source_destination].framebuffer);
      scissor_pixels(region);
      quad({}, uv_scale);
    }
    glViewport(0, 0, width_, height_);
    if (params.levels % 2 == 0) {
      sample(source_destination);
      glBindFramebuffer(GL_DRAW_FRAMEBUFFER, gl.targets[temp].framebuffer);
      quad();
    }
    use(kBlurProgram);
    const auto weights = ui_blur::weights(params.sigma);
    glUniform1fv(program_->weights, ui_blur::kWeights, weights.data());
    glUniform2f(program_->tex_min, (region.left + .5f) / width_, (region.top + .5f) / height_);
    glUniform2f(program_->tex_max, (region.right - .5f) / width_, (region.bottom - .5f) / height_);
    glUniform2f(program_->uv_offset, 0.f, 0.f);
    glUniform2f(program_->uv_scale, 1.f, 1.f);
    sample(temp);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, gl.targets[source_destination].framebuffer);
    glUniform2f(program_->texel_offset, 0.f, 1.f / height_);
    quad();
    sample(source_destination);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, gl.targets[temp].framebuffer);
    scissor_pixels({region.left - 1, region.top - 1, region.right + 1, region.bottom + 1});
    glClear(GL_COLOR_BUFFER_BIT);
    scissor_pixels(region);
    glUniform2f(program_->texel_offset, 1.f / width_, 0.f);
    quad();
    scissor_pixels(window);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, gl.targets[temp].framebuffer);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, gl.targets[source_destination].framebuffer);
    glBlitFramebuffer(region.left, region.top, region.right, region.bottom, window.left, window.top, window.right,
                      window.bottom, GL_COLOR_BUFFER_BIT, GL_LINEAR);
    const int scale = 1 << params.levels;
    const Rect scaled{region.left * scale, region.top * scale, region.right * scale, region.bottom * scale};
    if (scaled.left != window.left || scaled.top != window.top || scaled.right != window.right ||
        scaled.bottom != window.bottom) {
      glBlitFramebuffer(region.left, region.top, region.right, region.bottom, scaled.left, scaled.top, scaled.right,
                        scaled.bottom, GL_COLOR_BUFFER_BIT, GL_LINEAR);
    }
    bound_ = source_destination;
  }

  bool has(std::initializer_list<ProgramId> ids) const {
    for (const auto id : ids) {
      if (rmlui::program(id) == nullptr) return false;
    }
    return true;
  }

  void filter(const std::vector<Filter>& filters, Rect window) {
    stencil_test(false);
    for (const auto& f : filters) {
      scissor_pixels(window);
      switch (f.kind) {
      case FilterKind::Opacity:
      case FilterKind::ColorMatrix:
      case FilterKind::Mask: {
        const int mask = f.kind == FilterKind::Mask ? mask_target(f.mask.get()) : -1;
        if (f.kind == FilterKind::Mask && mask < 0) break;
        const ProgramId id = f.kind == FilterKind::Opacity ? kPassthroughProgram
                             : f.kind == FilterKind::Mask  ? kBlendMaskProgram
                                                           : kColorMatrixProgram;
        if (!use(id)) break;
        if (f.kind == FilterKind::Opacity) {
          glUniform4f(program_->tint, f.value, f.value, f.value, f.value);
        } else if (f.kind == FilterKind::ColorMatrix) {
          uniform_matrix(program_->color_matrix, matrix_of(f.matrix));
        } else {
          glActiveTexture(GL_TEXTURE1);
          glBindSampler(1, 0);
          sample(mask);
          glActiveTexture(GL_TEXTURE0);
        }
        glDisable(GL_BLEND);
        sample(primary_);
        bind(ensure(secondary_));
        quad();
        glEnable(GL_BLEND);
        std::swap(primary_, secondary_);
        break;
      }
      case FilterKind::Blur:
        if (!has({kPassthroughProgram, kBlurProgram})) break;
        glDisable(GL_BLEND);
        blur(f.value, primary_, ensure(secondary_), window);
        glEnable(GL_BLEND);
        break;
      case FilterKind::DropShadow: {
        if (!has({kDropShadowProgram, kPassthroughProgram}) || (f.value >= .5f && !has({kBlurProgram}))) break;
        use(kDropShadowProgram);
        glDisable(GL_BLEND);
        glUniform4fv(program_->color, 1, f.color.data());
        glUniform2f(program_->tex_min, (window.left + .5f) / width_, (window.top + .5f) / height_);
        glUniform2f(program_->tex_max, (window.right - .5f) / width_, (window.bottom - .5f) / height_);
        sample(primary_);
        bind(ensure(secondary_));
        quad(Rml::Vector2f(f.offset.x, f.offset.y) / Rml::Vector2f(-static_cast<float>(width_), static_cast<float>(height_)));
        if (f.value >= .5f) {
          blur(f.value, secondary_, ensure(tertiary_), window);
        }
        use(kPassthroughProgram);
        glUniform4f(program_->tint, 1.f, 1.f, 1.f, 1.f);
        bound_ = kUnbound;
        bind(secondary_);
        scissor_pixels(window);
        sample(primary_);
        glEnable(GL_BLEND);
        quad();
        std::swap(primary_, secondary_);
        break;
      }
      }
    }
  }

  void blit_in(int input, int destination, const Composite& c) {
    if (input < 0) return;
    bind(destination);
    clip(destination, c.clip);
    if (!use(kPassthroughProgram)) return;
    glUniform4f(program_->tint, 1.f, 1.f, 1.f, 1.f);
    scissor(c.scissor);
    sample(input);
    if (c.replace) glDisable(GL_BLEND);
    quad();
    if (c.replace) glEnable(GL_BLEND);
  }

  int filtered(const Composite& c) {
    const int source = target_of(c.source);
    if (!c.filters && source >= 0) {
      return source;
    }
    copy(source, ensure(primary_), &c);
    if (c.filters) filter(*c.filters, pixels_of(c));
    return primary_;
  }

  SavedState& state_;
  Phase phase_ = Phase::Window;
  std::size_t next_held_ = 0; // gl.held entries the window's pass has blitted
  int stencil_ref_ = -1;      // the value glStencilFunc tests against, -1 when unknown
  int width_ = 0, height_ = 0; // UI viewport
  int x_ = 0, y_ = 0;          // the viewport's lower-left corner in the window
  Rml::ColumnMajorMatrix4f projection_;
  std::vector<int> layers_{kWindow}; // target of each live layer
  int bound_ = kUnbound;
  const Program* program_ = nullptr;
  bool scissor_on_ = false, stencil_on_ = false; // as begin_state() leaves them
  std::array<int, 4> scissor_box_{-1, -1, -1, -1};
  std::array<int, 2> saved_origin_{};
  int primary_ = -1, secondary_ = -1, tertiary_ = -1;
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

void prepare(Frame& frame) {
  if ((frame.layered || !frame.prelude.empty()) && program(kPassthroughProgram) == nullptr) {
    if (!std::exchange(gl.reported_flat, true)) Log.warn("RmlUi layers draw as with effects off");
    flatten(frame);
  }
  const bool hoisted = frame.hoisted && frame.width > 0 && frame.height > 0;
  if (!hoisted && frame.prelude.empty() && frame.saved_layers.empty()) {
    return;
  }
  SavedState saved;
  ready();
  begin_state();
  if (!frame.saved_layers.empty()) {
    Pass pass(saved, frame.width, frame.height, 0, 0);
    for (auto& layer : frame.saved_layers) pass.render_saved(layer);
    frame.saved_layers.clear();
  }
  for (const auto& prelude : frame.prelude) {
    if (prelude.width <= 0 || prelude.height <= 0) continue;
    fit_targets(prelude.width, prelude.height);
    Pass pass(saved, prelude.width, prelude.height, 0, 0);
    pass.run(prelude.commands, Phase::Prelude);
    pass.release_temporaries();
  }
  frame.prelude.clear();
  if (hoisted) {
    fit_targets(frame.width, frame.height);
    Pass pass(saved, frame.width, frame.height, 0, 0);
    pass.run(frame.commands, Phase::Prepare);
    pass.release_temporaries();
  }
}

void draw(Frame& frame, int, int surface_height) {
  if (frame.commands.empty() && frame.dead_geometry.empty() && frame.dead_textures.empty() && gl.targets.empty()) {
    return;
  }
  SavedState saved;
  ready();
  begin_state();
  if (!frame.commands.empty() && frame.width > 0 && frame.height > 0) {
    fit_targets(frame.width, frame.height);
    Pass pass(saved, frame.width, frame.height, frame.x, surface_height - frame.y - frame.height);
    gl.window_clip.reset();
    pass.run(frame.commands, Phase::Window);
  }
  std::fill(gl.uses.begin(), gl.uses.end(), Use::Free);
  gl.masks.clear();
  gl.held.clear();
  gl.layer_clip.reset();
  gl.window_clip.reset();
  gl.idle = std::exchange(gl.used, false) ? 0 : gl.idle + 1;
  if (!gl.targets.empty() && (frame.commands.empty() || gl.idle > 600)) {
    destroy_targets();
  }
  release(frame);
}

void shutdown_gl() {
  destroy_targets();
  for (auto& p : gl.programs) {
    if (p.name != 0) glDeleteProgram(p.name);
  }
  if (gl.quad.buffers[0] != 0) glDeleteBuffers(2, gl.quad.buffers);
  if (gl.vertex_array != 0) glDeleteVertexArrays(1, &gl.vertex_array);
  if (gl.framebuffer != 0) glDeleteFramebuffers(1, &gl.framebuffer);
  if (gl.white != 0) glDeleteTextures(1, &gl.white);
  gl = {};
}

} // namespace aurora::starlet_backend::rmlui
#endif
