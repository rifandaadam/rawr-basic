#pragma once

#include <cmath>

namespace rawrcam::capture::multiframe {

// Strength of the detail fit (HybridDetailGpu::Params::fitLambda). The injection no longer scales a high-pass with a
// gain: it solves (1 - lambda) z + lambda * G z = b for the detail field z, where b is the measured full-res/merged
// residual (hybrid_detail_solve.comp). lambda in [0,1) says how far the fit sharpens: 0 passes the residual through,
// larger values emphasise its high frequencies, and nothing is multiplied by an arbitrary constant.
inline constexpr float kHybridDetailDefaultLambda = 0.5f;
// Accepted range. 0 keeps the residual exactly; 0.95 is the most the solve can add before it starts to ring.
inline constexpr float kHybridDetailMinLambda = 0.0f;
inline constexpr float kHybridDetailMaxLambda = 0.95f;

// Which outputs the hybrid detail stage produces: the 50 MP base DNG, the
// 50 MP detail-injected merged DNG and the 50 MP JPEG. The injection itself only
// runs for a burst that actually kept its full-size base (a hybrid burst) and
// merges whole. A strip merge (a frame too large for one arena, e.g. vivo
// 200 MP) never injects: its merged CFA exists only on the host as stitched
// strips, and it keeps the 12.5 MP/50 MP strip pipeline untouched.
struct HybridDetailPlan {
    bool inject = false;
    float lambda = kHybridDetailDefaultLambda;
};

inline float sanitizeHybridDetailLambda(float lambda) noexcept {
    return (std::isfinite(lambda) && lambda >= kHybridDetailMinLambda && lambda <= kHybridDetailMaxLambda)
               ? lambda
               : kHybridDetailDefaultLambda;
}

inline HybridDetailPlan planHybridDetail(bool hybridSupport, bool hasBasePacked, bool enabled, bool stripMerge,
                                         float lambda) noexcept {
    HybridDetailPlan plan{};
    plan.lambda = sanitizeHybridDetailLambda(lambda);
    plan.inject = hybridSupport && hasBasePacked && enabled && !stripMerge;
    return plan;
}

}  // namespace rawrcam::capture::multiframe
