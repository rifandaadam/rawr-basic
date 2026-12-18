#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>

#include "camera/CameraControlTypes.h"

namespace rawrcam::camera {

// Longest shutter the repeating (viewfinder) request runs. Longer M and rawr S
// shutters run only as a one-shot capture when the shutter is pressed; the
// viewfinder holds this and raises ISO for the difference (render gain covers
// whatever ISO cannot), so it previews the capture's brightness.
inline constexpr int64_t kViewfinderShutterMaxNs = 200'000'000;  // 1/5 s

struct SensorExposurePair {
    int64_t exposureTimeNs = 0;
    int32_t sensitivity = 0;
};

// M's repeating-request pair for the requested (capture) pair.
inline SensorExposurePair viewfinderManualPair(const CameraControlState& s) {
    SensorExposurePair pair{s.requestedExposureTimeNs, s.requestedSensitivity};
    if (pair.exposureTimeNs <= kViewfinderShutterMaxNs) return pair;
    const auto& caps = s.capabilities;
    const double boosted = double(pair.sensitivity) * double(pair.exposureTimeNs) / double(kViewfinderShutterMaxNs);
    const int32_t sensitivityMax = caps.viewfinderSensitivityMax > 0 ? caps.viewfinderSensitivityMax
                                                                     : caps.sensitivityMax;
    pair.sensitivity = int32_t(std::clamp<double>(std::llround(boosted), std::max(1, caps.sensitivityMin),
                                                  std::max(caps.sensitivityMin, sensitivityMax)));
    pair.exposureTimeNs = kViewfinderShutterMaxNs;
    return pair;
}

// True when the requested shutter is longer than the viewfinder runs: a
// capture needs its own one-shot exposure.
inline bool deferredLongExposure(int64_t exposureTimeNs) { return exposureTimeNs > kViewfinderShutterMaxNs; }

// Low-noise still pair: keep the target EV, start at the noise-safe ISO floor, extend the shutter up to the preferred
// still shutter ceiling, and raise ISO only as much as needed to fit that ceiling (then the full-res exposure max).
inline SensorExposurePair lowNoiseStillPair(double targetEv, int32_t isoFloor, int32_t isoMax,
                                            int64_t exposureMinNs, int64_t exposureMaxNs,
                                            int64_t preferredShutterMaxNs) {
    const int32_t minIso = std::max(1, isoFloor);
    const int32_t maxIso = std::max(minIso, isoMax);
    const int64_t minT = std::max<int64_t>(1, exposureMinNs);
    const int64_t maxT = std::max<int64_t>(minT, exposureMaxNs);
    const int64_t softMax = std::clamp(preferredShutterMaxNs, minT, maxT);
    if (!(targetEv > 0.0) || !std::isfinite(targetEv)) return {minT, minIso};
    int32_t iso = minIso;
    int64_t exposure = int64_t(std::llround(targetEv / double(iso)));
    if (exposure > softMax) {
        const double needed = std::ceil(targetEv / double(softMax) - 1e-9);
        iso = int32_t(std::clamp<double>(needed, double(minIso), double(maxIso)));
        exposure = int64_t(std::llround(targetEv / double(iso)));
    }
    exposure = std::clamp<int64_t>(exposure, minT, maxT);
    return {exposure, iso};
}

}  // namespace rawrcam::camera
