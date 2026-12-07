#include "capture/multiframe/hybrid_detail/HybridDetailPlan.h"

#include <cmath>
#include <cstdio>
#include <limits>

namespace {

int failures = 0;

void check(bool condition, const char* message) {
    if (!condition) {
        std::printf("FAIL: %s\n", message);
        ++failures;
    }
}

}  // namespace

int main() {
    using namespace rawrcam::capture::multiframe;

    // Only a burst that kept its full-size base gets the injection.
    check(!planHybridDetail(false, true, true, false, 1.0f).inject, "non-hybrid burst must not inject");
    check(!planHybridDetail(true, false, true, false, 1.0f).inject, "hybrid without base pixels must not inject");
    check(!planHybridDetail(true, true, false, false, 1.0f).inject, "disabled knob must turn injection off");
    // A strip merge (200 MP next to the 50 MP base) keeps the strip pipeline untouched.
    check(!planHybridDetail(true, true, true, true, 1.0f).inject, "a strip merge must never inject");
    const auto on = planHybridDetail(true, true, true, false, 1.5f);
    check(on.inject, "hybrid with base pixels and knob on must inject");
    check(on.gain == 1.5f, "requested gain must be kept");

    // Gain sanitizing: non-finite and out-of-range values fall back to the default.
    check(sanitizeHybridDetailGain(std::numeric_limits<float>::quiet_NaN()) == kHybridDetailDefaultGain,
          "NaN gain must fall back to the default");
    check(sanitizeHybridDetailGain(-1.0f) == kHybridDetailDefaultGain, "negative gain must fall back");
    check(sanitizeHybridDetailGain(kHybridDetailMaxGain + 1.0f) == kHybridDetailDefaultGain,
          "gain above the range must fall back");
    check(sanitizeHybridDetailGain(0.0f) == 0.0f, "zero gain is a valid A/B value");
    check(planHybridDetail(true, true, true, false, std::numeric_limits<float>::infinity()).gain ==
              kHybridDetailDefaultGain,
          "infinite gain must resolve to the default");

    if (failures == 0) std::printf("hybrid_detail_plan_test: ok\n");
    return failures == 0 ? 0 : 1;
}
