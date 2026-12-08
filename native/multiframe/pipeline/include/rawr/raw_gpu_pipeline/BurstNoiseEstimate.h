#pragma once
#include <rawr/raw_merge_common/RawMergeCommon.h>

#include <array>
#include <cstdint>
#include <optional>

namespace rawr::raw_gpu_pipeline {

// Per-block layout written by noise_estimate.comp: 4 CFA sites (row-major
// physical site order) x (count, sumLevel, sumDiff, sumDiffSquared).
inline constexpr std::uint32_t kNoiseBlockSize = 32u;
inline constexpr std::uint32_t kNoiseBlockFloats = 16u;

struct BurstNoiseFit {
    rawr::raw_merge_common::CfaNoiseProfile profile{};
    std::uint32_t usableBlocks = 0;
    std::uint32_t bins = 0;
    // Per-site transform that mapped the neighbour onto the reference before the variance was read (b' = gain * b +
    // offset, in the shader's normalized units). Reported for diagnostics; identity when the pair needed nothing.
    std::array<float, 4> gainBySite{1.0f, 1.0f, 1.0f, 1.0f};
    std::array<float, 4> offsetBySite{};
};

// Fits variance = slope * x + offset per CFA site from the difference of two
// consecutive burst frames. Each brightness bin keeps a low quantile of the
// block variances (flat, static blocks; texture, misalignment and motion only
// add variance) corrected for that quantile's bias. Returns nullopt when the
// frame does not span enough usable levels for a stable fit.
std::optional<BurstNoiseFit> fitBurstNoise(const float* blockStats, std::uint32_t blockCount);

// Photometric registration of the pair's *residual*, from the statistics of a pass that already applied the exposure
// gain: per CFA site, the affine (gain, offset) that maps the neighbour's block levels onto the reference's. Estimated
// from one median anchor per brightness bin, so texture does not steer it. The variance fit reads the difference of
// two frames as pure noise, which only holds when both sit on the same transfer curve; a hybrid burst pairs a binned
// mode-1 base with mode-6 companions, whose DCG knee is not an exposure ratio, so the leftover slope difference
// inflates the variance with the blocks' signal energy. Removing it restores the noise-only assumption to first order.
// Compose with the exposure gain the same way the shader does: total = residual.gain * exposureGain, offset as given.
// Identity and fitted=false when the blocks do not support a fit.
struct PairAffine {
    std::array<float, 4> gain{1.0f, 1.0f, 1.0f, 1.0f};
    std::array<float, 4> offset{};
    std::array<bool, 4> fitted{};
};
[[nodiscard]] PairAffine fitPairAffine(const float* blockStats, std::uint32_t blockCount);

}  // namespace rawr::raw_gpu_pipeline
