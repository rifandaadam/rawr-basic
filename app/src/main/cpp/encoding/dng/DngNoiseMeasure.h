#pragma once

#include <array>
#include <cstdint>
#include <optional>

namespace rawrcam::encoding::dng {

// A stored RAW mosaic whose noise is measured from its pixels (little-endian uint16 rows).
struct CfaNoiseInput {
    const std::uint8_t* data = nullptr;
    std::uint32_t width = 0, height = 0;
    std::uint32_t rowStrideBytes = 0;
    std::array<std::uint8_t, 4> colors{};  // row-major 2x2 colour per site, 0 = R, 1 = G, 2 = B
    std::array<float, 4> black{};          // black level per site, same order
    float white = 0.0f;
};

// DNG NoiseProfile {S_R, O_R, S_G, O_G, S_B, O_B} (variance = S * x + O, x = (value - black) / (white - black))
// measured from the mosaic itself, for merged images whose noise no sensor metadata describes. Flat-block
// statistics: per site, 8x8 blocks of same-site pixels lose a quadratic fit; within each brightness bin the lower
// quantile of the residual variance (texture only adds variance; the quantile is corrected for its chi-square bias)
// is fitted, relative-error weighted, with bins well above the fit dropped. nullopt when the image has too few
// usable flat blocks for green; a red or blue that cannot be measured takes green's model.
std::optional<std::array<double, 6>> measureCfaNoiseProfile(const CfaNoiseInput& input);

}  // namespace rawrcam::encoding::dng
