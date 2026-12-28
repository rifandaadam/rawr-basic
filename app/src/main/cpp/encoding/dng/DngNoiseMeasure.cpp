#include "encoding/dng/DngNoiseMeasure.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <vector>

namespace rawrcam::encoding::dng {
namespace {

constexpr int kBlock = 8;                       // same-site pixels per block side (16x16 mosaic pixels)
constexpr int kBlockPixels = kBlock * kBlock;
constexpr int kFitTerms = 6;                    // 1, y, x, y^2, x^2, xy
constexpr int kDof = kBlockPixels - kFitTerms;
constexpr int kBins = 12;
constexpr double kMinLevel = 0.004;             // below this the black clip / quantisation bias the variance
constexpr double kMaxLevel = 0.9;
constexpr double kClipLevel = 0.98;             // blocks touching clipped highlights carry no noise information
constexpr std::size_t kMinBlocksPerBin = 40;
constexpr double kQuantile = 0.2;
constexpr double kQuantileZ = -0.8416212335729143;  // standard normal 20% quantile
constexpr double kOutlierFactor = 1.6;              // bins above this x the fit are texture, not noise

// Orthonormal basis of the quadratic terms (the constant is implicit: residual = |t|^2 - sum of all squared projections).
struct Basis {
    double q[kFitTerms][kBlockPixels];
    Basis() {
        double v[kFitTerms][kBlockPixels];
        for (int i = 0; i < kBlockPixels; ++i) {
            const double y = (i / kBlock - 3.5) / 3.5, x = (i % kBlock - 3.5) / 3.5;
            v[0][i] = 1.0;
            v[1][i] = y;
            v[2][i] = x;
            v[3][i] = y * y;
            v[4][i] = x * x;
            v[5][i] = y * x;
        }
        for (int k = 0; k < kFitTerms; ++k) {
            for (int j = 0; j < k; ++j) {
                double dot = 0.0;
                for (int i = 0; i < kBlockPixels; ++i) dot += v[k][i] * q[j][i];
                for (int i = 0; i < kBlockPixels; ++i) v[k][i] -= dot * q[j][i];
            }
            double norm = 0.0;
            for (int i = 0; i < kBlockPixels; ++i) norm += v[k][i] * v[k][i];
            norm = std::sqrt(norm);
            for (int i = 0; i < kBlockPixels; ++i) q[k][i] = v[k][i] / norm;
        }
    }
};

struct BlockStat {
    float mean, variance;
};

struct Point {
    double x, v, w;
};

// Weighted least squares v = S x + O with O >= 0 (through the origin when the free fit leaves the valid range).
bool fitLine(const std::vector<Point>& pts, const std::vector<bool>& use, double& s, double& o) {
    double sw = 0, sx = 0, sv = 0, sxx = 0, sxv = 0;
    int n = 0;
    for (std::size_t i = 0; i < pts.size(); ++i) {
        if (!use[i]) continue;
        const auto& p = pts[i];
        sw += p.w;
        sx += p.w * p.x;
        sv += p.w * p.v;
        sxx += p.w * p.x * p.x;
        sxv += p.w * p.x * p.v;
        ++n;
    }
    if (n < 2) return false;
    const double denom = sw * sxx - sx * sx;
    s = denom > 1e-30 ? (sw * sxv - sx * sv) / denom : 0.0;
    o = denom > 1e-30 ? (sxx * sv - sx * sxv) / denom : 0.0;
    if (!(s > 0.0) || o < 0.0) {
        o = 0.0;
        s = sxx > 0.0 ? sxv / sxx : 0.0;
    }
    return s > 0.0 && std::isfinite(s);
}

// {S, O} of one colour from its blocks, or false.
bool fitColour(const std::vector<BlockStat>& blocks, double& s, double& o) {
    std::vector<std::vector<float>> vars(kBins);
    std::vector<double> meanSum(kBins, 0.0);
    const double logSpan = std::log(kMaxLevel / kMinLevel);
    for (const auto& b : blocks) {
        if (!(b.mean >= kMinLevel && b.mean < kMaxLevel)) continue;
        const int bin = std::min(kBins - 1, int(std::log(b.mean / kMinLevel) / logSpan * kBins));
        vars[size_t(bin)].push_back(b.variance);
        meanSum[size_t(bin)] += b.mean;
    }
    // Lower-quantile bias of a chi-square variance estimate (Wilson-Hilferty).
    const double t = 2.0 / (9.0 * kDof);
    const double cube = 1.0 - t + kQuantileZ * std::sqrt(t);
    const double quantileFactor = cube * cube * cube;
    std::vector<Point> pts;
    for (int bin = 0; bin < kBins; ++bin) {
        auto& v = vars[size_t(bin)];
        if (v.size() < kMinBlocksPerBin) continue;
        const std::size_t k = std::size_t(kQuantile * double(v.size()));
        std::nth_element(v.begin(), v.begin() + std::ptrdiff_t(k), v.end());
        const double var = double(v[k]) / quantileFactor;
        if (!(var > 0.0)) continue;
        pts.push_back({meanSum[size_t(bin)] / double(v.size()), var, 1.0 / (var * var)});
    }
    if (pts.size() < 2) return false;
    std::vector<bool> use(pts.size(), true);
    if (!fitLine(pts, use, s, o)) return false;
    for (int pass = 0; pass < 3; ++pass) {
        std::size_t kept = 0;
        for (std::size_t i = 0; i < pts.size(); ++i) {
            use[i] = pts[i].v <= kOutlierFactor * (s * pts[i].x + o);
            kept += use[i] ? 1u : 0u;
        }
        if (kept < 2) break;
        if (!fitLine(pts, use, s, o)) return false;
    }
    return true;
}

}  // namespace

std::optional<std::array<double, 6>> measureCfaNoiseProfile(const CfaNoiseInput& in) {
    if (!in.data || in.width < 4u * kBlock || in.height < 4u * kBlock || in.rowStrideBytes < in.width * 2u ||
        (in.rowStrideBytes & 1u) != 0 || !(in.white > 0.0f))
        return std::nullopt;
    static const Basis basis;
    std::array<std::vector<BlockStat>, 3> blocks;
    const std::uint32_t planeW = in.width / 2, planeH = in.height / 2;
    for (int phase = 0; phase < 4; ++phase) {
        const std::uint32_t dy = std::uint32_t(phase >> 1), dx = std::uint32_t(phase & 1);
        const std::uint8_t colour = in.colors[size_t(phase)];
        if (colour > 2) return std::nullopt;
        const double range = double(in.white) - double(in.black[size_t(phase)]);
        if (!(range > 0.0)) return std::nullopt;
        const double scale = 1.0 / range, black = in.black[size_t(phase)];
        auto& out = blocks[colour];
        for (std::uint32_t by = 0; by + kBlock <= planeH; by += kBlock) {
            for (std::uint32_t bx = 0; bx + kBlock <= planeW; bx += kBlock) {
                double t[kBlockPixels];
                double sum = 0.0, sumSq = 0.0, peak = -1e30;
                for (int y = 0; y < kBlock; ++y) {
                    const std::uint8_t* row = in.data + std::size_t(2u * (by + std::uint32_t(y)) + dy) * in.rowStrideBytes;
                    for (int x = 0; x < kBlock; ++x) {
                        std::uint16_t raw;
                        std::memcpy(&raw, row + std::size_t(2u * (bx + std::uint32_t(x)) + dx) * 2u, 2);
                        const double value = (double(raw) - black) * scale;
                        t[y * kBlock + x] = value;
                        sum += value;
                        sumSq += value * value;
                        peak = std::max(peak, value);
                    }
                }
                if (peak >= kClipLevel) continue;
                double resid = sumSq - sum * sum / kBlockPixels;  // minus the constant term
                for (int k = 1; k < kFitTerms; ++k) {
                    double dot = 0.0;
                    for (int i = 0; i < kBlockPixels; ++i) dot += basis.q[k][i] * t[i];
                    resid -= dot * dot;
                }
                out.push_back({float(sum / kBlockPixels), float(std::max(resid, 0.0) / kDof)});
            }
        }
    }
    double s[3] = {}, o[3] = {};
    bool ok[3];
    for (int c = 0; c < 3; ++c) ok[c] = fitColour(blocks[size_t(c)], s[c], o[c]);
    if (!ok[1]) return std::nullopt;
    for (int c = 0; c < 3; c += 2) {
        if (!ok[c]) {
            s[c] = s[1];
            o[c] = o[1];
        }
    }
    constexpr double kMinOffset = 1e-10;  // a profile with no read noise at all upsets raw developers
    for (int c = 0; c < 3; ++c) o[c] = std::max(o[c], kMinOffset);
    return std::array<double, 6>{s[0], o[0], s[1], o[1], s[2], o[2]};
}

}  // namespace rawrcam::encoding::dng
