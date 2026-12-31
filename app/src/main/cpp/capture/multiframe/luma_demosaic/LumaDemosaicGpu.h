#pragma once

#include <vulkan/vulkan.h>

#include <cstdint>
#include <functional>

namespace rawrcam::capture::multiframe {

// Hybrid Rexture luma from demosaic: the hybrid RGB keeps its chroma (donor transfer) and takes the luma of the
// demosaiced CFA of that same RGB. Demosaic on a CFA projection of a 2-px-checkerboard luma turns the alternation
// into colour differences; keeping the hybrid chroma discards them and only the smoothed luma survives.
class LumaDemosaicGpu final {
   public:
    using Submit = std::function<void(const VkSubmitInfo&, VkFence)>;

    LumaDemosaicGpu() = default;
    ~LumaDemosaicGpu();
    LumaDemosaicGpu(const LumaDemosaicGpu&) = delete;
    LumaDemosaicGpu& operator=(const LumaDemosaicGpu&) = delete;

    void initialize(VkPhysicalDevice physical, VkDevice device, std::uint32_t queueFamily, Submit submit);
    // rgbImage/rgbView: hybrid RGBA16F in GENERAL, modified in place (luma only). demosaicView: RGBA16F full-size
    // demosaic of the same image. Blocks until the swap has run; false on a Vulkan failure (caller keeps rgb as is).
    bool run(VkImage rgbImage, VkImageView rgbView, VkImageView demosaicView, std::uint32_t width,
             std::uint32_t height);
    void reset() noexcept;

   private:
    VkPhysicalDevice physical_ = VK_NULL_HANDLE;
    VkDevice device_ = VK_NULL_HANDLE;
    std::uint32_t queueFamily_ = 0;
    Submit submit_{};

    VkDescriptorSetLayout descriptorLayout_ = VK_NULL_HANDLE;
    VkPipelineLayout pipelineLayout_ = VK_NULL_HANDLE;
    VkDescriptorPool descriptorPool_ = VK_NULL_HANDLE;
    VkDescriptorSet descriptorSet_ = VK_NULL_HANDLE;
    VkCommandPool commandPool_ = VK_NULL_HANDLE;
    VkCommandBuffer command_ = VK_NULL_HANDLE;
    VkFence fence_ = VK_NULL_HANDLE;
    VkPipeline pipeline_ = VK_NULL_HANDLE;
};

}  // namespace rawrcam::capture::multiframe
