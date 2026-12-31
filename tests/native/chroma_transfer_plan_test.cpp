// Pins the chroma-transfer maths (guided filter + B-spline) with synthetic arrays before it runs on a GPU. The shader
// implements the same formulas as ChromaTransferMath.h, so a regression here is a regression there.
#include <cassert>
#include <cmath>
#include <cstdint>
#include <iostream>
#include <vector>

#include "capture/multiframe/chroma_fit/ChromaFitMath.h"
#include "capture/multiframe/chroma_transfer/ChromaTransferMath.h"

using namespace rawrcam::capture::multiframe::chroma_transfer;

namespace {

// Deterministic pseudo-noise so the test does not depend on a RNG.
float noise(int i) {
    uint32_t h = uint32_t(i) * 2654435761u;
    h ^= h >> 15;
    return (float(h & 0xffff) / 65535.0f - 0.5f);
}

void testFlatTargetIsPassedThrough() {
    // Guide has an edge, target is constant: the model must reduce to the target everywhere (a = 0).
    const int full = 64;
    Plane guideFull(full, full);
    for (int y = 0; y < full; ++y)
        for (int x = 0; x < full; ++x) guideFull.at(x, y) = x < full / 2 ? 0.2f : 0.8f;
    const int cells = full / 4;
    Plane guideCell(cells, cells, 0.0f);
    Plane targetCell(cells, cells, 0.5f);
    // Cell guide = mean of its 4x4 block.
    for (int cy = 0; cy < cells; ++cy)
        for (int cx = 0; cx < cells; ++cx) {
            float s = 0.0f;
            for (int dy = 0; dy < 4; ++dy)
                for (int dx = 0; dx < 4; ++dx) s += guideFull.at(cx * 4 + dx, cy * 4 + dy);
            guideCell.at(cx, cy) = s / 16.0f;
        }
    const Plane out = transferChannel(guideCell, targetCell, guideFull, 4.0f, 1, 1e-4f);
    float maxErr = 0.0f;
    for (float v : out.v) maxErr = std::max(maxErr, std::fabs(v - 0.5f));
    assert(maxErr < 1e-3f);
}

void testNoiseIsSmoothed() {
    // Guide flat, target flat plus noise: the output should be far quieter than the input.
    const int full = 64;
    const int cells = full / 4;
    Plane guideFull(full, full, 0.5f);
    Plane guideCell(cells, cells, 0.5f);
    Plane targetCell(cells, cells);
    double sum = 0.0, sumSq = 0.0;
    for (int i = 0; i < cells * cells; ++i) {
        const float v = 0.5f + 0.05f * noise(i);
        targetCell.v[i] = v;
        sum += v;
        sumSq += double(v) * v;
    }
    const double inputStd = std::sqrt(sumSq / (cells * cells) - (sum / (cells * cells)) * (sum / (cells * cells)));
    const Plane out = transferChannel(guideCell, targetCell, guideFull, 4.0f, 1, 1e-4f);
    double oSum = 0.0, oSumSq = 0.0;
    for (float v : out.v) {
        oSum += v;
        oSumSq += double(v) * v;
    }
    const double n = double(out.v.size());
    const double outStd = std::sqrt(oSumSq / n - (oSum / n) * (oSum / n));
    assert(outStd < 0.5 * inputStd);
}

void testEdgeLandsOnTheGuideEdge() {
    // A chroma edge that coincides with the luma edge must stay on it, and stay within the donor's range.
    const int full = 64;
    const float f = 4.0f;
    const int cells = full / 4;
    Plane guideFull(full, full);
    for (int y = 0; y < full; ++y)
        for (int x = 0; x < full; ++x) guideFull.at(x, y) = x < full / 2 ? 0.2f : 0.8f;
    Plane guideCell(cells, cells, 0.0f);
    Plane targetCell(cells, cells);
    for (int cy = 0; cy < cells; ++cy)
        for (int cx = 0; cx < cells; ++cx) {
            float s = 0.0f;
            for (int dy = 0; dy < 4; ++dy)
                for (int dx = 0; dx < 4; ++dx) s += guideFull.at(cx * 4 + dx, cy * 4 + dy);
            guideCell.at(cx, cy) = s / 16.0f;
            targetCell.at(cx, cy) = cx < cells / 2 ? 0.3f : 0.7f;
        }
    const Plane out = transferChannel(guideCell, targetCell, guideFull, f, 1, 1e-4f);
    const int row = full / 2;
    // Far from the edge the two sides keep their values.
    assert(std::fabs(out.at(4, row) - 0.3f) < 0.03f);
    assert(std::fabs(out.at(full - 5, row) - 0.7f) < 0.03f);
    // The crossing stays within a few full-resolution pixels of the guide edge.
    int crossX = -1;
    for (int x = 1; x < full; ++x)
        if (out.at(x - 1, row) < 0.5f && out.at(x, row) >= 0.5f) {
            crossX = x;
            break;
        }
    assert(crossX >= 0 && std::abs(crossX - full / 2) <= 3);
    // No material overshoot (the halo signature of a linear model across an edge).
    for (float v : out.v) assert(v > 0.26f && v < 0.74f);
}

void testBsplineDoesNotOvershoot() {
    // A single isolated spike: a non-negative B-spline cannot go outside [0, spike] and cannot go below 0.
    Plane coarse(8, 8, 0.0f);
    coarse.at(4, 4) = 1.0f;
    const Plane up = bsplineUpsample(coarse, 4.0f, 32, 32);
    for (float v : up.v) {
        assert(v > -1e-6f);
        assert(v < 1.0f + 1e-6f);
    }
}

void testFitChromaKeepsHueInTheDark() {
    using namespace rawrcam::capture::multiframe;
    // A dark pixel with a negative luma move: per-channel max(rgb, 0) would clip R/B to 0 and leave a green dot.
    // The fit keeps the chroma direction and lands every channel >= 0 at the new luma.
    const Rgb c{0.0001415f, 0.00054264f, 0.00024438f};
    const float y = luma(c);
    const float newY = y * 0.5f;
    const Rgb out = fitChroma(c, y, newY);
    assert(out.r >= 0.0f && out.g >= 0.0f && out.b >= 0.0f);
    assert(std::fabs(luma(out) - newY) < 1e-7f);
    // Chroma direction preserved: (R-Y, B-Y) scaled by the same fit.
    const float cr = c.r - y, cb = c.b - y;
    const float orr = out.r - newY, ob = out.b - newY;
    if (std::fabs(cr) > 1e-6f) assert(std::fabs(orr / cr - ob / cb) < 1e-4f);
    // No clamped channel turns pure green: G stays the largest, but R/B are not both 0.
    assert(out.r > 0.0f || out.b > 0.0f);
    // Bright pixel: no deficit, chroma untouched, only luma moves.
    const Rgb bright{0.30f, 0.20f, 0.10f};
    const float by = luma(bright);
    const Rgb bo = fitChroma(bright, by, by + 0.05f);
    assert(std::fabs(bo.r - (bright.r + 0.05f)) < 1e-6f);
    assert(std::fabs(bo.g - (bright.g + 0.05f)) < 1e-6f);
    assert(std::fabs(bo.b - (bright.b + 0.05f)) < 1e-6f);
    // Out of range luma (negative) collapses to black, never a tinted pixel.
    const Rgb zero = fitChroma(c, y, -1.0f);
    assert(zero.r == 0.0f && zero.g == 0.0f && zero.b == 0.0f);
}

}  // namespace

int main() {
    testFlatTargetIsPassedThrough();
    testNoiseIsSmoothed();
    testEdgeLandsOnTheGuideEdge();
    testBsplineDoesNotOvershoot();
    testFitChromaKeepsHueInTheDark();
    std::cout << "chroma_transfer_plan_test passed\n";
    return 0;
}
