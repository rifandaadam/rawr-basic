#pragma once

#include <vulkan/vulkan.h>

#include <array>
#include <cstdint>
#include <functional>
#include <vector>

namespace rawrcam::capture::multiframe::hybrid_detail {

// Alpha-gated detail injection of the 50 MP hybrid base onto the 12.5 MP
// merged frame, on the CFA grid (one 50 MP value per sensor site):
//   out = bilinear_cell(merged channel) + gain * alpha * (base_luma - Gaussian(base_luma))
// alpha = pow(exp(-(motion/tau)^2) * hpVar / (hpVar + floor), alphaPower)
// See tools/hybrid_detail_prototype.py for the CPU prototype this follows.
//
// The merge output is NOT RGB: the HDR+ finalize shader writes the site's own
// normalized CFA value into every channel. Per-channel values and the merged
// luma are therefore rebuilt from 2x2 cells of the merged grid, the same way
// the prototype demosaics the merge.
struct Params {
    std::uint32_t baseWidth = 0;
    std::uint32_t baseHeight = 0;
    std::uint32_t mergedWidth = 0;
    std::uint32_t mergedHeight = 0;
    std::uint32_t cfa = 0;  // 0 RGGB, 1 GRBG, 2 GBRG, 3 BGGR
    std::array<float, 4> blackByPhase{{0.0f, 0.0f, 0.0f, 0.0f}};
    float whiteLevel = 1.0f;
    float codeScale = 1.0f;
    float sigma = 2.0f;
    float alphaPower = 0.7f;
    float detailGain = 1.5f;
    float floorFactor = 0.1f;
    float denoiseRange = 0.02f;
    float motionPercentile = 0.75f;
    bool denoiseBase = true;
    // Step limiter, from Rexture's detail fit: the step may not exceed stepBoundRel * value + 2 * noiseSd, noiseSd being
    // the base's single-frame noise in normalized units. These ride the SupportInfo uniform block because the push block
    // may not grow past 84 bytes: the Adreno driver refuses the pipeline beyond that.
    float stepBoundRel = 0.12f;
    float noiseSd = 0.0f;
    // Companion support from the merge (frames that merged per tile). nullptr disables the limiter, which is also what a
    // route that never measured support gets.
    const float* support = nullptr;
    std::uint32_t supportWidth = 0;
    std::uint32_t supportHeight = 0;
    // Frames a tile needs to count as fully supported; support / supportFull is the 0..1 share.
    float supportFull = 1.0f;
};

struct Stats {
    float alphaMean = 0.0f;
    float alphaP10 = 0.0f;
    float alphaP90 = 0.0f;
    float hpMedian = 0.0f;
    float motionTau = 0.0f;
    // floor = floorFactor * hpMedian, the value the apply pass ran with.
    float floorValue = 0.0f;
    float motionMean = 0.0f;
    // Wall time of each submission: pass 1 (motion + high-pass + blur + the
    // floor/tau statistics), pass 2 (alpha histogram) and pass 3 (all output
    // strips, including their readbacks).
    double motionMs = 0.0;
    double statsMs = 0.0;
    double applyMs = 0.0;
};

struct Result {
    // Tight packed RAW16 at the base (50 MP) geometry, width * 2 bytes per row.
    std::vector<std::uint8_t> packed16;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    Stats stats;
};

class HybridDetailGpu final {
   public:
    using Submit = std::function<void(const VkSubmitInfo&, VkFence)>;

    HybridDetailGpu() = default;
    ~HybridDetailGpu();
    HybridDetailGpu(const HybridDetailGpu&) = delete;
    HybridDetailGpu& operator=(const HybridDetailGpu&) = delete;

    void initialize(VkPhysicalDevice physical, VkDevice device, std::uint32_t queueFamily, Submit submit);
    // basePacked: tight RAW16 rows of the full-size base (baseWidth * 2 bytes).
    // merged: the merge's normalized CFA output (mergedWidth x mergedHeight),
    // already in VK_IMAGE_LAYOUT_GENERAL. Returns false on unsupported geometry
    // or a Vulkan failure; the caller keeps the existing 12.5 MP output path.
    bool run(const std::uint8_t* basePacked, const Params& params, VkImage merged, VkImageView mergedView,
             Result* result);
    void reset() noexcept;

