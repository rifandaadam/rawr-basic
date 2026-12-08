// Burst noise fit against a known noise model: synthetic block statistics (noise_estimate.comp layout) with the sample
// variance of n Gaussian differences at continuous brightness levels, plus blocks whose variance texture or misalignment
// raised. The fitted variance must match the true a x + b over the whole level range: within 3% on clean statistics; with
// textured blocks it may read up to 6% high (texture only adds variance), never more than 2% low. An underestimate makes
// the merges reject frames that differ only by noise.
#include "rawr/raw_gpu_pipeline/BurstNoiseEstimate.h"

#include <cassert>
#include <cmath>
#include <cstdio>
#include <random>
#include <vector>

using rawr::raw_gpu_pipeline::fitBurstNoise;
using rawr::raw_gpu_pipeline::fitPairAffine;
using rawr::raw_gpu_pipeline::kNoiseBlockFloats;

namespace {

struct Case {
    const char* name;
    double a, b;
    double texturedShare;  // blocks whose variance is raised by texture / misalignment
    bool discreteLevels;   // a few flat patches instead of a continuous spread
};

struct Range {
    double low = 0.0, high = 0.0;  // most negative and most positive relative error of the fitted variance
};

// Relative error range of the fitted variance over the level range, any site.
Range errorRange(const Case& c, unsigned seed) {
    constexpr std::uint32_t kBlocks = 3000, kSamples = 256;
    std::mt19937 rng(seed);
    std::uniform_real_distribution<double> unit(0.0, 1.0);
    std::normal_distribution<double> gauss(0.0, 1.0);
    std::chi_squared_distribution<double> chi(kSamples - 1);
    std::exponential_distribution<double> texture(1.0 / 1.5);
    std::vector<float> stats(std::size_t(kBlocks) * kNoiseBlockFloats);
    for (std::uint32_t i = 0; i < kBlocks; ++i) {
        double u = unit(rng);
        if (c.discreteLevels) u = std::floor(u * 12.0) / 11.0;
        const double level = 0.002 * std::pow(0.8 / 0.002, u);
        for (int site = 0; site < 4; ++site) {
            double v = c.a * level + c.b;
            if (unit(rng) < c.texturedShare) v *= 1.0 + texture(rng);
            const double sampleVariance = 2.0 * v * chi(rng) / double(kSamples - 1);  // of the difference of two frames
            const double meanDiff = gauss(rng) * std::sqrt(2.0 * v / kSamples);
            const double meanLevel = level + gauss(rng) * std::sqrt(v / kSamples);
            float* s = stats.data() + std::size_t(i) * kNoiseBlockFloats + site * 4;
            s[0] = float(kSamples);
            s[1] = float(meanLevel * kSamples);
            s[2] = float(meanDiff * kSamples);
            s[3] = float(sampleVariance * (kSamples - 1) + meanDiff * meanDiff * kSamples);
        }
    }
    const auto fit = fitBurstNoise(stats.data(), kBlocks);
    assert(fit);
    Range r;
    for (int site = 0; site < 4; ++site)
        for (double level = 0.002; level <= 0.8; level *= 1.25) {
            const double got = fit->profile.slopeBySite[site] * level + fit->profile.offsetBySite[site];
            const double e = got / (c.a * level + c.b) - 1.0;
            r.low = std::min(r.low, e);
            r.high = std::max(r.high, e);
        }
    std::printf("  %-26s variance error %+5.1f%% .. %+5.1f%%  (site 0: a %.4g b %.4g, true %.4g %.4g)\n", c.name,
                100.0 * r.low, 100.0 * r.high, fit->profile.slopeBySite[0], fit->profile.offsetBySite[0], c.a, c.b);
    return r;
}

}  // namespace

// A pair whose transfer curves differ (the hybrid case: a mode-1 base against a mode-6 companion). The neighbour sits
// on b = g * a + c, so the raw difference carries the pair's signal, not just noise. Without registration the variance
// fit is inflated by the scene's energy; with the fitted affine it must come back to the true noise model.
struct MismatchedPair {
    double biasBefore = 0.0;   // mean relative error of the variance fit, no registration
    double biasAfter = 0.0;    // ... with fitPairAffine applied to the block statistics
    double gain = 0.0, offset = 0.0;  // the affine fitPairAffine found (site 0)
    bool fitted = false;
};

