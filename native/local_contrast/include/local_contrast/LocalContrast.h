#pragma once

#include <vulkan/vulkan.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <memory>

#include "rawr/vk/GpuContext.h"

// Local contrast after vkdt's contrast module (src/pipe/modules/contrast,
// hanatos/vkdt): a self-guided Weighted Guided Image Filter
// (Li, Zheng, Zhu, Xu, Bi, IEEE TIP 2014, Eqn 5/9) extracts a coarse luminance,
// and the difference (the detail) is added back with a threshold, sharpening
// texture while leaving edges alone.
//   l0 = luminance(rgb)
//   l1 = WGIF(I = l0, p = l0), weight Gamma from the local variance
//   d  = l0 - l1
//   lum = l1 + sign(d) * detail * max(0, |d| - thrs)
//   rgb *= clamp(lum / max(l0, 0.01), 0, 4)
// detail 1 (vkdt's default) is the identity at thrs 0; below 1 smooths, above 1
// adds local contrast; 0 leaves only the coarse luma.
// Runs on the scene-linear image before the tone curve (like the exposure
// fusion), so it is neutral to the Grade sliders and applies under every
// render profile.
namespace rawr::local_contrast {

struct ImageRef {
    VkImage image = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;  // RGBA16F, GENERAL layout, storage usage
};

// vkdt's contrast parameters. radius is a fraction of the image width.
// edges is the WGIF regularisation lambda (the guided-filter epsilon): the
// effective regularisation is eps^2 / Gamma, with Gamma the edge-aware weight.
struct Params {
    float radius = 0.02f;  // WGIF radius, fraction of width
    float edges = 0.03f;   // WGIF lambda / edge threshold
    float detail = 1.0f;   // vkdt detail: 1 = identity (at thrs 0), below 1 smooths, above 1 adds
    float thrs = 0.0f;     // detail threshold
};

inline constexpr float kMinRadius = 0.001f, kMaxRadius = 0.1f;
inline constexpr float kMinEdges = 0.001f, kMaxEdges = 10.0f;
inline constexpr float kMinDetail = 0.0f, kMaxDetail = 5.0f;
inline constexpr float kMinThrs = 0.0f, kMaxThrs = 0.01f;

// Active when the effect is not the identity: detail 1 with thrs 0 is the identity.
inline bool active(const Params& p) noexcept {
    return std::isfinite(p.detail) && (p.detail != 1.0f || (std::isfinite(p.thrs) && p.thrs > 0.0f));
}

inline bool validParams(const Params& p) noexcept {
    return std::isfinite(p.radius) && p.radius >= kMinRadius && p.radius <= kMaxRadius &&
           std::isfinite(p.edges) && p.edges >= kMinEdges && p.edges <= kMaxEdges &&
           std::isfinite(p.detail) && p.detail >= kMinDetail && p.detail <= kMaxDetail &&
           std::isfinite(p.thrs) && p.thrs >= kMinThrs && p.thrs <= kMaxThrs;
}

struct LocalContrastRecordInfo {
    VkCommandBuffer commandBuffer = VK_NULL_HANDLE;
    std::uint32_t width = 0, height = 0;
    ImageRef measure;                        // the image to analyse (also target 0 when in place)
    std::array<ImageRef, 2> targets{};       // distinct images; both receive the same multiplier
    std::uint32_t targetCount = 1;
    std::array<float, 9> cameraToWorking{1, 0, 0, 0, 1, 0, 0, 0, 1};  // camera RGB -> AP1, column-major
    Params params;
    std::uint32_t slot = 0;
};

class LocalContrastProcessor final {
   public:
    static constexpr std::uint32_t kMaxSlots = 4;
    LocalContrastProcessor(const rawr::vk::GpuContext& gpu, std::uint32_t slots = 1);
    ~LocalContrastProcessor();
    LocalContrastProcessor(const LocalContrastProcessor&) = delete;
    LocalContrastProcessor& operator=(const LocalContrastProcessor&) = delete;

    // Records the guided-filter passes and the detail combine into
    // info.commandBuffer. Reads `measure` (via a sampler and target 0) and
    // multiplies every target in place. Ends with a compute write ->
    // compute/transfer read barrier on every target. Returns false (records
    // nothing) for invalid input.
    bool record(const LocalContrastRecordInfo& info);

   private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace rawr::local_contrast
