// Shared declarations for the 50 MP hybrid detail injection.
// The including shader supplies #version and the include-directive extension.
//
// Geometry: the 12.5 MP merge is the 50 MP base binned 2x in each axis, so a
// merged pixel maps to a 2x2 base block and a merged 2x2 cell to a 4x4 base
// block. The prototype differences merged luma against the base at that cell
// grid (3.1 MP at 50 MP), which is what motionA/motionB hold.
//
// The merge output is NOT RGB: hdrp_finalize.comp writes the site's own
// normalized CFA value into every channel (vec4(v, v, v, 1)). Per-channel
// values and merged luma are therefore rebuilt here from 2x2 merged cells.
//
// Binding order is fixed by HybridDetailGpu::bindDescriptors().
layout(local_size_x = 16, local_size_y = 16) in;

layout(binding = 0, rgba16f) uniform image2D mergedCfa;  // 12.5 MP merge, normalized CFA (v in all channels)
// The full-size frames, one array layer each: layer 0 is the base (the merge reference), the rest are the other
// full-res frames of the burst. The high-pass is accumulated over all of them, so its noise falls toward the merge's.
layout(binding = 1, r16ui) uniform uimage2DArray baseRaw;
layout(binding = 2, r16f) uniform image2D hpImage;       // full-size base luma high-pass
layout(binding = 3, r16f) uniform image2D motionA;       // cell-grid motion, holds the final blurred map
layout(binding = 4, r16f) uniform image2D motionB;       // cell-grid motion scratch
layout(binding = 5, r16ui) uniform uimage2D outStrip;    // packed CFA output strip
layout(binding = 6, std430) buffer Hist0 { uint hist0[]; };
layout(binding = 7, std430) buffer Hist1 { uint hist1[]; };
// Companion support from the merge: how many frames actually merged in each merge tile (the merge's own (1 - gate) sum).
// Kept out of the push block on purpose: the Adreno driver refuses a compute pipeline whose push block grew past 84
// bytes here (VK_ERROR_UNKNOWN at creation), so the layout stays as it was and this travels separately.
// supportW/H == 0 disables the limiter, which is also what a route that never measured support gets.
layout(binding = 8, std430) readonly buffer Support {
    float support[];
} sup;
layout(binding = 9, std140) uniform SupportInfo {
    uint supportW;
    uint supportH;
    float supportFull;
    // Step limiter, Rexture's kStepBoundRel: |step| <= boundRel * value + 2 * noiseSd.
    float boundRel;
    float noiseSd;
    // Full-res frames in the injection: their count, and 1/count so the accumulated residual is their mean.
    uint frameCount;
    float frameInv;
    // Detail fit (rx_fit.comp): z solves (1 - lambda) z + lambda * G z = b, over-relaxed by omega, diagonal damped by
    // delta. lambda in [0,1): 0 passes the residual through, larger values emphasise its high frequencies. firstPass
    // makes the first Jacobi step start from z = 0.
    float fitLambda;
    float fitOmega;
    float fitDelta;
    uint firstPass;
    // Scale of the full-res luma onto the merged image's exposure, so the residual b is scene detail and not an exposure
    // offset. 1 when the merge base and the full-res frames share exposure (the full-res base is merged); when the merge
    // base is a DCG frame they differ.
    float residualGain;
    // Gain that puts the merged image into the full-res base's normalized units (1 when the base is the merge reference).
    float mergedGain;
    float _pad0;
    float _pad1;
    float _pad2;
} supInfo;

// Must match HybridDetailGpu.cpp's Push exactly. All members are scalars or
// scalar arrays, so std430 packs them without padding:
//   9 uints + black[4] + 8 floats = 36 + 16 + 32 = 84 bytes. This block must not grow: the Adreno driver refuses to
//   create the compute pipeline (VK_ERROR_UNKNOWN) once it passes 84 bytes here, so new per-run values go to the
//   SupportInfo uniform block instead.
layout(push_constant) uniform P {
    uint baseW;
    uint baseH;
    uint mergedW;
    uint mergedH;
    uint cfa;
    uint stripY0;
    uint stripRows;
    uint mode;
    uint flags;
    float black[4];
    float white;
    float codeScale;
    float floorValue;
    float tau;
    float gain;
    float alphaPower;
    float denoiseRange;
    float sigma;
} p;