   private:
    struct Push;
    void ensureResources(const Params& params);
    void releaseGeometry() noexcept;
    void releasePipeline() noexcept;
    std::uint32_t memoryType(std::uint32_t bits, VkMemoryPropertyFlags flags) const;
    void uploadBase(const std::uint8_t* packed, std::uint32_t width, std::uint32_t height);
    // Copy the run's support map and its geometry into bindings 8 and 9. Must run before bindDescriptors.
    void uploadSupport(const Params& params);
    void transition(VkImage image, VkImageLayout oldLayout, VkImageLayout newLayout, VkAccessFlags src,
                    VkAccessFlags dst, VkPipelineStageFlags srcStage, VkPipelineStageFlags dstStage, bool init);
    void barrier(VkAccessFlags src, VkAccessFlags dst, VkPipelineStageFlags srcStage, VkPipelineStageFlags dstStage,
                 VkImage image);
    void hostVisibleBarrier();
    void bindDescriptors(VkImageView mergedView);
    void submitAndWait();
    void beginCommand();
    void readbackStrip(std::uint32_t rows);
    void dispatch(VkPipeline pipeline, std::uint32_t groupsX, std::uint32_t groupsY, const Push& push);
    void readHistograms(std::uint32_t* first, std::uint32_t* second);
    void clearHistograms();
    static std::uint32_t histogramPercentile(const std::uint32_t* bins, float fraction);
    static float meanOf(const std::uint32_t* bins);
    static void logStats(const Stats& stats);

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

    VkPipeline motionPipeline_ = VK_NULL_HANDLE;
    VkPipeline blurPipeline_ = VK_NULL_HANDLE;
    VkPipeline hpPipeline_ = VK_NULL_HANDLE;
    VkPipeline statsPipeline_ = VK_NULL_HANDLE;
    VkPipeline applyPipeline_ = VK_NULL_HANDLE;

    VkImage base_ = VK_NULL_HANDLE;
    VkDeviceMemory baseMemory_ = VK_NULL_HANDLE;
    VkImageView baseView_ = VK_NULL_HANDLE;
    VkImage hp_ = VK_NULL_HANDLE;
    VkDeviceMemory hpMemory_ = VK_NULL_HANDLE;
    VkImageView hpView_ = VK_NULL_HANDLE;
    VkImage motionA_ = VK_NULL_HANDLE;
    VkDeviceMemory motionAMemory_ = VK_NULL_HANDLE;
    VkImageView motionAView_ = VK_NULL_HANDLE;
    VkImage motionB_ = VK_NULL_HANDLE;
    VkDeviceMemory motionBMemory_ = VK_NULL_HANDLE;
    VkImageView motionBView_ = VK_NULL_HANDLE;
    VkImage out_ = VK_NULL_HANDLE;
    VkDeviceMemory outMemory_ = VK_NULL_HANDLE;
    VkImageView outView_ = VK_NULL_HANDLE;

    VkBuffer staging_ = VK_NULL_HANDLE;
    VkDeviceMemory stagingMemory_ = VK_NULL_HANDLE;
    void* stagingMapped_ = nullptr;
    VkDeviceSize stagingBytes_ = 0;
    VkBuffer outReadback_ = VK_NULL_HANDLE;
    VkDeviceMemory outReadbackMemory_ = VK_NULL_HANDLE;
    void* outReadbackMapped_ = nullptr;
    VkDeviceSize outReadbackBytes_ = 0;
    VkBuffer histograms_ = VK_NULL_HANDLE;
    VkDeviceMemory histogramsMemory_ = VK_NULL_HANDLE;
    void* histogramsMapped_ = nullptr;
    VkDeviceSize histogramsBytes_ = 0;
    // Binding 9, as hybrid_detail_common.glsl declares SupportInfo. Must stay std140-compatible (16 bytes here).
    struct SupportInfoBlock {
        std::uint32_t supportW;
        std::uint32_t supportH;
        float supportFull;
        float boundRel;
        float noiseSd;
        float pad0, pad1, pad2;
    };
    static_assert(sizeof(SupportInfoBlock) == 32, "SupportInfo must match the std140 block");
    VkBuffer supportInfo_ = VK_NULL_HANDLE;
    VkDeviceMemory supportInfoMemory_ = VK_NULL_HANDLE;
    void* supportInfoMapped_ = nullptr;
    // Binding 8: the merge's per-tile support; noSupportBuffer_ keeps the descriptor valid when a run has none.
    VkBuffer supportBuffer_ = VK_NULL_HANDLE;
    VkDeviceMemory supportMemory_ = VK_NULL_HANDLE;
    void* supportMapped_ = nullptr;
    VkDeviceSize supportBytes_ = 0;
    VkBuffer noSupportBuffer_ = VK_NULL_HANDLE;
    VkDeviceMemory noSupportMemory_ = VK_NULL_HANDLE;
    // The run's support geometry, so bindDescriptors never depends on state written later.
    std::uint32_t supportWidth_ = 0;
    std::uint32_t supportHeight_ = 0;

    std::uint32_t baseWidth_ = 0;
    std::uint32_t baseHeight_ = 0;
    std::uint32_t mergedWidth_ = 0;
    std::uint32_t mergedHeight_ = 0;
    std::uint32_t stripRows_ = 0;
    std::uint32_t descriptorWidth_ = 0;
    std::uint32_t descriptorHeight_ = 0;
};

}  // namespace rawrcam::capture::multiframe::hybrid_detail
