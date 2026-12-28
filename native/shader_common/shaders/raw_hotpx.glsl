// Raw hot-pixel suppression for Bayer CFAs, adapted from vkdt's hotpx module
// after PR #329 (outliers against the noise profile, trimmed block statistics,
// cross-colour neighbor confirmation). Host reference mirror:
// native/raw_hotpx/src/HotPixelCpu.cpp (same math; parity test in
// tests/native/hotpx_vulkan_test.cpp).
//
// The includer must define, before including this file:
//   RAWR_HOTPX_TILE(y, x)  accessor for a tile of normalized sensor values
//                          (black subtracted, range normalized, 0..1), in
//                          tile-local photosite coordinates; out-of-image
//                          photosites are -1e30.
//   RAWR_HOTPX_CFA        the CFA pattern code (0 RGGB, 1 GRBG, 2 GBRG, 3 BGGR)
//
// Bayer block geometry: one block is one 2x2 CFA cell aligned to even
// coordinates. Statistics of a photosite are collected over the 3x3 blocks
// around its own block (6x6 photosites starting 2 before the block); the
// cross-colour check looks at the 5x5 photosites around it.

#ifndef RAWR_SHADER_COMMON_RAW_HOTPX_GLSL
#define RAWR_SHADER_COMMON_RAW_HOTPX_GLSL
#include "cfa_common.glsl"

const float kRawrHotPxSpill = 0.25;

struct RawHotPxSettings {
    float noise;         // flat noise (normalized range) when no profile is valid
    float sigma;         // outlier threshold, in noise deviations
    float raised;        // neighbour raised threshold, in noise deviations
    float profileValid;  // > 0.5: profileA/profileB are the per-class noise model
    vec3 profileA;       // variance slope per colour class (R, G, B)
    vec3 profileB;       // variance offset per colour class (R, G, B)
};

// Normal order statistics (cf. Blom 1958), simulated for n = 3..50 samples of
// unit noise without the brightest two and fit in n to about 1% (vkdt hotpx).
float rawrHotPxTrimBias(float n) { return (0.7865 * log(n) + 1.1702) / (n + 0.6072); }
float rawrHotPxTrimSpread(float n) { return 0.9629 - 3.0889 / (n - 1.6959) + 11.8819 / (n * n); }
float rawrHotPxTrimScale(float n) { return 1.0 + 0.4623 / (n - 1.1167); }

// Noise standard deviation at the normalized level.
float rawrHotPxNoise(RawHotPxSettings s, int c, float level) {
    if (s.profileValid > 0.5) {
        // profileA is the variance slope (S/range), profileB the offset: variance = b + a * level.
        const float a = c == 0 ? s.profileA.x : c == 1 ? s.profileA.y : s.profileA.z;
        const float b = c == 0 ? s.profileB.x : c == 1 ? s.profileB.y : s.profileB.z;
        return sqrt(max(0.0, b + a * max(level, 0.0)));
    }
    return s.noise;
}

// How far above its colour background a photosite must stand to be an outlier.
float rawrHotPxThreshold(RawHotPxSettings s, int c, float level, float spread) {
    return s.sigma * max(rawrHotPxNoise(s, c, level), spread);
}

// Mean and deviation of n >= 3 samples, estimated without the brightest two
// (so adjacent hot photosites still stand out), corrected for leaving them out.
vec2 rawrHotPxBackground(RawHotPxSettings s, int c, float sum, float sum2, float top1, float top2, float n) {
    const float mean = (sum - (top1 + top2)) / (n - 2.0);
    const float spread =
        n > 3.0 ? sqrt(max(0.0, (sum2 - (top1 * top1 + top2 * top2)) / (n - 2.0) - mean * mean)) /
                      rawrHotPxTrimSpread(n)
                : 0.0;
    return vec2(mean + rawrHotPxTrimBias(n) * max(rawrHotPxNoise(s, c, mean), spread), spread);
}

// Colour class of a site: 0 red, 1 green (both CFA greens), 2 blue.
int rawrHotPxClass(int cfa, int dx, int dy) {
    const int c = rawrCfaChannelAt(uint(cfa), ivec2(dx, dy));
    return c == 0 ? 0 : (c == 3 ? 2 : 1);
}

// A sample u of one colour: count, sums, the brightest three.
void rawrHotPxAdd(float u, inout float n, inout float sum, inout float sum2, inout float t1, inout float t2,
                  inout float t3) {
    n += u >= 0.0 ? 1.0 : 0.0;
    const float x = max(u, 0.0);
    sum += x;
    sum2 += x * x;
    t3 = max(t3, min(t2, u));
    t2 = max(t2, min(t1, u));
    t1 = max(t1, u);
}