#include "cfa_common.glsl"

// Log2 span of the hp-variance histogram (1e-12 .. 1e-1).
const float kHpLogMin = -40.0;
const float kHpLogSpan = 40.0;
// 5x5 window the prototype's box_var() uses.
const int kHpVarRadius = 2;

int sitePhase(ivec2 q) { return (q.x & 1) | ((q.y & 1) << 1); }

int siteChannel(ivec2 q) { return rawrCfaChannelAt(p.cfa, q); }

ivec2 clampTo(ivec2 q, ivec2 size) { return clamp(q, ivec2(0), size - ivec2(1)); }

ivec2 baseSize() { return imageSize(baseRaw).xy; }

// Base sample normalized to [0, 1] with the site's own black level, from full-res frame `layer`.
float baseNormalized(int layer, ivec2 q) {
    q = clampTo(q, baseSize());
    const float black = p.black[sitePhase(q)];
    const float range = max(1.0, p.white - black);
    return (float(imageLoad(baseRaw, ivec3(q, layer)).r) - black) / range;
}

// Per-site luma of full-res frame `layer`: the site's own channel is read exactly, the other two from its 2x2 cell.
// Those interpolated terms are smooth, so the high-pass built from this is real luminance detail, not a CFA checkerboard.
float baseLuma(int layer, ivec2 q) {
    const ivec2 cell = q >> 1;
    ivec2 qr, qg1, qg2, qb;
    rawrCfaCellCoordinates(p.cfa, cell, qr, qg1, qg2, qb);
    const float r = baseNormalized(layer, qr);
    const float b = baseNormalized(layer, qb);
    float g;
    if (q == qg1)
        g = baseNormalized(layer, qg1);
    else if (q == qg2)
        g = baseNormalized(layer, qg2);
    else
        g = 0.5 * (baseNormalized(layer, qg1) + baseNormalized(layer, qg2));
    return 0.299 * r + 0.587 * g + 0.114 * b;
}

// 5x5 variance of the high-pass at a full-size coordinate: the prototype's
// box_var(detail, 5). Computed on demand from hpImage so the pass only stores
// one channel.
float hpVariance(ivec2 q, ivec2 size) {
    float mean = 0.0;
    float meanSq = 0.0;
    for (int dy = -kHpVarRadius; dy <= kHpVarRadius; ++dy) {
        for (int dx = -kHpVarRadius; dx <= kHpVarRadius; ++dx) {
            const float v = imageLoad(hpImage, clampTo(q + ivec2(dx, dy), size)).r;
            mean += v;
            meanSq += v * v;
        }
    }
    const float n = float((2 * kHpVarRadius + 1) * (2 * kHpVarRadius + 1));
    mean /= n;
    meanSq /= n;
    return max(meanSq - mean * mean, 0.0);
}

// Merged CFA value of one site (all channels hold the same normalized value), on the full-res base's scale.
float mergedSite(ivec2 m) {
    return imageLoad(mergedCfa, clampTo(m, imageSize(mergedCfa))).r * supInfo.mergedGain;
}

// Frames that merged in the tile covering output pixel q, as a 0..1 share of supportFull. 1 when the merge reported no
// support, so the injection keeps its previous behaviour on routes that do not measure it.
float companionSupportAt(ivec2 q) {
    if (supInfo.supportW == 0u || supInfo.supportH == 0u || supInfo.supportFull <= 0.0) return 1.0;
    // One merge tile is 8 RGBA cells = 16 merged CFA pixels = 32 base CFA pixels, so q >> 5 lands in it. q is on the
    // full-size base grid; the merged grid is half of it and an RGBA cell covers 2x2 of that.
    const int tw = int(supInfo.supportW), th = int(supInfo.supportH);
    const ivec2 tile = max(ivec2(q) >> 5, ivec2(0));
    const int x = min(tile.x, tw - 1), y = min(tile.y, th - 1);
    return clamp(sup.support[y * tw + x] / supInfo.supportFull, 0.0, 1.0);
}

