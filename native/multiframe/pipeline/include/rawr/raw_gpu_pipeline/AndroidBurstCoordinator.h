#pragma once
#include <rawr/raw_gpu_pipeline/FrameParameters.h>
#include <rawr/raw_merge_hdrplus_gpu/RawMergeHdrPlusGpu.h>
#include <rawr/zsl_ring/RawImageRing.h>
#include <vulkan/vulkan.h>

#include <array>
#include <cstdint>
#include <functional>
#include <utility>
#include <mutex>
#include <vector>

namespace rawr::raw_gpu_pipeline {
// HdrPlusFrequency: HDR+ per-frequency Wiener merge (upstream "Higher quality"). Rexture: kernel-regression Bayer merge
// (module merge_rexture). Both write Bayer values into the RGBA16F output at 1x.
enum class MergeAlgorithm : std::uint32_t { HdrPlusFrequency = 2, Rexture = 4 };

inline constexpr bool rexturePrefetchEnabled(std::uint32_t width, std::uint32_t height) {
    return std::uint64_t(width) * height >= 12'000'000u;
}

struct BurstFrame {
    rawr::zsl_ring::GpuRawImageView raw{};
    MultiframeFrameParameters parameters{};
    // Linear exposure (exposure time x gain, any consistent unit); only ratios
    // to the reference are used, by the HDR+ merges. <= 0 = unknown, treated
    // as the reference exposure.
    float exposure = 0.0f;
};
struct BurstStageTimings {
    double initializeMs = 0.0;
    double referencePrepareMs = 0.0;
    double referenceStatsMs = 0.0;
    double companionPrepareMs = 0.0;
    double alignmentMs = 0.0;
    double kernelStatsMs = 0.0;
    double robustnessMs = 0.0;
    double accumulationMs = 0.0;
    double finalizeMs = 0.0;
    double noiseEstimateMs = 0.0;
    double totalMs = 0.0;
    // Where the wall time of the run goes. The stage timings above are GPU timestamps; the host side of every
    // submission (record, submit, fence wait, query readback) and the host work between submissions are not in them.
    // chunkWallMs = chunkRecordMs + chunkSubmitMs + chunkWaitMs + readback; totalMs - chunkWallMs = host time between
    // submissions (frame loads, pairing, noise fit setup, ...).
    std::uint32_t chunkCount = 0;
    double chunkWallMs = 0.0, chunkRecordMs = 0.0, chunkSubmitMs = 0.0, chunkWaitMs = 0.0, chunkGpuMs = 0.0;
    [[nodiscard]] double alignmentTotalMs() const noexcept {
        return referencePrepareMs + companionPrepareMs + alignmentMs;
    }
    [[nodiscard]] double mergeTotalMs() const noexcept {
        return referenceStatsMs + kernelStatsMs + robustnessMs + accumulationMs + finalizeMs;
    }
};
struct BurstRunResult {
    std::uint32_t referenceIndex = 0;
    std::uint32_t frameCount = 0;
    VkImage output = VK_NULL_HANDLE;
    VkImageView outputView = VK_NULL_HANDLE;
    VkFormat outputFormat = VK_FORMAT_UNDEFINED;
    Extent2D outputExtent{};
    VkDeviceSize physicalImageBytes = 0;
    VkDeviceSize physicalBufferBytes = 0;
    std::uint32_t submissionCount = 0;
    bool resourcesReused = false;
    bool pipelineCacheReused = false;
    BurstStageTimings timings{};
    // HDR+ only: normalized full-precision R32F CFA plane (same extent as
    // output) for the 16-bit merged DNG projection. HDR+ Quality only (null for Rexture).
    VkImage cfaImage = VK_NULL_HANDLE;
    VkImageView cfaView = VK_NULL_HANDLE;
    // Rexture only: per-pixel support (sum of robustness over the burst), half resolution = the CFA cell grid. Null when
    // the run did not produce one. The chroma transfer falls back to the base where this is ~0 (regions no companion
    // covered, e.g. the anchor-only border of an anchored run).
    VkImage supportImage = VK_NULL_HANDLE;
    VkImageView supportView = VK_NULL_HANDLE;
    Extent2D supportExtent{};
    // Set when estimateNoiseFromBurst produced the profile this run merged with.
    bool noiseEstimated = false;
    rawr::raw_merge_common::CfaNoiseProfile estimatedNoise{};
    // The pair registration the noise fit used, per CFA site: the neighbour's gain onto the reference (exposure x
    // fitted residual) and the residual offset. Diagnostics only; 1/0 when no second pass ran.
    std::array<float, 4> noisePairGain{1.0f, 1.0f, 1.0f, 1.0f};
    std::array<float, 4> noisePairOffset{};
    bool noisePairRegistered = false;
    // The companion gain the merge applied (exposure ratio x the fitted registration residual).
    float companionGainSample = 1.0f;
    // Gate diagnostic for the first companion of pass 0 (debug.rawr.hdrp_gate_stats=1). tileCount 0 when not measured.
    std::uint32_t gateTiles = 0;
    std::uint32_t gateGatedTiles = 0;  // tiles at or past kGateLow: companions start being rejected there
    float gateZMean = 0.0f, gateZMin = 0.0f, gateZMax = 0.0f;
    float gateMismatchMean = 0.0f, gateMismatchMin = 0.0f, gateMismatchMax = 0.0f;
    // HDR+ Quality: frames' worth of averaging the merged image actually got (harmonic mean over tiles of 1 + frames that
    // merged). Frames gated out of moving tiles do not count, so it is below frameCount when the scene moved; 0 = not reported.
    float effectiveFrames = 0.0f;
    // Per merge tile, 1 + the frames that merged there (1 = reference only, i.e. every companion was gated out). The
    // hybrid route hands this to the detail injection as Rexture's ds/DS_FULL: a tile the merge rejected receives no
    // injected detail. Empty when the run did not report it.
    std::vector<float> tileSupport;
    std::uint32_t tileSupportWidth = 0;
    std::uint32_t tileSupportHeight = 0;
    // Frame count the tiles are measured against, so support / tileSupportFull is the 0..1 share.
    float tileSupportFull = 0.0f;
};
// Synchronous correctness executor. The app runs it on a background worker while
// borrowing pinned RAW16 images from RawImageRing. It uses the app's existing Vulkan queue via Submit.
class AndroidBurstCoordinator final {
   public:
    enum class Stage : std::uint32_t {
        ArenaInitializeBegin = 1,
        ArenaInitializeEnd = 2,
        RecordBegin = 3,
        RecordEnd = 4,
        SubmitBegin = 5,
        SubmitEnd = 6,
        FenceWaitBegin = 7,
        FenceWaitEnd = 8,
        ChunkBegin = 9,
        ChunkEnd = 10,
    };
    using Submit = std::function<void(const VkSubmitInfo&, VkFence)>;
    using StageSink = std::function<void(Stage, VkDeviceSize, VkDeviceSize)>;
    using FrameConsumed = std::function<void(std::uint32_t)>;
    // Makes frames[i].raw usable (idempotent). Rexture may load one companion on
    // a worker while the merge thread consumes an earlier one. Loads are serial.
    // Leave unset when all frames are already resident.
    using FrameLoad = std::function<void(std::uint32_t)>;
    // Debug/verification hook for the Rexture merge: called after each stage group has finished on the GPU (the
    // arena's images then hold that stage's results). Unset in production.
    using RextureObserver = std::function<void(const char* stage, std::uint32_t frame, const ResourceArena&)>;
    // Set before initialize(): an observer also makes the arena include the verification-only debug images.
    void setRextureObserver(RextureObserver observer) {
        rextureObserver_ = std::move(observer);
        rextureDebug_ = static_cast<bool>(rextureObserver_);
    }
    // Tools only: the same stage callbacks on the production path (no verification kernels or images).
    void setRextureProbe(RextureObserver observer) {
        rextureObserver_ = std::move(observer);
        rextureDebug_ = false;
    }
    AndroidBurstCoordinator() = default;
    ~AndroidBurstCoordinator() { reset(); }
    AndroidBurstCoordinator(const AndroidBurstCoordinator&) = delete;
    AndroidBurstCoordinator& operator=(const AndroidBurstCoordinator&) = delete;
    void initialize(VkPhysicalDevice physical, VkDevice device, std::uint32_t queueFamily, Submit submit,
                    std::uint32_t width, std::uint32_t height, StageSink stageSink = {},
                    rawr::raw_merge_common::Config merge = {}, MergeAlgorithm algorithm = MergeAlgorithm::Rexture,
                    rawr::raw_merge_hdrplus_gpu::Config hdrplus = {});
    // Pre-creates pipelines, command pool, fence and timestamp pool on a
    // background thread so the first burst skips cold init. Arena images
    // (~1.3GB) stay lazy. Safe to call before initialize(); initialize()
    // reuses the warmed infrastructure. Never throws-fatal: callers log.
    void warmPipelines(VkPhysicalDevice physical, VkDevice device, std::uint32_t queueFamily);
    // warmPipelines plus arena creation for the last-used merge algorithm and
    // output scale . Makes even the first burst fully warm when geometry
    // matches. Holds ~1.3GB while the camera is open; reset()/resetConfiguration
    // release it. Same reuse rules as initialize().
    // Merge algorithm id (MergeAlgorithm) the next warmAll / burst will lay its arena out for.
    std::uint32_t nextAlgorithmId() const noexcept { return static_cast<std::uint32_t>(lastAlgorithm_); }
    void warmAll(VkPhysicalDevice physical, VkDevice device, std::uint32_t queueFamily, std::uint32_t width,
                 std::uint32_t height);
    // A live preview shares the GPU. Yield between the Rexture final image, grain and restoration passes.
    BurstRunResult run(const std::vector<BurstFrame>& frames, std::uint32_t referenceIndex,
                       FrameConsumed frameConsumed = {}, FrameLoad frameLoad = {}, bool livePreview = false);
    // One-shot wait inserted on the next submitted chunk (cross-queue memory
    // edge, e.g. prior-queue writes to borrowed inputs). The coordinator does
    // not own the semaphore; the caller signals it before run() and destroys
    // it after. Cleared after first use; no-op when VK_NULL_HANDLE.
    void setInitialWaitSemaphore(VkSemaphore semaphore) noexcept { initialWait_ = semaphore; }
    // Rexture detail fit (raw_merge_rexture_gpu::Config::detailRestore, "Rexturation") for the next run(); off by default.
    void setRextureDetailRestore(bool on) noexcept { rextureDetailRestore_ = on; }
    // Raw hot-pixel suppression (vkdt hotpx) on each frame before the merge reads
    // it: enable + flat noise + sigma are merge_.rawHotPx*; the profile lives in
    // merge_.rawHotPxProfile*. Healed frames land in the arena images
    // "<prefix>raw_hotpx_*" (HDR+: hdrp_..., Rexture: rx_...).
    [[nodiscard]] bool rawHotPxActive() const noexcept {
        return merge_.rawHotPxEnabled && std::isfinite(merge_.rawHotPxNoise) && merge_.rawHotPxNoise > 0.0f &&
               std::isfinite(merge_.rawHotPxSigma) && merge_.rawHotPxSigma > 0.0f;
    }
    // Rexture moving-texture restore (raw_merge_rexture_gpu::Config::movingRestore) for the next run(); on by default.
    void setRextureMovingRestore(bool on) noexcept { rextureMovingRestore_ = on; }
    // Rexture rx_even band-0 luma target (raw_merge_rexture_gpu::Config::lumaBand0Target) for the next run(); 0 = off.
    // The Hybrid Rexture route sets it for its full-size Merge A.
    void setRextureLumaBand0Target(float target) noexcept { rextureLumaBand0Target_ = target; }
    // Rexture only: an external frame that anchors alignment (its pyramid, kernel and tiles) but is never accumulated, so
    // every frame of the burst stays purely its own kind. The Hybrid Rexture route uses it to align the DCG burst to the
    // full-size base. Cleared after one run. Unset keeps the burst's own reference as the anchor.
    struct AlignmentReference {
        VkImageView view = VK_NULL_HANDLE;
        MultiframeFrameParameters parameters{};
        // Linear exposure of the anchor: every burst frame is scaled to it, as it would be to a reference frame's.
        float exposure = 0.0f;
    };
    void setRextureAlignmentReference(AlignmentReference reference) noexcept { alignmentReference_ = reference; }
    // Frees the large per-geometry image/buffer arena after the merged output
    // has been projected, while retaining pipelines and command infrastructure.
    void releaseScratch() noexcept;
    void reset() noexcept;

