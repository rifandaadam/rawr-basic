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

// Automatic hybrid full-res shutter bounds from the active lens's 35mm-equivalent focal length and OIS availability.
// Returns {lowNoiseLongestShutterNs, fastShutterMaxExposureNs}. Low-noise gets up to 2x the 1/focal handheld time when
// OIS is advertised (capped at the viewfinder shutter ceiling); fast-shutter keeps 1/focal as its slowest speed.
inline std::pair<int64_t, int64_t> autoHybridShutterBoundsNs(double focalEquivalentMm, bool oisSupported,
                                                             int64_t exposureMinNs, int64_t exposureMaxNs) {
    const int64_t minT = std::max<int64_t>(1, exposureMinNs);
    const int64_t maxT = std::max<int64_t>(minT, exposureMaxNs);
    const double focal = focalEquivalentMm >= 1.0 ? focalEquivalentMm : 28.0;
    const auto toNs = [&](double seconds, int64_t ceiling) {
        const int64_t cap = std::max<int64_t>(minT, std::min<int64_t>(maxT, ceiling));
        return int64_t(std::clamp<double>(std::llround(seconds * 1.0e9), double(minT), double(cap)));
    };
    const int64_t lowNoise = toNs((oisSupported ? 2.0 : 1.0) / focal, kViewfinderShutterMaxNs);
    const int64_t fast = toNs(1.0 / focal, maxT);
    return {lowNoise, fast};
}

// Fast-shutter still pair: keep the target EV. The fast-shutter bound (1/focal) is a soft floor on shutter speed:
// while ISO can still rise, the shutter stays at or faster than the bound; once ISO reaches its max and the target EV
// is still short, the shutter is allowed to run slower (up to the hard exposure max) instead of underexposing.
inline SensorExposurePair fastShutterStillPair(double targetEv, int32_t isoMin, int32_t isoMax,
                                               int64_t exposureMinNs, int64_t exposureMaxNs,
                                               int64_t fastShutterMaxNs) {
    const int32_t minIso = std::max(1, isoMin);
    const int32_t maxIso = std::max(minIso, isoMax);
    const int64_t minT = std::max<int64_t>(1, exposureMinNs);
    const int64_t maxT = std::max<int64_t>(minT, exposureMaxNs);
    const int64_t softMax = std::clamp(fastShutterMaxNs, minT, maxT);
    if (!(targetEv > 0.0) || !std::isfinite(targetEv)) return {minT, minIso};
    // Fastest allowed shutter at the ISO floor; shorter only when the light needs it.
    int64_t exposure = int64_t(std::clamp<double>(std::llround(targetEv / double(minIso)), double(minT),
                                                  double(softMax)));
    if (exposure >= softMax) {
        // The bound is reached: raise ISO to hold the target EV at the bound.
        const double needed = std::ceil(targetEv / double(softMax) - 1e-9);
        const int32_t iso = int32_t(std::clamp<double>(needed, double(minIso), double(maxIso)));
        exposure = int64_t(std::clamp<double>(std::llround(targetEv / double(iso)), double(minT), double(maxT)));
    }
    const int32_t iso = int32_t(std::clamp<double>(std::llround(targetEv / double(exposure)), double(minIso),
                                                   double(maxIso)));
    return {exposure, iso};
}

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
