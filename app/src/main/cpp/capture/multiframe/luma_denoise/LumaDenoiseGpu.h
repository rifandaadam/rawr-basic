#pragma once

#include <vulkan/vulkan.h>

#include <array>
#include <cstdint>
#include <functional>

namespace rawrcam::capture::multiframe {

// Multi-band Wiener luma denoise with the DCG merge as the clean prior (prototype: tmp/ui/multiband_wiener.py).
// The RGB pixels stay the full-size merge's; only its luma changes (the delta is added equally to R,G,B, so the
// chroma differences from the additive chroma transfer are untouched).
class LumaDenoiseGpu final {
   public:
    using Submit = std::function<void(const VkSubmitInfo&, VkFence)>;

    struct Params {
        std::uint32_t width = 0, height = 0;            // full-size image (2x the donor)
        std::uint32_t donorWidth = 0, donorHeight = 0;
        float slope50 = 0.0f, offset50 = 0.0f;          // noise model of the full-size merge: var = a*x + b
        float slopeD = 0.0f, offsetD = 0.0f;            // noise model of the donor merge
        std::array<float, 3> varN{};                    // per-band noise variance after VST (full-size)
        std::array<float, 3> varND{};                   // per-band noise variance after VST (donor)
        std::array<float, 3> k{};                       // DCG prior strength per band
        float lambda = 1.0f;                            // noise subtraction factor for var_self
        std::array<float, 3> alphaMin{};                // Wiener gain floor per band
    };

    LumaDenoiseGpu() = default;
    ~LumaDenoiseGpu();
    LumaDenoiseGpu(const LumaDenoiseGpu&) = delete;
    LumaDenoiseGpu& operator=(const LumaDenoiseGpu&) = delete;

    void initialize(VkPhysicalDevice physical, VkDevice device, std::uint32_t queueFamily, Submit submit);
    // rgbImage/rgbView: RGBA16F in GENERAL, modified in place (luma only). donorImage/donorView: Merge B RGBA16F.
    // Returns false on unsupported geometry or a Vulkan failure; the caller keeps the un-denoised image.
    bool run(VkImage rgbImage, VkImageView rgbView, VkImage donorImage, VkImageView donorView, const Params& params);
    void reset() noexcept;

   private:
    struct Img {
        VkImage image = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        VkImageView view = VK_NULL_HANDLE;
        std::uint32_t w = 0, h = 0;
    };
    std::uint32_t memoryType(std::uint32_t bits, VkMemoryPropertyFlags flags) const;
    void createImage(Img& img, std::uint32_t w, std::uint32_t h);
    void destroyImage(Img& img) noexcept;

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

    VkPipeline vstPipeline_ = VK_NULL_HANDLE;
    VkPipeline downPipeline_ = VK_NULL_HANDLE;
    VkPipeline bandPipeline_ = VK_NULL_HANDLE;
    VkPipeline energyPipeline_ = VK_NULL_HANDLE;
    VkPipeline alphaPipeline_ = VK_NULL_HANDLE;
    VkPipeline upAddPipeline_ = VK_NULL_HANDLE;
    VkPipeline commitPipeline_ = VK_NULL_HANDLE;
};

}  // namespace rawrcam::capture::multiframe
