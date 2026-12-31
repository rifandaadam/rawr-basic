#pragma once

// Luma-preserving chroma fit: move a pixel's luma from Y to newY while keeping its chroma direction (colour
// differences to luma), scaling the whole chroma vector only as much as needed to keep every channel >= 0.
// The three shaders (luma_demosaic_swap, luma_denoise_commit, chroma_transfer_unwhiten) and
// chroma_transfer_apply mirror this formula. It replaces a per-channel max(rgb, 0) clamp, which in dark pixels
// clipped R/B to 0 while G stayed positive (a green dot with the wrong hue).

#include <cmath>

namespace rawrcam::capture::multiframe {

struct Rgb {
    float r = 0.0f, g = 0.0f, b = 0.0f;
};

inline float luma(const Rgb& c) { return 0.299f * c.r + 0.587f * c.g + 0.114f * c.b; }

// Input c has luma Y (or its own luma, passed explicitly as sourceY); output has luma newY and c's chroma
// direction, scaled by fit = clamp(newY / deficit, 0, 1) where deficit is the most negative chroma component.
inline Rgb fitChroma(const Rgb& c, float sourceY, float newY) {
    newY = newY > 0.0f ? newY : 0.0f;
    const float cr = c.r - sourceY, cg = c.g - sourceY, cb = c.b - sourceY;
    const float deficit = std::fmax(-cr, std::fmax(-cg, -cb));
    const float fit = deficit > 1e-6f ? std::fmin(std::fmax(newY / deficit, 0.0f), 1.0f) : 1.0f;
    return Rgb{newY + fit * cr, newY + fit * cg, newY + fit * cb};
}

}  // namespace rawrcam::capture::multiframe