MismatchedPair mismatchedPair(double a, double b, double gain, double offset, double texture, unsigned seed) {
    constexpr std::uint32_t kBlocks = 3000, kSamples = 256;
    std::mt19937 rng(seed);
    std::uniform_real_distribution<double> unit(0.0, 1.0);
    std::normal_distribution<double> gauss(0.0, 1.0);
    // The scene and both frames' noise, fixed for the run so the two passes see identical data.
    struct Sample {
        double ra, rb;
    };
    std::vector<Sample> samples(std::size_t(kBlocks) * kSamples);
    std::vector<double> levelA(kBlocks);
    for (std::uint32_t i = 0; i < kBlocks; ++i) {
        levelA[i] = 0.002 * std::pow(0.8 / 0.002, unit(rng));
        const double levelB = gain * levelA[i] + offset;
        const double vA = a * levelA[i] + b, vB = a * levelB + b;
        for (std::uint32_t k = 0; k < kSamples; ++k) {
            // Within-block signal: the scene's texture, seen through each frame's own curve (hence `gain` on the
            // neighbour's copy). This is the part the variance fit cannot tell from noise once the pair sits on
            // different curves: with no registration the difference keeps (1 - gain) times it.
            const double t = texture * levelA[i] * gauss(rng);
            samples[std::size_t(i) * kSamples + k] = {levelA[i] + t + std::sqrt(vA) * gauss(rng),
                                                      levelB + gain * t + std::sqrt(vB) * gauss(rng)};
        }
    }
    // One pass exactly as noise_estimate.comp does it: b is mapped by (gain, offset) *per sample*, then the block
    // accumulates sum(level), sum(diff) and sum(diff^2). Pass 1 is the identity, pass 2 the fitted residual.
    const auto passStats = [&](double g, double o) {
        std::vector<float> stats(std::size_t(kBlocks) * kNoiseBlockFloats);
        for (std::uint32_t i = 0; i < kBlocks; ++i)
            for (std::uint32_t site = 0; site < 4; ++site) {
                double sa = 0, sd = 0, sdd = 0;
                for (std::uint32_t k = 0; k < kSamples; ++k) {
                    const auto& sm = samples[std::size_t(i) * kSamples + k];
                    const double d = sm.ra - (g * sm.rb + o);
                    sa += sm.ra;
                    sd += d;
                    sdd += d * d;
                }
                float* s = stats.data() + std::size_t(i) * kNoiseBlockFloats + site * 4;
                s[0] = float(kSamples);
                s[1] = float(sa);
                s[2] = float(sd);
                s[3] = float(sdd);
            }
        return stats;
    };
    MismatchedPair out{};
    const auto first = passStats(1.0, 0.0);
    const auto before = fitBurstNoise(first.data(), kBlocks);
    const auto affine = fitPairAffine(first.data(), kBlocks);
    out.fitted = affine.fitted[0];
    out.gain = affine.gain[0];
    out.offset = affine.offset[0];
    const auto second = out.fitted ? passStats(affine.gain[0], affine.offset[0]) : first;
    const auto after = fitBurstNoise(second.data(), kBlocks);
    // Target: the fit's own definition, the mean of the two frames' variance in the reference's units. The merge
    // weights each companion by that mean (see hdrq_merge). The neighbour's variance is in its own units, so it is
    // divided by the pair's gain squared to bring it onto the reference's scale.
    const auto expected = [&](double level) {
        const double levelB = gain * level + offset;
        const double vA = a * level + b, vB = a * levelB + b;
        return 0.5 * (vA + vB / (gain * gain));
    };
    const auto meanError = [&](const std::optional<rawr::raw_gpu_pipeline::BurstNoiseFit>& f) {
        if (!f) return 1e9;
        double sum = 0.0;
        int n = 0;
        for (double level = 0.002; level <= 0.8; level *= 1.25)
            for (int site = 0; site < 4; ++site) {
                const double got = f->profile.slopeBySite[site] * level + f->profile.offsetBySite[site];
                sum += got / expected(level) - 1.0;
                ++n;
            }
        return sum / n;
    };
    out.biasBefore = meanError(before);
    out.biasAfter = meanError(after);
    return out;
}

int main() {
    const Case cases[] = {
        {"high ISO, flat", 1.5e-4, 1e-7, 0.0, false},
        {"low ISO, flat", 2e-5, 2e-8, 0.0, false},
        {"high ISO, 40% textured", 1.5e-4, 1e-7, 0.4, false},
        {"low ISO, 40% textured", 2e-5, 2e-8, 0.4, false},
        {"high ISO, 12 patches", 1.5e-4, 1e-7, 0.0, true},
        {"read-noise heavy", 3e-5, 2e-6, 0.2, false},
    };
    bool ok = true;
    for (const auto& c : cases) {
        Range worst;
        for (unsigned seed = 1; seed <= 3; ++seed) {
            const Range r = errorRange(c, seed);
            worst.low = std::min(worst.low, r.low);
            worst.high = std::max(worst.high, r.high);
        }
        const bool pass = c.texturedShare > 0.0 ? worst.low > -0.02 && worst.high < 0.06 : worst.low > -0.03 && worst.high < 0.03;
        if (!pass) std::printf("  ^ out of bounds\n");
        ok = ok && pass;
    }
    if (!ok) {
        std::printf("burst_noise_fit_test FAILED\n");
        return 1;
    }
    // The hybrid case: a mode-1 base against a mode-6 companion, whose curve is not an exposure ratio. The gain is
    // fitted from the blocks, so the test states it as a pair (1.35x, +0.01) rather than feeding it in.
    {
        constexpr double a = 1.5e-4, b = 1e-7, gain = 1.35, offset = 0.01;
        const auto p = mismatchedPair(a, b, gain, offset, 0.02, 7u);
        std::printf("  %-26s before %+6.1f%%  after %+6.1f%%  (gain %.3f offset %+.4f fitted %d)\n",
                    "mismatched curves", 100.0 * p.biasBefore, 100.0 * p.biasAfter, p.gain, p.offset, p.fitted ? 1 : 0);
        if (!p.fitted) {
            std::printf("  ^ fitPairAffine did not fit\n");
            ok = false;
        } else if (!(std::fabs(p.gain - 1.0 / gain) < 0.02 || std::fabs(p.gain - gain) < 0.02)) {
            std::printf("  ^ fitPairAffine gain is not the pair's ratio\n");
            ok = false;
        } else if (!(std::fabs(p.biasAfter) < 0.02 && std::fabs(p.biasAfter) < 0.2 * std::fabs(p.biasBefore))) {
            std::printf("  ^ registration did not remove the pair's signal from the variance\n");
            ok = false;
        }
    }
    if (!ok) {
        std::printf("burst_noise_fit_test FAILED\n");
        return 1;
    }
    std::printf("burst_noise_fit_test passed\n");
    return 0;
}