   private:
    VkPhysicalDevice physical_ = VK_NULL_HANDLE;
    VkDevice device_ = VK_NULL_HANDLE;
    std::uint32_t queueFamily_ = 0, width_ = 0, height_ = 0;
    Submit submit_{};
    StageSink stageSink_{};
    VkCommandPool commandPool_ = VK_NULL_HANDLE;
    VkCommandBuffer command_ = VK_NULL_HANDLE;
    VkFence fence_ = VK_NULL_HANDLE;
    VkSemaphore initialWait_ = VK_NULL_HANDLE;
    // Last merge selection seen (survives reset: self-tuning warmup heuristic, so warmAll builds the arena the next burst
    // will use).
    MergeAlgorithm lastAlgorithm_ = MergeAlgorithm::Rexture;
    rawr::raw_merge_hdrplus_gpu::Config lastHdrPlus_{};
    // Guards initialize/warmPipelines/reset (pipelines + pools + handles).
    // run() is called after initialize() returns on the same worker.
    std::mutex initMutex_;
    std::mutex runMutex_;  // held for a whole run(): the warm-up must not replace the arena under a merge
    bool executionReady_ = false;
    void resetLocked() noexcept;
    void resetInfraLocked() noexcept;
    void ensureExecutionInfra(VkPhysicalDevice physical, VkDevice device, std::uint32_t queueFamily);
    VkQueryPool timestampPool_ = VK_NULL_HANDLE;
    float timestampPeriodNs_ = 0.0f;
    bool timestampsSupported_ = false;
    ResourceArena arena_{};
    VulkanExecutor executor_{};
    rawr::raw_merge_common::Config merge_{};
    MergeAlgorithm algorithm_ = MergeAlgorithm::Rexture;
    rawr::raw_merge_hdrplus_gpu::Config hdrplus_{};
    // Which layout arena_ currently holds (HDR+ geometry depends on its config).
    MergeAlgorithm arenaAlgorithm_ = MergeAlgorithm::Rexture;
    rawr::raw_merge_hdrplus_gpu::Config arenaHdrPlus_{};
    [[nodiscard]] bool arenaMatchesSelection() const noexcept;
    void initializeArenaLocked(VkPhysicalDevice physical, VkDevice device);
    // One recorded submission, fence-waited; returns wall ms and GPU timestamp intervals.
    using ChunkTiming = std::pair<double, std::vector<double>>;
    ChunkTiming executeChunk(std::uint32_t chunkCode, std::uint32_t frameIndex, std::uint32_t queryCount,
                             const std::function<void()>& record);
    void recordTimestamp(std::uint32_t query);
    bool estimateNoiseFromBurst(const std::vector<BurstFrame>& frames, std::uint32_t ref, const FrameLoad& frameLoad,
                                BurstStageTimings& timings);
    // Records the hot-pixel suppression pass from rawView into the healed arena
    // image; returns true when it recorded a dispatch.
    bool recordRawHotPx(const ArenaImage& healed, VkImageView rawView, const RawNormalization& norm);
    RextureObserver rextureObserver_{};
    bool rextureDebug_ = false, arenaRextureDebug_ = false;
    bool rextureDetailRestore_ = false;
    bool rextureMovingRestore_ = true;
    float rextureLumaBand0Target_ = 0.0f;
    AlignmentReference alignmentReference_{};
    bool arenaRextureDetail_ = false;
    BurstRunResult runRexture(const std::vector<BurstFrame>& frames, std::uint32_t referenceIndex,
                              const FrameConsumed& frameConsumed, const FrameLoad& frameLoad, bool livePreview);
    BurstRunResult runHdrPlusFrequency(const std::vector<BurstFrame>& frames, std::uint32_t referenceIndex,
                                       const FrameConsumed& frameConsumed, const FrameLoad& frameLoad);
    bool arenaReady_ = false;
    bool layoutsInitialized_ = false;
    bool submissionInFlight_ = false;
    BurstStageTimings chunkStats_{};  // per-run accumulation of the chunk fields, copied into the result's timings
    bool resourcesReused_ = false;
    bool pipelineCacheReused_ = false;
    double pendingInitializeMs_ = 0.0;
    // Small host-visible coherent buffers: burst noise block statistics
    // (GPU -> host) and the hot-pixel list (host -> GPU).
    struct HostBuffer {
        VkBuffer buffer = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        VkDeviceSize bytes = 0;
        void* mapped = nullptr;
    };
    HostBuffer noiseStats_{};
    HostBuffer hotPixels_{};
    HostBuffer effectiveFrames_{};
    HostBuffer gateZmap_{};
    HostBuffer gateMismatch_{};
    // What the last estimateNoiseFromBurst registered the pair with (see BurstRunResult::noisePairGain).
    std::array<float, 4> lastPairGain_{1.0f, 1.0f, 1.0f, 1.0f};
    std::array<float, 4> lastPairOffset_{};
    bool lastPairRegistered_ = false;
    // Diagnostics: the merge's companion gain (exposure ratio) for the first non-reference frame.
    float companionGainSample_ = 1.0f;
    void ensureHostBuffer(HostBuffer& buffer, VkDeviceSize bytes);
    void destroyHostBuffer(HostBuffer& buffer) noexcept;
    void destroyHostBuffers() noexcept;
};
}  // namespace rawr::raw_gpu_pipeline
