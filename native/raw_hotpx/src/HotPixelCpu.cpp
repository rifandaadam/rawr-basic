#include "raw_hotpx/HotPixel.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <vector>

namespace rawr::raw_hotpx {
namespace {

constexpr float kOutOfImage = -1e30f;

// Mirrors native/shader_common/shaders/raw_hotpx.glsl. Keep the arithmetic in
// the same order: the GPU parity test compares against this code.
inline float trimBias(float n) { return (0.7865f * std::log(n) + 1.1702f) / (n + 0.6072f); }
inline float trimSpread(float n) { return 0.9629f - 3.0889f / (n - 1.6959f) + 11.8819f / (n * n); }
inline float trimScale(float n) { return 1.0f + 0.4623f / (n - 1.1167f); }

inline float noiseAt(const Params& params, const Profile& profile, int c, float level) {
    // Profile.a is the variance slope (S/range), Profile.b the offset: variance = b + a * level.
    if (profile.valid) return std::sqrt(std::max(0.0f, profile.b[std::size_t(c)] + profile.a[std::size_t(c)] * std::max(level, 0.0f)));
    return params.noise;
}

inline float thresholdAt(const Params& params, const Profile& profile, int c, float level, float spread) {
    return params.sigma * std::max(noiseAt(params, profile, c, level), spread);
}

struct Background {
    float mean;
    float spread;
};

Background backgroundOf(const Params& params, const Profile& profile, int c, float sum, float sum2, float top1,
                        float top2, float n) {
    const float mean = (sum - (top1 + top2)) / (n - 2.0f);
    float spread = 0.0f;
    if (n > 3.0f) {
        const float variance = (sum2 - (top1 * top1 + top2 * top2)) / (n - 2.0f) - mean * mean;
        spread = std::sqrt(std::max(0.0f, variance)) / trimSpread(n);
    }
    return {mean + trimBias(n) * std::max(noiseAt(params, profile, c, mean), spread), spread};
}

inline void addSample(float u, float& n, float& sum, float& sum2, float& t1, float& t2, float& t3) {
    n += u >= 0.0f ? 1.0f : 0.0f;
    const float x = std::max(u, 0.0f);
    sum += x;
    sum2 += x * x;
    t3 = std::max(t3, (u < t2) ? u : t2);  // max(t3, min(t2, u))
    t2 = std::max(t2, (u < t1) ? u : t1);
    t1 = std::max(t1, u);
}

}  // namespace

int phaseLabel(uint32_t cfa, int phase) noexcept {
    static constexpr int kTable[4][4] = {
        {0, 1, 2, 3},  // RGGB: R, G1, G2, B
        {1, 0, 3, 2},  // GRBG
        {2, 3, 0, 1},  // GBRG
        {3, 2, 1, 0},  // BGGR
    };
    return kTable[cfa & 3u][phase & 3];
}

int phaseClass(uint32_t cfa, int phase) noexcept {
    const int label = phaseLabel(cfa, phase);
    return label == 0 ? 0 : (label == 3 ? 2 : 1);
}

bool validParams(const Params& p) noexcept {
    return std::isfinite(p.noise) && p.noise >= kMinNoise && p.noise <= kMaxNoise && std::isfinite(p.sigma) &&
           p.sigma >= kMinSigma && p.sigma <= kMaxSigma;
}

bool validProfile(const Profile& p) noexcept {
    if (!p.valid) return true;
    for (int c = 0; c < 3; ++c) {
        const float a = p.a[std::size_t(c)], b = p.b[std::size_t(c)];
        if (!std::isfinite(a) || !std::isfinite(b) || a < 0.0f || b < 0.0f) return false;
        if (!(a > 0.0f || b > 0.0f)) return false;
    }
    return true;
}

namespace {

bool buildProfileFromPhases(const double* profile, size_t count, uint32_t cfa,
                            const std::array<double, 4>& blackPerPhase, double white, Profile& out) noexcept {
    if (!profile || count < 8 || !(white > 0.0) || !std::isfinite(white)) return false;
    std::array<double, 4> a{};
    std::array<double, 4> b{};
    for (int p = 0; p < 4; ++p) {
        const double s = profile[std::size_t(2 * p)];
        const double o = profile[std::size_t(2 * p + 1)];
        const double black = blackPerPhase[std::size_t(p)];
        if (!std::isfinite(s) || !std::isfinite(o) || s < 0.0 || !(black >= 0.0) || !(white > black)) return false;
        // Camera2 SENSOR_NOISE_PROFILE / DNG NoiseProfile: N(x) = sqrt(S*x + O) with x normalized to [0, 1]
        // (black subtracted, white-scaled). Profile.a is the slope S, Profile.b the offset O.
        a[std::size_t(p)] = s;
        b[std::size_t(p)] = o;
    }
    Profile result{};
    for (int c = 0; c < 3; ++c) {
        double sumA = 0.0, sumB = 0.0;
        int n = 0;
        for (int p = 0; p < 4; ++p) {
            if (phaseClass(cfa, p) != c) continue;
            sumA += a[std::size_t(p)];
            sumB += b[std::size_t(p)];
            ++n;
        }
        if (n == 0) return false;
        result.a[std::size_t(c)] = static_cast<float>(sumA / n);
        result.b[std::size_t(c)] = static_cast<float>(sumB / n);
        if (!std::isfinite(result.a[std::size_t(c)]) || !std::isfinite(result.b[std::size_t(c)]) ||
            result.a[std::size_t(c)] < 0.0f || result.b[std::size_t(c)] < 0.0f ||
            !(result.a[std::size_t(c)] > 0.0f || result.b[std::size_t(c)] > 0.0f))
            return false;
    }
    result.valid = true;
    out = result;
    return true;
}

}  // namespace

bool buildProfile(const double* profile, size_t count, uint32_t cfa, const std::array<float, 4>& blackLogical,
                  float white, Profile& out) noexcept {
    std::array<double, 4> perPhase{};
    for (int p = 0; p < 4; ++p) perPhase[std::size_t(p)] = blackLogical[std::size_t(phaseLabel(cfa, p))];
    return buildProfileFromPhases(profile, count, cfa, perPhase, white, out);
}

bool buildProfilePerSite(const double* profile, size_t count, uint32_t cfa,
                         const std::array<double, 4>& blackPerSite, double white, Profile& out) noexcept {
    return buildProfileFromPhases(profile, count, cfa, blackPerSite, white, out);
}

size_t suppressCpu(const float* input, float* output, uint32_t width, uint32_t height, uint32_t cfa,
                   const Params& params, const Profile& profile) noexcept {
    if (!input || !output || width < 2 || height < 2) return 0;
    std::vector<float> snapshot;
    if (input != output) {
        std::memcpy(output, input, static_cast<size_t>(width) * height * sizeof(float));
    }
    const float* src = input;
    if (input == output) {
        snapshot.assign(input, input + static_cast<size_t>(width) * height);
        src = snapshot.data();
    }
    if (!params.enabled || !validParams(params) || !validProfile(profile)) return 0;

    const int w = static_cast<int>(width);
    const int h = static_cast<int>(height);
    auto at = [&](int x, int y) -> float {
        if (x < 0 || y < 0 || x >= w || y >= h) return kOutOfImage;
        return src[static_cast<size_t>(y) * width + static_cast<size_t>(x)];
    };

    std::size_t replacedCount = 0;
    const int blocksX = (w + 1) / 2;
    const int blocksY = (h + 1) / 2;
    for (int by = 0; by < blocksY; ++by)
        for (int bx = 0; bx < blocksX; ++bx) {
            const int t0x = 2 * bx, t0y = 2 * by;
            float n[3] = {}, sum[3] = {}, sum2[3] = {}, t1[3] = {-1, -1, -1}, t2[3] = {-1, -1, -1},
                  t3[3] = {-1, -1, -1}, t4[3] = {-1, -1, -1}, lo[3] = {1e30f, 1e30f, 1e30f};
            for (int dy = -2; dy <= 3; ++dy)
                for (int dx = -2; dx <= 3; ++dx) {
                    const float u = at(t0x + dx, t0y + dy);
                    const int c = phaseClass(cfa, ((dy & 1) << 1) | (dx & 1));
                    lo[c] = std::min(lo[c], std::fabs(u));
                    t4[c] = std::max(t4[c], std::min(t3[c], u));
                    addSample(u, n[c], sum[c], sum2[c], t1[c], t2[c], t3[c]);
                }

            bool hot[4] = {false, false, false, false};
            float bgMean[4] = {};
            int cls[4] = {};
            float vv[4] = {};
            bool any = false;
            // Site order matches the shader: (0,0), (1,0), (0,1), (1,1).
            for (int i = 0; i < 4; ++i) {
                const int lx = i & 1, ly = i >> 1;
                const float v = at(t0x + lx, t0y + ly);
                vv[i] = v;
                const int c = phaseClass(cfa, ((ly & 1) << 1) | (lx & 1));
                cls[i] = c;
                if (v < 0.0f) continue;
                const float nv = n[c] - 1.0f;
                const float a = v >= t1[c] ? t2[c] : t1[c];
                const float b = v >= t2[c] ? t3[c] : t2[c];
                const float d = v >= t3[c] ? t4[c] : t3[c];
                if (nv >= 3.0f && d < v - 0.99f * thresholdAt(params, profile, c, lo[c], 0.0f)) {
                    const Background bg =
                        backgroundOf(params, profile, c, sum[c] - v, sum2[c] - v * v, a, b, nv);
                    if (v - bg.mean > trimScale(nv) * thresholdAt(params, profile, c, bg.mean, bg.spread)) {
                        hot[i] = true;
                        bgMean[i] = bg.mean;
                        any = true;
                    }
                }
            }
            if (!any) continue;

            float nn[3] = {}, ss[3] = {}, s2[3] = {}, u1[3] = {-1, -1, -1}, u2[3] = {-1, -1, -1},
                  u3[3] = {-1, -1, -1};
            for (int dy = -2; dy <= 3; ++dy)
                for (int dx = -2; dx <= 3; ++dx) {
                    const float u = at(t0x + dx, t0y + dy);
                    const int c = phaseClass(cfa, ((dy & 1) << 1) | (dx & 1));
                    addSample(u, nn[c], ss[c], s2[c], u1[c], u2[c], u3[c]);
                }

            for (int i = 0; i < 4; ++i) {
                if (!hot[i]) continue;
                const int lx = i & 1, ly = i >> 1;
                const int m = cls[i];
                const float v = vv[i];
                float lim[3] = {1e30f, 1e30f, 1e30f};
                for (int k = 0; k < 3; ++k) {
                    const float nk = nn[k] - (k == m ? 1.0f : 0.0f);
                    if (!(nk >= 3.0f)) continue;
                    const float sk = ss[k] - (k == m ? v : 0.0f);
                    const float s2k = s2[k] - (k == m ? v * v : 0.0f);
                    const float ak = (k == m) ? (v >= u1[k] ? u2[k] : u1[k]) : u1[k];
                    const float bk = (k == m) ? (v >= u2[k] ? u3[k] : u2[k]) : u2[k];
                    const Background tk = backgroundOf(params, profile, k, sk, s2k, ak, bk, nk);
                    lim[k] = tk.mean + std::max(std::max(kRaised * noiseAt(params, profile, k, tk.mean), 1.5f * tk.spread),
                                                kSpill * (v - bgMean[i]));
                }
                int up[3] = {0, 0, 0};
                for (int dy = -2; dy <= 2; ++dy)
                    for (int dx = -2; dx <= 2; ++dx) {
                        if (dx == 0 && dy == 0) continue;
                        const float u = at(t0x + lx + dx, t0y + ly + dy);
                        const int c = phaseClass(cfa, (((ly + dy) & 1) << 1) | ((lx + dx) & 1));
                        if (u >= 0.0f && u > lim[c]) up[c] = std::min(up[c] + 1, 2);
                    }
                const int raisedCount = up[0] + up[1] + up[2];
                const int own = up[m];
                if (raisedCount < 2 || raisedCount == own) {
                    output[static_cast<size_t>(t0y + ly) * width + static_cast<size_t>(t0x + lx)] = bgMean[i];
                    ++replacedCount;
                }
            }
        }
    return replacedCount;
}

}  // namespace rawr::raw_hotpx
