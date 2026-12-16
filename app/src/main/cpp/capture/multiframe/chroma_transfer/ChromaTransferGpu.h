#pragma once

#include <vulkan/vulkan.h>

#include <cstdint>
#include <functional>

namespace rawrcam::capture::multiframe::chroma_transfer {

// Chroma transfer for the Hybrid Rexture route: keep the full-size merge's luma detail and replace its chroma with the
// much cleaner donor merge's, through a guided filter (He, Sun & Tang, TPAMI 2013) whose coefficients travel on a cubic
// B-spline. Both inputs are the merges' RGB RGBA16F outputs (normalized per their own levels); the output is the same
// RGBA16F shape, so the existing CFA projection consumes it unchanged.
//
// The maths lives in ChromaTransferMath.h (host-tested); the shaders implement the same formulas on the GPU.
struct Params {
    std::uint32_t donorWidth = 0;   // 4080x3072 (DCG merge)
    std::uint32_t donorHeight = 0;
    std::uint32_t fullWidth = 0;    // 8160x6144 (full-size merge), must be 2x the donor per axis
    std::uint32_t fullHeight = 0;
    float eps = 1e-4f;              // guided-filter regularisation
    // Donor support map (r16f, the cell grid): where it is ~0 no companion covered the donor, so the transfer keeps the
    // full-size merge's own chroma there instead of the donor's (the anchored donor's border). Null: no gating.
    VkImageView supportView = VK_NULL_HANDLE;
    // When set, pass 3 writes into this image instead of allocating a second full-size one. It must be the caller's
    // fullWidth x fullHeight RGBA16F merge output in GENERAL layout: the apply reads each pixel before overwriting it,
    // so using the guide image itself as the destination is safe. Saves ~400 MB at 50 MP.
    VkImageView outView = VK_NULL_HANDLE;
    // Exposure scale from the donor merge to the full-size merge (full luma / donor luma), so the donor's chroma
    // difference lands at the full merge's level. 1 when the two merges share an exposure scale.
    float exposureGain = 1.0f;
};

struct Result {
    VkImage image = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    VkFormat format = VK_FORMAT_R16G16B16A16_SFLOAT;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    double fitMs = 0.0;
    double applyMs = 0.0;
};

class ChromaTransferGpu final {
   public:
    using Submit = std::function<void(const VkSubmitInfo&, VkFence)>;

    ChromaTransferGpu() = default;
    ~ChromaTransferGpu();
    ChromaTransferGpu(const ChromaTransferGpu&) = delete;
    ChromaTransferGpu& operator=(const ChromaTransferGpu&) = delete;

    void initialize(VkPhysicalDevice physical, VkDevice device, std::uint32_t queueFamily, Submit submit);
    // donorRgb/fullRgb are the merge outputs (RGBA16F, GENERAL layout). Blocks until the transfer has run; the result is
    // in GENERAL layout and stays valid until releaseOutput()/reset(). Returns false when the geometry is unsupported or
    // a Vulkan call fails, so the caller can keep the plain full merge.
    bool run(VkImage donorRgb, VkImageView donorView, VkImage fullRgb, VkImageView fullView, const Params& params,
             Result* result);
    void releaseOutput() noexcept;
    void reset() noexcept;

   private:
    std::uint32_t memoryType(std::uint32_t bits, VkMemoryPropertyFlags flags) const;
    void createImage(VkFormat format, std::uint32_t width, std::uint32_t height, VkImageUsageFlags usage, VkImage& image,
                     VkDeviceMemory& memory, VkImageView& view);
    void destroyImage(VkImage& image, VkDeviceMemory& memory, VkImageView& view) noexcept;
    bool ensureResources(const Params& params);
    void bindDescriptors(VkImageView donorView, VkImageView fullView);
    void record(VkImageView donorView, VkImageView fullView, const Params& params);
    void barrier(VkAccessFlags src, VkAccessFlags dst, VkPipelineStageFlags srcStage, VkPipelineStageFlags dstStage,
                 VkImage image, VkImageLayout oldLayout, VkImageLayout newLayout);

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

    VkPipeline cellDonorPipeline_ = VK_NULL_HANDLE;
    VkPipeline cellFullPipeline_ = VK_NULL_HANDLE;
    VkPipeline fitPipeline_ = VK_NULL_HANDLE;
    VkPipeline applyPipeline_ = VK_NULL_HANDLE;

    VkImage donorCell_ = VK_NULL_HANDLE, fullCell_ = VK_NULL_HANDLE, coeff_ = VK_NULL_HANDLE, out_ = VK_NULL_HANDLE;
    VkDeviceMemory donorCellMemory_ = VK_NULL_HANDLE, fullCellMemory_ = VK_NULL_HANDLE, coeffMemory_ = VK_NULL_HANDLE,
                   outMemory_ = VK_NULL_HANDLE;
    VkImageView donorCellView_ = VK_NULL_HANDLE, fullCellView_ = VK_NULL_HANDLE, coeffView_ = VK_NULL_HANDLE,
                outView_ = VK_NULL_HANDLE;

    std::uint32_t cellW_ = 0, cellH_ = 0, fullW_ = 0, fullH_ = 0;
    VkImageView supportView_ = VK_NULL_HANDLE;
    bool externalOut_ = false;  // outView_ belongs to the caller (the merge output), not to this object
    bool layoutsReady_ = false;  // owned images are past UNDEFINED
};

}  // namespace rawrcam::capture::multiframe::chroma_transfer
