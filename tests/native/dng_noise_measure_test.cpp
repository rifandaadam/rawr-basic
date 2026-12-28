// Merged-DNG NoiseProfile measured from the mosaic: synthetic RGGB with a known per-colour noise model
// (variance = S x + O) over flat patches at many levels plus heavily textured patches and a clipped area.
// The measured model must predict the true variance within 25% at dark, mid and bright levels, texture must
// not inflate it, and an image that cannot be measured must report that instead of inventing a model.
#include "encoding/dng/DngNoiseMeasure.h"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <random>
#include <vector>

using rawrcam::encoding::dng::CfaNoiseInput;
using rawrcam::encoding::dng::measureCfaNoiseProfile;

namespace {

constexpr std::uint32_t kW = 1536, kH = 1024;
constexpr double kBlack = 4096.0, kWhite = 65535.0;

std::vector<std::uint8_t> makeImage(const double s[3], const double o[3], bool textured, unsigned seed) {
    std::mt19937 rng(seed);
    std::normal_distribution<double> gauss(0.0, 1.0);
    std::vector<std::uint8_t> data(std::size_t(kW) * kH * 2);
    const std::uint8_t colour[4] = {0, 1, 1, 2};  // RGGB
    for (std::uint32_t y = 0; y < kH; ++y) {
        for (std::uint32_t x = 0; x < kW; ++x) {
            const int c = colour[(y & 1u) * 2u + (x & 1u)];
            // 16 vertical bands of flat levels 0.006..0.7 (geometric); every third band row-block is textured.
            const std::uint32_t band = x / (kW / 16u);
            double level = 0.006 * std::pow(0.7 / 0.006, double(band) / 15.0);
            const bool tex = textured && (y / 128u) % 3u == 2u;
            if (tex) level *= 1.0 + 0.5 * std::sin(0.9 * double(x)) * std::cos(0.7 * double(y));
            if (level > 0.62 && y < 64u) level = 1.2;  // clipped patch
            const double sd = std::sqrt(s[c] * std::min(level, 1.0) + o[c]);
            double v = level + sd * gauss(rng);
            const double code = std::min(65535.0, std::max(0.0, std::round(kBlack + v * (kWhite - kBlack))));
            const std::uint16_t u = std::uint16_t(code);
            std::memcpy(&data[(std::size_t(y) * kW + x) * 2u], &u, 2);
        }
    }
    return data;
}

CfaNoiseInput inputFor(const std::vector<std::uint8_t>& data, std::uint32_t w, std::uint32_t h) {
    CfaNoiseInput in;
    in.data = data.data();
    in.width = w;
    in.height = h;
    in.rowStrideBytes = kW * 2u;
    in.colors = {0, 1, 1, 2};
    in.black = {float(kBlack), float(kBlack), float(kBlack), float(kBlack)};
    in.white = float(kWhite);
    return in;
}

int check(const char* name, const std::array<double, 6>& got, const double s[3], const double o[3]) {
    int failures = 0;
    for (int c = 0; c < 3; ++c) {
        for (const double x : {0.02, 0.2, 0.6}) {
            const double want = s[c] * x + o[c], have = got[size_t(2 * c)] * x + got[size_t(2 * c + 1)];
            const double rel = have / want - 1.0;
            std::printf("%s colour %d x=%.2f true %.3e measured %.3e (%+.1f%%)\n", name, c, x, want, have, 100.0 * rel);
            if (std::fabs(rel) > 0.25) {
                std::printf("  FAIL\n");
                ++failures;
            }
        }
    }
    return failures;
}

}  // namespace

int main() {
    int failures = 0;
    const double s[3] = {1.4e-5, 2.0e-5, 1.5e-5}, o[3] = {2e-8, 3e-8, 2e-8};
    for (const bool textured : {false, true}) {
        const auto data = makeImage(s, o, textured, 7u);
        const auto result = measureCfaNoiseProfile(inputFor(data, kW, kH));
        if (!result) {
            std::printf("FAIL: not measured (%s)\n", textured ? "textured" : "flat");
            ++failures;
            continue;
        }
        failures += check(textured ? "textured" : "flat", *result, s, o);
    }
    // A high-ISO noise level too (shot noise dominated, large offset).
    {
        const double s2[3] = {4e-4, 6e-4, 4.5e-4}, o2[3] = {1e-6, 1.5e-6, 1e-6};
        const auto data = makeImage(s2, o2, true, 11u);
        const auto result = measureCfaNoiseProfile(inputFor(data, kW, kH));
        if (!result) {
            std::printf("FAIL: high ISO not measured\n");
            ++failures;
        } else {
            failures += check("highiso", *result, s2, o2);
        }
    }
    // Too small to measure.
    {
        const auto data = makeImage(s, o, false, 3u);
        if (measureCfaNoiseProfile(inputFor(data, 24u, 24u))) {
            std::printf("FAIL: tiny image measured\n");
            ++failures;
        }
    }
    // A fully clipped image has nothing to measure.
    {
        std::vector<std::uint8_t> white(std::size_t(kW) * kH * 2, 0xFF);
        if (measureCfaNoiseProfile(inputFor(white, kW, kH))) {
            std::printf("FAIL: clipped image measured\n");
            ++failures;
        }
    }
    std::printf(failures ? "dng_noise_measure_test FAILED (%d)\n" : "dng_noise_measure_test ok\n", failures);
    return failures ? 1 : 0;
}