// Channel value (R=0, G=1, B=2) of merged cell `cell` (a 4x4 base block).
// Green averages both green sites, like the prototype's green_planes.
float mergedCellChannel(ivec2 cell, int channel) {
    ivec2 qr, qg1, qg2, qb;
    rawrCfaCellCoordinates(p.cfa, cell, qr, qg1, qg2, qb);
    if (channel == 0) return mergedSite(qr);
    if (channel == 2) return mergedSite(qb);
    return 0.5 * (mergedSite(qg1) + mergedSite(qg2));
}

float mergedCellLuma(ivec2 cell) {
    return 0.299 * mergedCellChannel(cell, 0) + 0.587 * mergedCellChannel(cell, 1) +
           0.114 * mergedCellChannel(cell, 2);
}

// Cell grid of the merge (2x2 merged = 4x4 base) and its size.
ivec2 cellSize() { return imageSize(mergedCfa) >> 1; }

// Bilinear over the merged cell grid from a full-size base coordinate (one
// cell per 4 base pixels): the prototype's plain upsample of merged planes.
vec2 cellUv(ivec2 q) {
    return clamp((vec2(q) + 0.5) * 0.25 - 0.5, vec2(0.0), vec2(cellSize()) - 1.0);
}

float mergedCellChannelAtOutput(ivec2 q, int channel) {
    const vec2 pos = cellUv(q);
    const ivec2 i0 = ivec2(floor(pos));
    const ivec2 i1 = min(i0 + ivec2(1), cellSize() - ivec2(1));
    const vec2 t = pos - vec2(i0);
    const float a = mergedCellChannel(i0, channel);
    const float b = mergedCellChannel(ivec2(i1.x, i0.y), channel);
    const float c = mergedCellChannel(ivec2(i0.x, i1.y), channel);
    const float d = mergedCellChannel(i1, channel);
    return mix(mix(a, b, t.x), mix(c, d, t.x), t.y);
}

// Merged luma at a full-size base coordinate: the guide the detail fit refines toward the full-res frames.
float mergedLumaAtOutput(ivec2 q) {
    return 0.299 * mergedCellChannelAtOutput(q, 0) + 0.587 * mergedCellChannelAtOutput(q, 1) +
           0.114 * mergedCellChannelAtOutput(q, 2);
}

// Blurred |merged - base| at a full-size base coordinate (blur ends in motionA).
float sampleMotionAtOutput(ivec2 q) {
    const vec2 pos = cellUv(q);
    const ivec2 i0 = ivec2(floor(pos));
    const ivec2 i1 = min(i0 + ivec2(1), cellSize() - ivec2(1));
    const vec2 t = pos - vec2(i0);
    const float a = imageLoad(motionA, i0).r;
    const float b = imageLoad(motionA, ivec2(i1.x, i0.y)).r;
    const float c = imageLoad(motionA, ivec2(i0.x, i1.y)).r;
    const float d = imageLoad(motionA, i1).r;
    return mix(mix(a, b, t.x), mix(c, d, t.x), t.y);
}

// PCG hash (Jarzynski & Olano 2020), two independent uniforms per site.
uint pcg(uint v) {
    uint state = v * 747796405u + 2891336453u;
    uint word = ((state >> ((state >> 28u) + 4u)) ^ state) * 277803737u;
    return (word >> 22u) ^ word;
}

float tpdf(ivec2 q) {
    uint h0 = pcg(uint(q.x) + pcg(uint(q.y)));
    uint h1 = pcg(h0);
    return float(h0 >> 8) * (1.0 / 16777216.0) + float(h1 >> 8) * (1.0 / 16777216.0) - 1.0;
}
