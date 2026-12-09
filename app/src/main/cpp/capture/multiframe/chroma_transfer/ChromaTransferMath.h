#pragma once

// Pure CPU reference for the chroma transfer pass (ChromaTransferGpu). The GPU shaders implement exactly these formulas;
// this header exists so the maths can be pinned by a host test before it runs on a device, and so the shader author has
// one unambiguous definition to mirror.
//
// The transfer is a guided filter (He, Sun & Tang, "Guided Image Filtering", TPAMI 2013) at the donor cell resolution,
// whose coefficients a,b are upsampled with a separable cubic B-spline and applied to the full-resolution guide. The
// B-spline is the upsampler; the guided filter is the model.

#include <cmath>
#include <cstdint>
#include <vector>

namespace rawrcam::capture::multiframe::chroma_transfer {

struct Plane {
    int w = 0;
    int h = 0;
    std::vector<float> v;
    Plane() = default;
    Plane(int width, int height, float fill = 0.0f) : w(width), h(height), v(std::size_t(width) * height, fill) {}
    float& at(int x, int y) { return v[std::size_t(y) * w + x]; }
    float at(int x, int y) const { return v[std::size_t(y) * w + x]; }
};

inline int clampIndex(int v, int n) { return v < 0 ? 0 : (v >= n ? n - 1 : v); }

// Mean over a (2r+1)^2 window with edge clamping.
inline Plane boxMean(const Plane& p, int r) {
    Plane out(p.w, p.h);
    for (int y = 0; y < p.h; ++y) {
        for (int x = 0; x < p.w; ++x) {
            float s = 0.0f;
            int n = 0;
            for (int dy = -r; dy <= r; ++dy)
                for (int dx = -r; dx <= r; ++dx) {
                    s += p.at(clampIndex(x + dx, p.w), clampIndex(y + dy, p.h));
                    ++n;
                }
            out.at(x, y) = s / float(n);
        }
    }
    return out;
}

// Guided filter coefficients a,b at the guide/target resolution, then smoothed the standard way (a_s = mean(a),
// b_s = mean(b)). target ~ a*guide + b.
inline void guidedCoefficients(const Plane& guide, const Plane& target, int r, float eps, Plane& aOut, Plane& bOut) {
    const Plane meanI = boxMean(guide, r);
    const Plane meanP = boxMean(target, r);
    Plane ip(guide.w, guide.h);
    Plane ii(guide.w, guide.h);
    for (std::size_t i = 0; i < guide.v.size(); ++i) {
        ip.v[i] = guide.v[i] * target.v[i];
        ii.v[i] = guide.v[i] * guide.v[i];
    }
    const Plane meanIP = boxMean(ip, r);
    const Plane meanII = boxMean(ii, r);
    Plane a(guide.w, guide.h);
    Plane b(guide.w, guide.h);
    for (std::size_t i = 0; i < a.v.size(); ++i) {
        const float cov = meanIP.v[i] - meanI.v[i] * meanP.v[i];
        const float var = meanII.v[i] - meanI.v[i] * meanI.v[i];
        a.v[i] = cov / (var + eps);
        b.v[i] = meanP.v[i] - a.v[i] * meanI.v[i];
    }
    aOut = boxMean(a, r);
    bOut = boxMean(b, r);
}

// Cubic B-spline weights for the four taps at k = -1,0,1,2 given the fractional position t in [0,1).
inline void bsplineWeights(float t, float w[4]) {
    const float t2 = t * t;
    const float t3 = t2 * t;
    w[0] = (1.0f - t) * (1.0f - t) * (1.0f - t) / 6.0f;
    w[1] = (3.0f * t3 - 6.0f * t2 + 4.0f) / 6.0f;
    w[2] = (-3.0f * t3 + 3.0f * t2 + 3.0f * t + 1.0f) / 6.0f;
    w[3] = t3 / 6.0f;
}

// Separable cubic B-spline upsample from a coarse plane to (outW x outH), factor f per axis.
inline Plane bsplineUpsample(const Plane& coarse, float f, int outW, int outH) {
    // Horizontal pass into an intermediate of (outW x coarse.h).
    Plane tmp(outW, coarse.h);
    for (int y = 0; y < coarse.h; ++y) {
        for (int x = 0; x < outW; ++x) {
            const float pos = (float(x) + 0.5f) / f - 0.5f;
            const int i0 = int(std::floor(pos));
            const float t = pos - float(i0);
            float wgt[4];
            bsplineWeights(t, wgt);
            float s = 0.0f;
            for (int k = 0; k < 4; ++k) s += wgt[k] * coarse.at(clampIndex(i0 + k - 1, coarse.w), y);
            tmp.at(x, y) = s;
        }
    }
    // Vertical pass.
    Plane out(outW, outH);
    for (int y = 0; y < outH; ++y) {
        const float pos = (float(y) + 0.5f) / f - 0.5f;
        const int i0 = int(std::floor(pos));
        const float t = pos - float(i0);
        float wgt[4];
        bsplineWeights(t, wgt);
        for (int x = 0; x < outW; ++x) {
            float s = 0.0f;
            for (int k = 0; k < 4; ++k) s += wgt[k] * tmp.at(x, clampIndex(i0 + k - 1, coarse.h));
            out.at(x, y) = s;
        }
    }
    return out;
}

// The full transfer for one chroma channel: fit at donor resolution, upsample a,b, apply to the full-res guide.
// guideCell/targetCell are at the donor cell grid; guideFull is the full-resolution normalised luma.
inline Plane transferChannel(const Plane& guideCell, const Plane& targetCell, const Plane& guideFull, float f, int r,
                             float eps) {
    Plane a, b;
    guidedCoefficients(guideCell, targetCell, r, eps, a, b);
    const Plane aUp = bsplineUpsample(a, f, guideFull.w, guideFull.h);
    const Plane bUp = bsplineUpsample(b, f, guideFull.w, guideFull.h);
    Plane out(guideFull.w, guideFull.h);
    for (std::size_t i = 0; i < out.v.size(); ++i) out.v[i] = aUp.v[i] * guideFull.v[i] + bUp.v[i];
    return out;
}

}  // namespace rawrcam::capture::multiframe::chroma_transfer
