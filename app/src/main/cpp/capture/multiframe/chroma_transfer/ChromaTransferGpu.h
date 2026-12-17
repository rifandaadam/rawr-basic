#pragma once

#include <vulkan/vulkan.h>

#include <array>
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
    // Measure exposureGain from the aligned cell-grid luma of the two merges (RAW levels), ignoring exposure metadata
    // ISO coordinates. The value above is used only when this is false or the probe has no valid cells.
    bool autoExposureGain = true;
    // Relative luma mismatch (full pixel vs donor cell, exposure-normalised) where the donor chroma is phased out and
    // the full merge's own chroma is used instead (high-contrast edges the smooth donor cell grid cannot represent).
    float edgeLo = 0.25f;
    float edgeHi = 0.55f;
    // Adaptive multi-band chroma coring on the donor cell grid (pink/green donor chroma noise). Per-channel variance
    // model of the donor merge on the cell grid, already divided by the merged frame count and the 2x2 cell average
    // and calibrated for the post-demosaic R/B noise amplification: var_c = slope_c * signal + offset_c.
    std::array<float, 3> donorNoiseSlope{};
    std::array<float, 3> donorNoiseOffset{};
    bool chromaCore = false;
    // Spatial correlation (separable AR(1) lag-1 coefficient) of the donor cell chroma noise. Measured on the Merge B
    // dump (dark flat blocks): cell-grid lag-1 0.14-0.31, donor-pixel lag-1 ~0.15-0.2, and the band variance
    // fractions follow AR(1) with rho ~0.20, not white noise.
    float donorNoiseCorr = 0.20f;
    // Full-merge luma noise model (var = slope * Y + offset, already divided by the merged frame count) used by the
    // noise-aware edge gate so dark noisy areas do not fall back to Merge A's chroma.
    float fullLumaNoiseA = 0.0f;
    float fullLumaNoiseB = 0.0f;
    // The luma mismatch must exceed edgeSigLo..edgeSigHi noise sigmas of (Y - expectedY) for the edge fallback.
    float edgeSigLo = 6.0f;
    float edgeSigHi = 12.0f;
    // Coring transition in whitened noise-sigma units: gain = smoothstep(coreLow*sigma_b, coreHigh*sigma_b, |c|).
    float coreLow = 1.0f;
    float coreHigh = 2.0f;

};

struct Result {
    VkImage image = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    VkFormat format = VK_FORMAT_R16G16B16A16_SFLOAT;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    double fitMs = 0.0;
    double applyMs = 0.0;
    float exposureGain = 1.0f;  // effective full/donor level scale (measured when autoExposureGain is on)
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
    VkPipeline levelProbePipeline_ = VK_NULL_HANDLE;
    VkPipeline fitPipeline_ = VK_NULL_HANDLE;
    VkPipeline applyPipeline_ = VK_NULL_HANDLE;

    VkImage probeImage_ = VK_NULL_HANDLE;
    VkDeviceMemory probeMemory_ = VK_NULL_HANDLE;
    VkImageView probeView_ = VK_NULL_HANDLE;
    VkBuffer probeReadback_ = VK_NULL_HANDLE;
    VkDeviceMemory probeReadbackMemory_ = VK_NULL_HANDLE;

    VkDescriptorSetLayout coreLayout_ = VK_NULL_HANDLE;
    VkPipelineLayout corePipelineLayout_ = VK_NULL_HANDLE;
    VkDescriptorPool corePool_ = VK_NULL_HANDLE;
    VkPipeline whitenPipeline_ = VK_NULL_HANDLE;
    VkPipeline downPipeline_ = VK_NULL_HANDLE;
    VkPipeline coreBandPipeline_ = VK_NULL_HANDLE;
    VkPipeline coreUpAddPipeline_ = VK_NULL_HANDLE;
    VkPipeline unwhitenPipeline_ = VK_NULL_HANDLE;
    VkImage zImage_[5]{};
    VkDeviceMemory zMemory_[5]{};
    VkImageView zView_[5]{};
    std::uint32_t zW_[5]{};
    std::uint32_t zH_[5]{};
    bool coreLayoutsReady_ = false;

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