// Processes the 2x2 block whose top-left tile photosite is t0 = (bx, by) (even
// in both axes). outValues returns the repaired normalized values in site
// order (0,0), (1,0), (0,1), (1,1); bit (ly*2+lx) of the return value is set
// where a pixel was replaced.
int rawrHotPxBlock(RawHotPxSettings s, int cfa, ivec2 t0, out float outValues[4]) {
    float n[3];
    float sum[3];
    float sum2[3];
    float t1[3];
    float t2[3];
    float t3[3];
    float t4[3];
    float lo[3];
    for (int c = 0; c < 3; ++c) {
        n[c] = 0.0;
        sum[c] = 0.0;
        sum2[c] = 0.0;
        t1[c] = -1.0;
        t2[c] = -1.0;
        t3[c] = -1.0;
        t4[c] = -1.0;
        lo[c] = 1e30;
    }
    for (int dy = -2; dy <= 3; ++dy)
        for (int dx = -2; dx <= 3; ++dx) {
            const float u = RAWR_HOTPX_TILE(t0.y + dy, t0.x + dx);
            const int c = rawrHotPxClass(cfa, dx, dy);
            lo[c] = min(lo[c], abs(u));
            t4[c] = max(t4[c], min(t3[c], u));
            rawrHotPxAdd(u, n[c], sum[c], sum2[c], t1[c], t2[c], t3[c]);
        }

    bool hot[4] = bool[4](false, false, false, false);
    float bgMean[4] = float[4](0.0, 0.0, 0.0, 0.0);
    int cls[4] = int[4](0, 0, 0, 0);
    float val[4] = float[4](0.0, 0.0, 0.0, 0.0);
    bool any = false;
    for (int i = 0; i < 4; ++i) {
        const int lx = i & 1, ly = i >> 1;
        const float v = RAWR_HOTPX_TILE(t0.y + ly, t0.x + lx);
        val[i] = v;
        outValues[i] = v;
        const int c = rawrHotPxClass(cfa, lx, ly);
        cls[i] = c;
        if (v < 0.0) continue;
        // the own colour without v: the brightest three of the four
        const float nv = n[c] - 1.0;
        const float a = v >= t1[c] ? t2[c] : t1[c];
        const float b = v >= t2[c] ? t3[c] : t2[c];
        const float d = v >= t3[c] ? t4[c] : t3[c];
        // three of the own colour within the noise of v are something real and
        // keep it. The threshold is at least the noise at the darkest (less a
        // margin for rounding); image corners can have too few samples.
        if (nv >= 3.0 && d < v - 0.99 * rawrHotPxThreshold(s, c, lo[c], 0.0)) {
            const vec2 bg = rawrHotPxBackground(s, c, sum[c] - v, sum2[c] - v * v, a, b, nv);
            if (v - bg.x > rawrHotPxTrimScale(nv) * rawrHotPxThreshold(s, c, bg.x, bg.y)) {
                hot[i] = true;
                bgMean[i] = bg.x;
                any = true;
            }
        }
    }
    if (!any) return 0;

    // Keep an outlier if two or more photosites around it are raised too, one
    // of another colour: a real light reaches the other colours through the
    // lens, a defect does not. All colours at once: count, sums, brightest 3.
    float nn[3];
    float ss[3];
    float s2[3];
    float u1[3];
    float u2[3];
    float u3[3];
    for (int c = 0; c < 3; ++c) {
        nn[c] = 0.0;
        ss[c] = 0.0;
        s2[c] = 0.0;
        u1[c] = -1.0;
        u2[c] = -1.0;
        u3[c] = -1.0;
    }
    for (int dy = -2; dy <= 3; ++dy)
        for (int dx = -2; dx <= 3; ++dx) {
            const float u = RAWR_HOTPX_TILE(t0.y + dy, t0.x + dx);
            const int c = rawrHotPxClass(cfa, dx, dy);
            rawrHotPxAdd(u, nn[c], ss[c], s2[c], u1[c], u2[c], u3[c]);
        }

    int replaced = 0;
    for (int i = 0; i < 4; ++i) {
        if (!hot[i]) continue;
        const int lx = i & 1, ly = i >> 1;
        const int m = cls[i];
        const float v = val[i];
        float lim[3];
        for (int k = 0; k < 3; ++k) {
            const float nk = nn[k] - (k == m ? 1.0 : 0.0);
            lim[k] = 1e30;
            if (nk >= 3.0) {
                const float sk = ss[k] - (k == m ? v : 0.0);
                const float s2k = s2[k] - (k == m ? v * v : 0.0);
                const float ak = (k == m) ? (v >= u1[k] ? u2[k] : u1[k]) : u1[k];
                const float bk = (k == m) ? (v >= u2[k] ? u3[k] : u2[k]) : u2[k];
                const vec2 tk = rawrHotPxBackground(s, k, sk, s2k, ak, bk, nk);
                lim[k] = tk.x + max(max(s.raised * rawrHotPxNoise(s, k, tk.x), 1.5 * tk.y), kRawrHotPxSpill * (v - bgMean[i]));
            }
        }
        int up[3] = int[3](0, 0, 0);
        for (int dy = -2; dy <= 2; ++dy)
            for (int dx = -2; dx <= 2; ++dx) {
                if (dx == 0 && dy == 0) continue;
                const float u = RAWR_HOTPX_TILE(t0.y + ly + dy, t0.x + lx + dx);
                const int c = rawrHotPxClass(cfa, lx + dx, ly + dy);
                if (u >= 0.0 && u > lim[c]) up[c] = min(up[c] + 1, 2);
            }
        const int raisedCount = up[0] + up[1] + up[2];
        const int own = up[m];
        if (raisedCount < 2 || raisedCount == own) {
            outValues[i] = bgMean[i];
            replaced |= 1 << i;
        }
    }
    return replaced;
}

#endif  // RAWR_SHADER_COMMON_RAW_HOTPX_GLSL
