#pragma once

#include <vulkan/vulkan.h>

#include <array>
#include <cstdint>
#include <memory>

#include "rawr/vk/GpuContext.h"

// Adaptive scene-key tone curve (tonemap/AdaptiveTone.h) applied in place on a
// scene-linear image BEFORE the local exposure fusion. The curve anchors are
// measured from the scene histogram (AutoKeyExposure.h), so it has to run on the
// image the meter saw, before any regional tone mapping moves the luminance.
// Same gain the tonemap shader (adaptive_tone.glsl) used to apply post-fusion:
//   work = cameraToWorking * rgb
//   baselineY = luma(work) * exp2(aePostGainEV)
//   rgb *= rawrAdaptiveToneGain(baselineY, params)
namespace rawr::adaptive_tone {

struct ImageRef {
    VkImage image = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;  // RGBA16F, GENERAL layout, storage usage
};

struct RecordInfo {
    VkCommandBuffer commandBuffer = VK_NULL_HANDLE;
    std::uint32_t width = 0, height = 0;
    std::array<ImageRef, 2> targets{};  // distinct images, applied in place
    std::uint32_t targetCount = 1;
    std::array<float, 9> cameraToWorking{1, 0, 0, 0, 1, 0, 0, 0, 1};  // column-major
    float aePostGain = 1.0f;                                          // linear AE post-gain
    float liftEv = 0.0f, keyEv = -4.0f, highlightEv = 0.0f;           // AdaptiveToneParams
    std::uint32_t slot = 0;
};

// Identity (liftEv <= 0) records nothing.
class AdaptiveToneProcessor final {
   public:
    static constexpr std::uint32_t kMaxSlots = 4;
    AdaptiveToneProcessor(const rawr::vk::GpuContext& gpu, std::uint32_t slots = 1);
    ~AdaptiveToneProcessor();
    AdaptiveToneProcessor(const AdaptiveToneProcessor&) = delete;
    AdaptiveToneProcessor& operator=(const AdaptiveToneProcessor&) = delete;

    // Returns false (records nothing) for invalid input or the identity curve.
    bool record(const RecordInfo& info);

   private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace rawr::adaptive_tone
