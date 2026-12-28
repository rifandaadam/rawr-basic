#include "raw_hotpx/HotPixel.h"

#include <algorithm>
#include <array>
#include <cassert>
#include <cmath>
#include <cstdint>
#include <vector>

namespace {
using namespace rawr::raw_hotpx;

constexpr uint32_t kW = 64;
constexpr uint32_t kH = 64;

// Flat grey background with mild deterministic texture, normalized 0..1.
std::vector<float> background(uint32_t cfa) {
    std::vector<float> img(kW * kH);
    for (uint32_t y = 0; y < kH; ++y)
        for (uint32_t x = 0; x < kW; ++x) {
            const int label = phaseLabel(cfa, static_cast<int>(((y & 1u) << 1) | (x & 1u)));
            const float base = label == 0 ? 0.20f : label == 3 ? 0.18f : 0.22f;
            img[static_cast<size_t>(y) * kW + x] = base + 0.004f * float((x * 7 + y * 3) % 5);
        }
    return img;
}

float at(const std::vector<float>& img, uint32_t x, uint32_t y) { return img[static_cast<size_t>(y) * kW + x]; }
float& at(std::vector<float>& img, uint32_t x, uint32_t y) { return img[static_cast<size_t>(y) * kW + x]; }

Params enabledParams() {
    Params p;
    p.enabled = true;
    p.noise = kDefaultNoise;
    p.sigma = kDefaultSigma;
    return p;
}

std::vector<float> run(const std::vector<float>& in, uint32_t cfa, const Params& p, const Profile& prof = {}) {
    std::vector<float> out(in.size());
    suppressCpu(in.data(), out.data(), kW, kH, cfa, p, prof);
    return out;
}

// Other-colour photosites adjacent to (x,y) (4-neighborhood, inside the 5x5
// cross-colour check window).
std::vector<std::pair<uint32_t, uint32_t>> otherColour(uint32_t x, uint32_t y, uint32_t cfa) {
    std::vector<std::pair<uint32_t, uint32_t>> pts;
    const int cx = phaseClass(cfa, static_cast<int>(((y & 1u) << 1) | (x & 1u)));
    for (int dy = -2; dy <= 2; ++dy)
        for (int dx = -2; dx <= 2; ++dx) {
            const int xx = int(x) + dx, yy = int(y) + dy;
            if (xx < 0 || yy < 0 || xx >= int(kW) || yy >= int(kH)) continue;
            if (std::abs(dx) + std::abs(dy) > 2) continue;
            if (phaseClass(cfa, ((yy & 1) << 1) | (xx & 1)) != cx) pts.emplace_back(uint32_t(xx), uint32_t(yy));
        }
    return pts;
}

}  // namespace

