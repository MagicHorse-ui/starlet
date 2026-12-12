#pragma once

// Gaussian blur parameters for RmlUi filters, following RmlUi's GL3 renderer.
// Copyright (c) 2019-2026 The RmlUi Team, and contributors. MIT License, see rmlui_gl.cpp.

#include <algorithm>
#include <array>
#include <cmath>

namespace aurora::starlet_backend::ui_blur {

constexpr int kSize = 7;
constexpr int kWeights = (kSize + 1) / 2;
constexpr int kMaxLevels = 10;
constexpr float kMaxPassSigma = 3.f;

struct Parameters {
  int levels = 0; // times the image is halved before the blur pass
  float sigma = 0.f;
};

inline Parameters parameters(float sigma) {
  Parameters p;
  int log2 = 0;
  for (int v = static_cast<int>(sigma * (2.f / kMaxPassSigma)); v > 1; v >>= 1) ++log2;
  p.levels = std::min(log2, kMaxLevels);
  p.sigma = std::clamp(sigma / static_cast<float>(1 << p.levels), 0.f, kMaxPassSigma);
  return p;
}

// Weights of the centre texel and each side, normalised to sum to one over both sides.
inline std::array<float, kWeights> weights(float sigma) {
  std::array<float, kWeights> w{};
  float sum = 0.f;
  for (int i = 0; i < kWeights; ++i) {
    if (std::fabs(sigma) < .1f) {
      w[i] = i == 0 ? 1.f : 0.f;
    } else {
      w[i] = std::exp(-static_cast<float>(i * i) / (2.f * sigma * sigma)) / (std::sqrt(2.f * 3.14159265f) * sigma);
    }
    sum += (i == 0 ? 1.f : 2.f) * w[i];
  }
  for (auto& weight : w) weight /= sum;
  return w;
}

} // namespace aurora::starlet_backend::ui_blur
