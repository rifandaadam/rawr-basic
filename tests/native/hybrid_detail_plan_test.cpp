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
    check(!planHybridDetail(false, true, true, false, 0.5f).inject, "non-hybrid burst must not inject");
    check(!planHybridDetail(true, false, true, false, 0.5f).inject, "hybrid without base pixels must not inject");
    check(!planHybridDetail(true, true, false, false, 0.5f).inject, "disabled knob must turn injection off");
    // A strip merge (200 MP next to the 50 MP base) keeps the strip pipeline untouched.
    check(!planHybridDetail(true, true, true, true, 0.5f).inject, "a strip merge must never inject");
    const auto on = planHybridDetail(true, true, true, false, 0.7f);
    check(on.inject, "hybrid with base pixels and knob on must inject");
    check(on.lambda == 0.7f, "requested fit lambda must be kept");

    // Lambda sanitizing: non-finite and out-of-range values fall back to the default.
    check(sanitizeHybridDetailLambda(std::numeric_limits<float>::quiet_NaN()) == kHybridDetailDefaultLambda,
          "NaN lambda must fall back to the default");
    check(sanitizeHybridDetailLambda(-1.0f) == kHybridDetailDefaultLambda, "negative lambda must fall back");
    check(sanitizeHybridDetailLambda(kHybridDetailMaxLambda + 1.0f) == kHybridDetailDefaultLambda,
          "lambda above the range must fall back");
    check(sanitizeHybridDetailLambda(0.0f) == 0.0f, "zero lambda is a valid A/B value");
    check(planHybridDetail(true, true, true, false, std::numeric_limits<float>::infinity()).lambda ==
              kHybridDetailDefaultLambda,
          "infinite lambda must resolve to the default");

    if (failures == 0) std::printf("hybrid_detail_plan_test: ok\n");
    return failures == 0 ? 0 : 1;
}
