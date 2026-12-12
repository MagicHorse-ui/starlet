#include "ui_blur.hpp"

#include <cmath>
#include <iostream>
#include <stdexcept>

using namespace aurora::starlet_backend::ui_blur;
namespace {
void check(bool value, const char* message) { if (!value) throw std::runtime_error(message); }
bool near(float a, float b) { return std::fabs(a - b) < 1e-4f; }

// Values from RmlUi's GL3 SigmaToParameters: halve once per doubling of sigma past 3.
void parameters_halve_large_sigma() {
    check(parameters(0.f).levels == 0 && near(parameters(0.f).sigma, 0.f), "zero sigma");
    check(parameters(2.f).levels == 0 && near(parameters(2.f).sigma, 2.f), "small sigma blurs in one pass");
    check(parameters(3.f).levels == 1 && near(parameters(3.f).sigma, 1.5f), "sigma 3 halves once");
    check(parameters(12.f).levels == 3 && near(parameters(12.f).sigma, 1.5f), "sigma 12 halves three times");
    check(parameters(-4.f).levels == 0 && near(parameters(-4.f).sigma, 0.f), "negative sigma");
    check(parameters(1e6f).levels == kMaxLevels && near(parameters(1e6f).sigma, kMaxPassSigma), "sigma clamps");
}

void weights_sum_to_one() {
    for (float sigma : {0.f, 0.5f, 1.f, 2.f, 3.f}) {
        const auto w = weights(sigma);
        float sum = w[0];
        for (int i = 1; i < kWeights; ++i) sum += 2.f * w[i];
        check(near(sum, 1.f), "weights sum to one");
        for (int i = 1; i < kWeights; ++i) check(w[i] <= w[i - 1], "weights fall off");
    }
    const auto delta = weights(0.05f);
    check(near(delta[0], 1.f) && near(delta[1], 0.f), "tiny sigma passes the centre texel only");
}
} // namespace

int main() {
    try {
        parameters_halve_large_sigma();
        weights_sum_to_one();
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
    return 0;
}