int main() {
    // Disabled is identity.
    for (uint32_t cfa = 0; cfa < 4; ++cfa) {
        const auto in = background(cfa);
        const auto out = run(in, cfa, Params{});
        assert(out == in);
    }

    // Noise-only input is untouched (no outliers).
    for (uint32_t cfa = 0; cfa < 4; ++cfa) {
        auto in = background(cfa);
        // deterministic sub-noise perturbation: amplitude << sigma * noise
        for (uint32_t y = 0; y < kH; ++y)
            for (uint32_t x = 0; x < kW; ++x)
                at(in, x, y) += 0.0015f * float(int((x * 5 + y * 11) % 7) - 3) / 3.0f;
        const auto out = run(in, cfa, enabledParams());
        assert(out == in);
    }

    // Single hot pixel is replaced by its background; everything else stays.
    for (uint32_t cfa = 0; cfa < 4; ++cfa) {
        auto in = background(cfa);
        const uint32_t hx = 31, hy = 29;
        at(in, hx, hy) = 0.9f;
        const auto out = run(in, cfa, enabledParams());
        assert(at(out, hx, hy) < 0.30f);
        assert(std::abs(at(out, hx, hy) - at(in, hx, hy)) > 0.5f);
        for (uint32_t y = 0; y < kH; ++y)
            for (uint32_t x = 0; x < kW; ++x)
                if (x != hx || y != hy) assert(at(out, x, y) == at(in, x, y));
    }

    // Two adjacent hot pixels of different colours: each has only one raised
    // neighbour (below the two-neighbour threshold), so both are removed.
    {
        const uint32_t cfa = 0;
        auto in = background(cfa);
        // RGGB: (30,30) R and (31,30) G are in the same block, different colours.
        at(in, 30, 30) = 0.9f;
        at(in, 31, 30) = 0.9f;
        const auto out = run(in, cfa, enabledParams());
        assert(at(out, 30, 30) < 0.30f);
        assert(at(out, 31, 30) < 0.30f);
    }

    // Two hot photosites of the same colour: replaced (not enough cross-colour
    // support). They are diagonally adjacent, so both are inside the other's
    // 5x5 window and the trimmed statistics still stand out.
    {
        const uint32_t cfa = 0;  // R at even/even
        auto in = background(cfa);
        at(in, 30, 30) = 0.9f;  // R
        at(in, 32, 32) = 0.9f;  // R, 2 away
        const auto out = run(in, cfa, enabledParams());
        assert(at(out, 30, 30) < 0.30f);
        assert(at(out, 32, 32) < 0.30f);
    }

    // Real light: a hot-looking core with raised neighbours of other colours is kept.
    {
        const uint32_t cfa = 0;
        auto in = background(cfa);
        const uint32_t cx = 32, cy = 32;
        at(in, cx, cy) = 0.95f;
        int n = 0;
        for (const auto& [x, y] : otherColour(cx, cy, cfa)) {
            at(in, x, y) = 0.90f;
            if (++n >= 4) break;
        }
        const auto out = run(in, cfa, enabledParams());
        assert(at(out, cx, cy) == at(in, cx, cy));
    }

    // Edges and corners do not crash and still detect a hot corner pixel if it can.
    {
        const uint32_t cfa = 0;
        auto in = background(cfa);
        at(in, 1, 1) = 0.9f;
        at(in, kW - 2, kH - 2) = 0.9f;
        const auto out = run(in, cfa, enabledParams());
        assert(at(out, 1, 1) < 0.30f);
        assert(at(out, kW - 2, kH - 2) < 0.30f);
    }

    // Noise profile: with a tight profile, a moderate value is flagged; with the
    // scalar fallback it is not.
    {
        const uint32_t cfa = 0;
        auto in = background(cfa);
        at(in, 30, 30) = 0.62f;  // +0.42 above R background
        const auto outScalar = run(in, cfa, enabledParams());  // threshold ~4*0.012=0.048 -> flagged
        // Scalar noise also flags it; make a milder outlier for the profile test.
        auto mild = background(cfa);
        at(mild, 30, 30) = 0.20f + 0.11f;  // +0.11
        Params bigNoise = enabledParams();
        bigNoise.noise = 0.03f;  // 4*0.03 = 0.12 -> not flagged
        const auto outBig = run(mild, cfa, bigNoise);
        assert(at(outBig, 30, 30) == at(mild, 30, 30));
        Params smallNoise = enabledParams();
        smallNoise.noise = 0.01f;  // 4*0.01 = 0.04 -> flagged
        const auto outSmall = run(mild, cfa, smallNoise);
        assert(at(outSmall, 30, 30) < 0.30f);
        (void)outScalar;
        // Profile path: a profile that matches ~0.11 -> a tiny variance at this
        // level means a sharper threshold than scalar noise.
        Profile prof;
        prof.valid = true;
        prof.a = {1e-4f, 1e-4f, 1e-4f};
        prof.b = {1e-6f, 1e-6f, 1e-6f};
        Params profileParams = enabledParams();
        profileParams.noise = 0.03f;  // ignored when the profile is valid
        const auto outProfile = run(mild, cfa, profileParams, prof);
        assert(at(outProfile, 30, 30) < 0.30f);
    }

    // Profile building: identity mapping for RGGB, reordered black levels.
    {
        // Camera2 row-major [S,O] per site, RGGB: R, Gr, Gb, B.
        const double profile[8] = {10.0, 1.0, 20.0, 2.0, 20.0, 2.0, 30.0, 3.0};
        Profile p;
        assert(buildProfile(profile, 8, 0, {100.f, 100.f, 100.f, 100.f}, 1100.f, p));
        assert(p.valid);
        // Camera2 SENSOR_NOISE_PROFILE is normalized: N(x) = sqrt(S*x + O), x in [0, 1].
        // Profile.a is the slope S, Profile.b the offset O.
        assert(std::abs(p.a[0] - 10.0f) < 1e-6f);
        assert(std::abs(p.b[0] - 1.0f) < 1e-6f);
        assert(std::abs(p.a[1] - 20.0f) < 1e-6f);
        assert(std::abs(p.b[1] - 2.0f) < 1e-6f);
        assert(std::abs(p.a[2] - 30.0f) < 1e-6f);
        assert(std::abs(p.b[2] - 3.0f) < 1e-6f);
        // Per-site black (DngSource convention) with black levels [R,G1,G2,B].
        std::array<double, 4> blackSite{100.0, 100.0, 100.0, 100.0};
        Profile q;
        assert(buildProfilePerSite(profile, 8, 0, blackSite, 1100.0, q));
        assert(q.valid);
        // Invalid profile (zero S and O) is rejected.
        const double zero[8] = {};
        Profile bad;
        assert(!buildProfile(zero, 8, 0, {100.f, 100.f, 100.f, 100.f}, 1100.f, bad));
        assert(!bad.valid);
        // Not enough values.
        Profile shortP;
        assert(!buildProfile(profile, 4, 0, {100.f, 100.f, 100.f, 100.f}, 1100.f, shortP));
    }

    // Non-RGGB order: phaseClass matches all four CFA orders.
    assert(phaseClass(0, 0) == 0 && phaseClass(0, 1) == 1 && phaseClass(0, 2) == 1 && phaseClass(0, 3) == 2);
    assert(phaseClass(1, 0) == 1 && phaseClass(1, 1) == 0 && phaseClass(1, 2) == 2 && phaseClass(1, 3) == 1);
    assert(phaseClass(2, 0) == 1 && phaseClass(2, 1) == 2 && phaseClass(2, 2) == 0 && phaseClass(2, 3) == 1);
    assert(phaseClass(3, 0) == 2 && phaseClass(3, 1) == 1 && phaseClass(3, 2) == 1 && phaseClass(3, 3) == 0);

    // Parameter validation bounds.
    {
        Params p = enabledParams();
        assert(validParams(p));
        p.noise = 0.0f;
        assert(!validParams(p));
        p = enabledParams();
        p.sigma = 100.0f;
        assert(!validParams(p));
    }

    // In-place call equals out-of-place.
    {
        const uint32_t cfa = 2;
        auto in = background(cfa);
        at(in, 33, 35) = 0.9f;
        auto out = in;
        suppressCpu(in.data(), out.data(), kW, kH, cfa, enabledParams(), {});
        auto inplace = in;
        suppressCpu(inplace.data(), inplace.data(), kW, kH, cfa, enabledParams(), {});
        assert(out == inplace);
    }

    return 0;
}
