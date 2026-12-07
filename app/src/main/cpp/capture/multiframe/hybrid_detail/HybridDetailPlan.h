#pragma once

#include <cmath>

namespace rawrcam::capture::multiframe {

// Detail gain applied by HybridDetailGpu (HybridDetailGpu::Params::detailGain).
// Calibrated offline on 17U captures (tools/hybrid_detail_prototype.py): the
// injected 50 MP high-pass is added at unit amplitude in the prototype, so this
// is the extra strength the alpha map was tuned for before shipping.
inline constexpr float kHybridDetailDefaultGain = 1.5f;
// Accepted gain range. A gain of 0 keeps the merge's own (soft) high
// frequencies; above 4 the base's single-frame noise dominates the merge.
inline constexpr float kHybridDetailMinGain = 0.0f;
inline constexpr float kHybridDetailMaxGain = 4.0f;

// Which outputs the hybrid detail stage produces: the 50 MP base DNG, the
// 50 MP detail-injected merged DNG and the 50 MP JPEG. The injection itself only
// runs for a burst that actually kept its full-size base (a hybrid burst) and
// merges whole. A strip merge (a frame too large for one arena, e.g. vivo
// 200 MP) never injects: its merged CFA exists only on the host as stitched
// strips, and it keeps the 12.5 MP/50 MP strip pipeline untouched.
struct HybridDetailPlan {
    bool inject = false;
    float gain = kHybridDetailDefaultGain;
};

inline float sanitizeHybridDetailGain(float gain) noexcept {
    return (std::isfinite(gain) && gain >= kHybridDetailMinGain && gain <= kHybridDetailMaxGain)
               ? gain
               : kHybridDetailDefaultGain;
}

inline HybridDetailPlan planHybridDetail(bool hybridSupport, bool hasBasePacked, bool enabled, bool stripMerge,
                                         float gain) noexcept {
    HybridDetailPlan plan{};
    plan.gain = sanitizeHybridDetailGain(gain);
    plan.inject = hybridSupport && hasBasePacked && enabled && !stripMerge;
    return plan;
}

}  // namespace rawrcam::capture::multiframe
