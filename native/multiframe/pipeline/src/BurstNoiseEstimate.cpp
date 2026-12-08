#include "rawr/raw_gpu_pipeline/BurstNoiseEstimate.h"

#include <algorithm>
#include <cmath>
#include <vector>

namespace rawr::raw_gpu_pipeline {
namespace {
constexpr std::uint32_t kMinSamplesPerBlock = 128u;
constexpr std::uint32_t kBins = 24u;
constexpr std::size_t kMinBlocksPerBin = 24u;
constexpr std::uint32_t kMinBins = 4u;
// Low quantile of the per-block variances within a brightness bin.
constexpr double kQuantile = 0.2;
// Refinement passes: the quantile is re-taken on each block's variance relative to the current fit, so blocks of different
// levels within one bin compare like with like. The first pass alone took the quantile of the raw variances, which picks
// the bin's darker blocks while the point sits at its median level: 3% low on a continuous spread of levels, 11-19% low
// on a few flat patches (tests/native/burst_noise_fit_test.cpp).
constexpr int kRefinePasses = 3;
constexpr double kQuantileZ = -0.8416;  // standard normal quantile for 0.2
constexpr double kMinOffset = 1e-10;

struct Sample {
    double level;
    double variance;
    double count;
};

struct Point {
    double level;
    double variance;
};

// Relative-error weighted least squares for variance = a * x + b.
bool fitLine(const std::vector<Point>& points, double& a, double& b) {
    double s00 = 0, s01 = 0, s11 = 0, t0 = 0, t1 = 0;
    for (const auto& p : points) {
        const double w = 1.0 / (p.variance * p.variance);
        s00 += w * p.level * p.level;
        s01 += w * p.level;
        s11 += w;
        t0 += w * p.level * p.variance;
        t1 += w * p.variance;
    }
    const double det = s00 * s11 - s01 * s01;
    if (!(std::abs(det) > 0.0)) return false;
    a = (t0 * s11 - s01 * t1) / det;
    b = (s00 * t1 - s01 * t0) / det;
    if (a < 0.0) {  // flat curve: offset only
        a = 0.0;
        b = t1 / s11;
    }
    if (b < kMinOffset) {  // shot-noise dominated: refit the slope through the floor
        b = kMinOffset;
        double num = 0, den = 0;
        for (const auto& p : points) {
            const double w = 1.0 / (p.variance * p.variance);
            num += w * p.level * (p.variance - b);
            den += w * p.level * p.level;
        }
        a = den > 0.0 ? std::max(0.0, num / den) : 0.0;
    }
    return std::isfinite(a) && std::isfinite(b) && (a > 0.0 || b > kMinOffset);
}
}  // namespace

std::optional<BurstNoiseFit> fitBurstNoise(const float* blockStats, std::uint32_t blockCount) {
    if (!blockStats || blockCount == 0u) return std::nullopt;
    BurstNoiseFit fit{};
    std::uint32_t minBins = kBins;
    for (std::uint32_t site = 0; site < 4u; ++site) {
        std::vector<Sample> samples;
        samples.reserve(blockCount);
        for (std::uint32_t i = 0; i < blockCount; ++i) {
            const float* s = blockStats + std::size_t(i) * kNoiseBlockFloats + site * 4u;
            const double n = s[0];
            if (n < kMinSamplesPerBlock) continue;
            const double level = s[1] / n;
            const double diffVariance = (s[3] - double(s[2]) * s[2] / n) / (n - 1.0);
            // Difference of two independent frames carries twice the variance.
            const double variance = 0.5 * diffVariance;
            if (!(std::isfinite(level) && std::isfinite(variance) && variance > 0.0) || level < 0.0) continue;
            samples.push_back({level, variance, n});
        }
        if (site == 0u) fit.usableBlocks = std::uint32_t(samples.size());
        if (samples.size() < kMinBlocksPerBin * kMinBins) return std::nullopt;
        std::sort(samples.begin(), samples.end(), [](const Sample& l, const Sample& r) { return l.level < r.level; });
        std::vector<Point> points;
        const std::size_t perBin = std::max<std::size_t>(kMinBlocksPerBin, samples.size() / kBins);
        for (std::size_t begin = 0; begin + kMinBlocksPerBin <= samples.size(); begin += perBin) {
            const std::size_t end = std::min(samples.size(), begin + perBin);
            std::vector<double> variances, levels;
            double count = 0.0;
            for (std::size_t i = begin; i < end; ++i) {
                variances.push_back(samples[i].variance);
                levels.push_back(samples[i].level);
                count += samples[i].count;
            }
            const std::size_t q = std::size_t(kQuantile * double(variances.size() - 1));
            std::nth_element(variances.begin(), variances.begin() + q, variances.end());
            std::nth_element(levels.begin(), levels.begin() + levels.size() / 2, levels.end());
            // Sample variance of n samples ~ variance * chi2(n-1)/(n-1); its low
            // quantile sits below the mean by about z*sqrt(2/(n-1)).
            const double meanCount = count / double(end - begin);
            const double bias = 1.0 + kQuantileZ * std::sqrt(2.0 / std::max(meanCount - 1.0, 1.0));
            const double v = variances[q] / std::max(bias, 0.5);
            if (v > 0.0 && std::isfinite(v)) points.push_back({levels[levels.size() / 2], v});
        }
        if (points.size() < kMinBins) return std::nullopt;
        minBins = std::min<std::uint32_t>(minBins, std::uint32_t(points.size()));
        double a = 0.0, b = 0.0;
        if (!fitLine(points, a, b)) return std::nullopt;
        for (int pass = 0; pass < kRefinePasses; ++pass) {
            std::vector<Point> refined;
            for (std::size_t begin = 0; begin + kMinBlocksPerBin <= samples.size(); begin += perBin) {
                const std::size_t end = std::min(samples.size(), begin + perBin);
                std::vector<double> ratios, levels;
                double count = 0.0;
                for (std::size_t i = begin; i < end; ++i) {
                    const double model = a * samples[i].level + b;
                    if (!(model > 0.0)) continue;
                    ratios.push_back(samples[i].variance / model);
                    levels.push_back(samples[i].level);
                    count += samples[i].count;
                }
                if (ratios.size() < kMinBlocksPerBin) continue;
                const std::size_t q = std::size_t(kQuantile * double(ratios.size() - 1));
                std::nth_element(ratios.begin(), ratios.begin() + q, ratios.end());
                std::nth_element(levels.begin(), levels.begin() + levels.size() / 2, levels.end());
                const double meanCount = count / double(ratios.size());
                const double bias = 1.0 + kQuantileZ * std::sqrt(2.0 / std::max(meanCount - 1.0, 1.0));
                const double level = levels[levels.size() / 2];
                const double v = (a * level + b) * ratios[q] / std::max(bias, 0.5);
                if (v > 0.0 && std::isfinite(v)) refined.push_back({level, v});
            }
            double ra = 0.0, rb = 0.0;
            if (refined.size() < kMinBins || !fitLine(refined, ra, rb)) break;
            a = ra;
            b = rb;
        }
        fit.profile.slopeBySite[site] = float(a);
        fit.profile.offsetBySite[site] = float(b);
    }
    fit.bins = minBins;
    if (!rawr::raw_merge_common::valid(fit.profile)) return std::nullopt;
    return fit;
}

PairAffine fitPairAffine(const float* blockStats, std::uint32_t blockCount) {
    PairAffine out{};
    if (!blockStats || blockCount == 0u) return out;
    for (std::uint32_t site = 0; site < 4u; ++site) {
        // The layout holds the reference's block mean and the pair's mean difference, so the neighbour's mean is
        // level - meanDiff.
        std::vector<Point> points;  // level = reference mean, variance = neighbour mean
        points.reserve(blockCount);
        for (std::uint32_t i = 0; i < blockCount; ++i) {
            const float* s = blockStats + std::size_t(i) * kNoiseBlockFloats + site * 4u;
            const double n = s[0];
            if (n < kMinSamplesPerBlock) continue;
            const double levelA = s[1] / n;
            const double levelB = levelA - s[2] / n;
            if (!(std::isfinite(levelA) && std::isfinite(levelB)) || levelA < 0.0 || levelB < 0.0) continue;
            points.push_back({levelA, levelB});
        }
        if (points.size() < kMinBlocksPerBin * kMinBins) continue;
        std::sort(points.begin(), points.end(), [](const Point& l, const Point& r) { return l.level < r.level; });
        // One anchor per brightness bin from the bin's medians. Median, not mean: a block of texture or of a moving
        // edge is an outlier in the pair's levels, while the curve difference is the same for every block of a level.
        const std::size_t perBin = std::max<std::size_t>(kMinBlocksPerBin, points.size() / kBins);
        std::vector<Point> anchors;
        for (std::size_t begin = 0; begin + kMinBlocksPerBin <= points.size(); begin += perBin) {
            const std::size_t end = std::min(points.size(), begin + perBin);
            std::vector<double> la, lb;
            la.reserve(end - begin);
            lb.reserve(end - begin);
            for (std::size_t i = begin; i < end; ++i) {
                la.push_back(points[i].level);
                lb.push_back(points[i].variance);
            }
            const auto median = [](std::vector<double>& v) {
                std::nth_element(v.begin(), v.begin() + v.size() / 2, v.end());
                return v[v.size() / 2];
            };
            anchors.push_back({median(la), median(lb)});
        }
        if (anchors.size() < kMinBins) continue;
        // Ordinary least squares of the neighbour's level on the reference's: neighbour = a * reference + b.
        double sxx = 0, sx = 0, sy = 0, sxy = 0;
        for (const auto& p : anchors) {
            sxx += p.level * p.level;
            sx += p.level;
            sy += p.variance;
            sxy += p.level * p.variance;
        }
        const double n = double(anchors.size());
        const double det = sxx * n - sx * sx;
        if (!(std::fabs(det) > 1e-12)) continue;
        const double a = (sxy * n - sx * sy) / det;
        const double b = (sxx * sy - sx * sxy) / det;
        if (!(std::isfinite(a) && std::isfinite(b))) continue;
        // A wild gain means the pair is not a tone-curve difference (motion, or a broken neighbour): leave it alone.
        if (!(a > 0.5 && a < 2.0)) continue;
        // neighbour = a * reference + b  =>  reference = (neighbour - b) / a.
        out.gain[site] = float(1.0 / a);
        out.offset[site] = float(-b / a);
        out.fitted[site] = true;
    }
    return out;
}

}  // namespace rawr::raw_gpu_pipeline
