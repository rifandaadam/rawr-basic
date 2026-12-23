#pragma once

#include <vulkan/vulkan.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <memory>

#include "rawr/vk/GpuContext.h"

// Dehaze after vkdt's dehaze module (hanatos/vkdt, src/pipe/modules/dehaze,
// following He, Sun & Tang "Single image haze removal using dark channel
// prior", CVPR 2009), with the transmission map smoothed by the two-input
// Weighted Guided Image Filter (Li et al., IEEE TIP 2014):
//   A      = max(haze, 1e-3)                          airlight colour
//   dark   = local min of min_c(rgb_c / A_c)          dark channel
//   t      = clamp(1 - strength * dark, t0, 1)        raw transmission
//   t'     = WGIF(guide = luma, target = t)           smooth, edge-aware transmission
//   rgb'   = (rgb - A) / max(t', t0) + A              remove the haze veil
// Runs scene-linear, before the local fusion; LOG stays scene-referred.
namespace rawr::dehaze {

struct ImageRef {
    VkImage image = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;  // RGBA16F, GENERAL layout, storage usage
};

struct Params {
    float radius = 0.02f;   // WGIF radius, fraction of the image width
    float edges = 0.03f;    // WGIF lambda (regularisation) / edge threshold
    float strength = 0.0f;  // dehaze strength 0..1 (0 = off)
    float t0 = 0.1f;        // minimum transmission (numeric floor)
    std::array<float, 3> haze{{1.0f, 1.0f, 1.0f}};  // airlight colour
};

inline constexpr float kMinRadius = 0.001f, kMaxRadius = 0.1f;
inline constexpr float kMinEdges = 0.001f, kMaxEdges = 10.0f;
inline constexpr float kMinStrength = 0.0f, kMaxStrength = 1.0f;
inline constexpr float kMinT0 = 0.01f, kMaxT0 = 1.0f;

// strength 0 leaves the image untouched (off).
inline bool active(const Params& p) noexcept { return std::isfinite(p.strength) && p.strength > 0.0f; }

inline bool validParams(const Params& p) noexcept {
    return std::isfinite(p.radius) && p.radius >= kMinRadius && p.radius <= kMaxRadius &&
           std::isfinite(p.edges) && p.edges >= kMinEdges && p.edges <= kMaxEdges &&
           std::isfinite(p.strength) && p.strength >= kMinStrength && p.strength <= kMaxStrength &&
           std::isfinite(p.t0) && p.t0 >= kMinT0 && p.t0 <= kMaxT0 &&
           std::isfinite(p.haze[0]) && std::isfinite(p.haze[1]) && std::isfinite(p.haze[2]) &&
           p.haze[0] >= 0.0f && p.haze[1] >= 0.0f && p.haze[2] >= 0.0f;
}

struct DehazeRecordInfo {
    VkCommandBuffer commandBuffer = VK_NULL_HANDLE;
    std::uint32_t width = 0, height = 0;
    ImageRef measure;                        // the image to analyse (also target 0 when in place)
    std::array<ImageRef, 2> targets{};       // distinct images, both receive the same result
    std::uint32_t targetCount = 1;
    Params params;
    std::uint32_t slot = 0;
};

class DehazeProcessor final {
   public:
    static constexpr std::uint32_t kMaxSlots = 4;
    DehazeProcessor(const rawr::vk::GpuContext& gpu, std::uint32_t slots = 1);
    ~DehazeProcessor();
    DehazeProcessor(const DehazeProcessor&) = delete;
    DehazeProcessor& operator=(const DehazeProcessor&) = delete;

    // Records the dehaze passes into info.commandBuffer: dark channel ->
    // transmission -> two-input WGIF -> apply (in place on every target).
    // Returns false (records nothing) for invalid input or strength 0.
    bool record(const DehazeRecordInfo& info);

   private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace rawr::dehaze
