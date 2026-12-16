#pragma once

#include <vulkan/vulkan.h>

#include <cstdint>
#include <functional>

namespace rawrcam::capture::multiframe {

// Hybrid Rexture strip Merge A: blends one merged RGBA16F strip (the 50 MP merge of a row window) into the full-size
// RGBA16F merge image, crossfading the overlap band the same way StripMerge.h::writeStrip does for packed CFA strips.
class StripBlendGpu final {
   public:
    using Submit = std::function<void(const VkSubmitInfo&, VkFence)>;

    StripBlendGpu() = default;
    ~StripBlendGpu();
    StripBlendGpu(const StripBlendGpu&) = delete;
    StripBlendGpu& operator=(const StripBlendGpu&) = delete;

    void initialize(VkPhysicalDevice physical, VkDevice device, std::uint32_t queueFamily, Submit submit);
    // Writes rows [writeBegin, writeEnd) of the full image from the strip (rows [y0, y0 + stripHeight) of the frame);
    // rows below blendEnd crossfade from what the full image already holds. Blocks until the blend has run.
    bool run(VkImageView stripView, std::uint32_t width, std::uint32_t stripHeight, VkImage fullImage,
             VkImageView fullView, std::uint32_t y0, std::uint32_t writeBegin, std::uint32_t blendEnd,
             std::uint32_t writeEnd);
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
    VkImage fullImage_ = VK_NULL_HANDLE;  // moved out of UNDEFINED once
};

}  // namespace rawrcam::capture::multiframe
