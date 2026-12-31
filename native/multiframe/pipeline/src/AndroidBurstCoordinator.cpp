#include <rawr/raw_gpu_pipeline/AndroidBurstCoordinator.h>
#include <rawr/raw_gpu_pipeline/BurstNoiseEstimate.h>
#include <rawr/raw_gpu_pipeline/HdrPlusRecorder.h>
#include <rawr/raw_gpu_pipeline/RextureRecorder.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <future>
#include <map>
#include <stdexcept>
#include <string>

#ifdef __ANDROID__
#include <sys/system_properties.h>
#endif
#include <utility>
namespace rawr::raw_gpu_pipeline {
namespace {
constexpr std::uint32_t kTimestampQueryCapacity = 64u;
void check(VkResult r, const char* what) {
    if (r != VK_SUCCESS) throw std::runtime_error(what);
}
struct NoiseEstimatePc {
    float referenceBlack[4];
    float neighbourBlack[4];
    float neighbourGain[4];
    float neighbourOffset[4];
    float referenceWhite, neighbourWhite;
    std::int32_t width, height, blocksX;
};
// Uniform HDR+ merges: gain that scales frame i to the reference exposure
// (AE may still be settling across the ZSL ring). Upstream compensates any
// exposure-time x ISO difference; unequal frames merged as equal leave a
// half-tile grid in the frequency merge. 1 when unknown or within 0.1%.
float exposureGain(const std::vector<BurstFrame>& frames, std::uint32_t ref, std::uint32_t i) {
    const float r = frames[ref].exposure, e = frames[i].exposure;
    if (!(r > 0.0f) || !(e > 0.0f)) return 1.0f;
    const float gain = r / e;
    return std::fabs(gain - 1.0f) > 1.0e-3f ? gain : 1.0f;
}
// Anchored run: the same exposure scaling against the external reference's exposure rather than the burst's reference.
float exposureGainTo(float frameExposure, float referenceExposure) {
    if (!(referenceExposure > 0.0f) || !(frameExposure > 0.0f)) return 1.0f;
    const float gain = referenceExposure / frameExposure;
    return std::fabs(gain - 1.0f) > 1.0e-3f ? gain : 1.0f;
}
// The defaults an anchored run needs from the external reference: its levels, its white balance and its exposure.
struct AnchoredDefaults {
    bool valid = false;
    float exposure = 0.0f;
    std::array<float, 3> whiteBalance{{1.0f, 1.0f, 1.0f}};
    MultiframeFrameParameters parameters{};
};
AnchoredDefaults makeAnchoredDefault(const AndroidBurstCoordinator::AlignmentReference& reference) {
    AnchoredDefaults out{};
    out.valid = true;
    out.whiteBalance = reference.parameters.whiteBalance;
    out.exposure = reference.exposure;
    out.parameters = reference.parameters;
    return out;
}
// Push constants of shaders/mf_raw_hotpx.comp (raw hot-pixel suppression).
struct RawHotPxPc {
    std::int32_t width, height;
    std::uint32_t cfa, reserved;
    float black[4];
    float white[4];
    float model[4];     // noise, sigma, flags (bit0 enabled, bit1 profileValid), unused
    float profileA[4];  // slope per class (R, G, B)
    float profileB[4];  // offset per class (R, G, B)
};
static_assert(sizeof(RawHotPxPc) == 96, "mf_raw_hotpx push layout");
}  // namespace
void AndroidBurstCoordinator::ensureHostBuffer(HostBuffer& hb, VkDeviceSize bytes) {
    if (hb.buffer && hb.bytes >= bytes) return;
    destroyHostBuffer(hb);
    VkBufferCreateInfo bi{};
    bi.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bi.size = bytes;
    bi.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    bi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    check(vkCreateBuffer(device_, &bi, nullptr, &hb.buffer), "multiframe host buffer");
    VkMemoryRequirements mr{};
    vkGetBufferMemoryRequirements(device_, hb.buffer, &mr);
    VkPhysicalDeviceMemoryProperties props{};
    vkGetPhysicalDeviceMemoryProperties(physical_, &props);
    const VkMemoryPropertyFlags want = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    std::uint32_t type = UINT32_MAX;
    for (std::uint32_t i = 0; i < props.memoryTypeCount; ++i)
        if ((mr.memoryTypeBits & (1u << i)) && (props.memoryTypes[i].propertyFlags & want) == want) {
            type = i;
            break;
        }
    if (type == UINT32_MAX) {
        destroyHostBuffer(hb);
        throw std::runtime_error("multiframe host buffer: no host-visible memory");
    }
    VkMemoryAllocateInfo ai{};
    ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    ai.allocationSize = mr.size;
    ai.memoryTypeIndex = type;
    check(vkAllocateMemory(device_, &ai, nullptr, &hb.memory), "multiframe host buffer memory");
    check(vkBindBufferMemory(device_, hb.buffer, hb.memory, 0), "multiframe host buffer bind");
    check(vkMapMemory(device_, hb.memory, 0, VK_WHOLE_SIZE, 0, &hb.mapped), "multiframe host buffer map");
    hb.bytes = bytes;
}
void AndroidBurstCoordinator::destroyHostBuffer(HostBuffer& hb) noexcept {
    if (!device_) return;
    if (hb.mapped) vkUnmapMemory(device_, hb.memory);
    if (hb.buffer) vkDestroyBuffer(device_, hb.buffer, nullptr);
    if (hb.memory) vkFreeMemory(device_, hb.memory, nullptr);
    hb = {};
}
void AndroidBurstCoordinator::destroyHostBuffers() noexcept {
    destroyHostBuffer(noiseStats_);
    destroyHostBuffer(hotPixels_);
    destroyHostBuffer(effectiveFrames_);
    destroyHostBuffer(gateZmap_);
    destroyHostBuffer(gateMismatch_);
}
void AndroidBurstCoordinator::warmPipelines(VkPhysicalDevice physical, VkDevice device, std::uint32_t qf) {
    if (!physical || !device) throw std::invalid_argument("multiframe burst: invalid warmup handles");
    std::lock_guard<std::mutex> lock(initMutex_);
    if (!(executionReady_ && device_ == device && queueFamily_ == qf)) {
        // New (or no) device: everything device-bound, including any arena, is stale.
        resetLocked();
    }
    ensureExecutionInfra(physical, device, qf);
}

void AndroidBurstCoordinator::warmAll(VkPhysicalDevice physical, VkDevice device, std::uint32_t qf, std::uint32_t w,
                                      std::uint32_t h) {
    if (!physical || !device || !w || !h) throw std::invalid_argument("multiframe burst: invalid warmup handles");
    // A burst already merging owns the arena; the burst itself leaves it ready, so there is nothing to warm.
    std::unique_lock<std::mutex> runLock(runMutex_, std::try_to_lock);
    if (!runLock.owns_lock()) return;
    std::lock_guard<std::mutex> lock(initMutex_);
    if (!(executionReady_ && device_ == device && queueFamily_ == qf)) {
        resetLocked();
    }
    ensureExecutionInfra(physical, device, qf);
    algorithm_ = lastAlgorithm_;
    hdrplus_ = lastHdrPlus_;
    if (arenaReady_ && width_ == w && height_ == h && arenaMatchesSelection()) return;
    width_ = w;
    height_ = h;
    initializeArenaLocked(physical, device);
    arenaReady_ = true;
    layoutsInitialized_ = false;
}

void AndroidBurstCoordinator::resetInfraLocked() noexcept {
    destroyHostBuffers();
    executor_.reset();
    if (device_ && timestampPool_) vkDestroyQueryPool(device_, timestampPool_, nullptr);
    if (device_ && fence_) vkDestroyFence(device_, fence_, nullptr);
    if (device_ && commandPool_) vkDestroyCommandPool(device_, commandPool_, nullptr);
    commandPool_ = VK_NULL_HANDLE;
    command_ = VK_NULL_HANDLE;
    fence_ = VK_NULL_HANDLE;
    initialWait_ = VK_NULL_HANDLE;
    executionReady_ = false;
    timestampPool_ = VK_NULL_HANDLE;
    timestampPeriodNs_ = 0.0f;
    timestampsSupported_ = false;
    physical_ = VK_NULL_HANDLE;
    device_ = VK_NULL_HANDLE;
    queueFamily_ = 0;
}

void AndroidBurstCoordinator::ensureExecutionInfra(VkPhysicalDevice physical, VkDevice device, std::uint32_t qf) {
    if (executionReady_ && device_ == device && queueFamily_ == qf) return;
    resetInfraLocked();
    physical_ = physical;
    device_ = device;
    queueFamily_ = qf;
    executor_.initialize(device, false);
    VkCommandPoolCreateInfo pi{};
    pi.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    pi.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pi.queueFamilyIndex = qf;
    check(vkCreateCommandPool(device, &pi, nullptr, &commandPool_), "multiframe command pool");
    VkCommandBufferAllocateInfo ai{};
    ai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    ai.commandPool = commandPool_;
    ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    ai.commandBufferCount = 1;
    check(vkAllocateCommandBuffers(device, &ai, &command_), "multiframe command buffer");
    VkFenceCreateInfo fi{};
    fi.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    fi.flags = VK_FENCE_CREATE_SIGNALED_BIT;
    check(vkCreateFence(device, &fi, nullptr, &fence_), "multiframe fence");
    VkPhysicalDeviceProperties properties{};
    vkGetPhysicalDeviceProperties(physical, &properties);
    std::uint32_t familyCount = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(physical, &familyCount, nullptr);
    std::vector<VkQueueFamilyProperties> families(familyCount);
    vkGetPhysicalDeviceQueueFamilyProperties(physical, &familyCount, families.data());
    timestampsSupported_ = qf < familyCount && families[qf].timestampValidBits != 0u;
    timestampPeriodNs_ = properties.limits.timestampPeriod;
    if (timestampsSupported_) {
        VkQueryPoolCreateInfo qi{};
        qi.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO;
        qi.queryType = VK_QUERY_TYPE_TIMESTAMP;
        qi.queryCount = kTimestampQueryCapacity;
        check(vkCreateQueryPool(device, &qi, nullptr, &timestampPool_), "multiframe timestamp query pool");
    }
    executionReady_ = true;
}

bool AndroidBurstCoordinator::arenaMatchesSelection() const noexcept {
    if (arenaAlgorithm_ != algorithm_) return false;
    if (algorithm_ == MergeAlgorithm::Rexture) return arenaRextureDebug_ == rextureDebug_ && arenaRextureDetail_ == rextureDetailRestore_;
    return arenaHdrPlus_.tileSize == hdrplus_.tileSize && arenaHdrPlus_.searchDistance == hdrplus_.searchDistance;
}
void AndroidBurstCoordinator::initializeArenaLocked(VkPhysicalDevice physical, VkDevice device) {
    if (algorithm_ == MergeAlgorithm::Rexture) {
        arena_.initialize(physical, device,
                          makeRextureScratchLayout(makeMultiframeGeometry(width_, height_, 1.0f), rextureDebug_, rextureDetailRestore_));
        arenaRextureDebug_ = rextureDebug_;
        arenaRextureDetail_ = rextureDetailRestore_;
    } else {
        arena_.initialize(physical, device,
                          makeHdrPlusFrequencyScratchLayout(
                              rawr::raw_merge_hdrplus_gpu::makeFrequencyGeometry(width_, height_, hdrplus_), width_, height_));
        arenaHdrPlus_ = hdrplus_;
    }
    arenaAlgorithm_ = algorithm_;
}
void AndroidBurstCoordinator::initialize(VkPhysicalDevice physical, VkDevice device, std::uint32_t qf, Submit submit,
                                         std::uint32_t w, std::uint32_t h, StageSink stageSink,
                                         rawr::raw_merge_common::Config merge, MergeAlgorithm algorithm,
                                         rawr::raw_merge_hdrplus_gpu::Config hdrplus) {
    if (!physical || !device || !submit || !w || !h)
        throw std::invalid_argument("multiframe burst: invalid initialize");
    if (!rawr::raw_merge_hdrplus_gpu::valid(hdrplus))
        throw std::invalid_argument("multiframe burst: invalid HDR+ tuning");
    if (!rawr::raw_merge_common::valid(merge)) throw std::invalid_argument("multiframe burst: invalid tuning");
    std::lock_guard<std::mutex> lock(initMutex_);
    lastAlgorithm_ = algorithm;
    lastHdrPlus_ = hdrplus;
    if (device_ == device && physical_ == physical && queueFamily_ == qf && width_ == w && height_ == h) {
        merge_ = merge;
        algorithm_ = algorithm;
        hdrplus_ = hdrplus;
        submit_ = std::move(submit);
        stageSink_ = std::move(stageSink);
        pipelineCacheReused_ = executionReady_;
        if (arenaReady_ && !arenaMatchesSelection()) {
            arena_.reset();
            arenaReady_ = false;
            layoutsInitialized_ = false;
        }
        resourcesReused_ = arenaReady_;
        if (!arenaReady_) {
            const auto initializeBegin = std::chrono::steady_clock::now();
            if (stageSink_) stageSink_(Stage::ArenaInitializeBegin, 0, 0);
            initializeArenaLocked(physical, device);
            arenaReady_ = true;
            layoutsInitialized_ = false;
            if (stageSink_)
                stageSink_(Stage::ArenaInitializeEnd, arena_.physicalImageBytes(), arena_.physicalBufferBytes());
            pendingInitializeMs_ = std::chrono::duration<double, std::milli>(
                                       std::chrono::steady_clock::now() - initializeBegin)
                                       .count();
        } else {
            pendingInitializeMs_ = 0.0;
        }
        return;
    }
    // Full path: geometry (arena) always rebuilt. Warmed pipelines/pools on the
    // same device are preserved; everything else is torn down. Stale semaphore
    // arms are always cleared (a previous failed run must not inject a wait).
    if (device_ && fence_ && submissionInFlight_) {
        (void)vkWaitForFences(device_, 1, &fence_, VK_TRUE, UINT64_MAX);
        submissionInFlight_ = false;
    }
    const bool warmedInfra = executionReady_ && device_ == device && physical_ == physical && queueFamily_ == qf;
    if (!warmedInfra) resetInfraLocked();
    initialWait_ = VK_NULL_HANDLE;
    arena_.reset();
    arenaReady_ = false;
    layoutsInitialized_ = false;
    submissionInFlight_ = false;
    resourcesReused_ = false;
    pipelineCacheReused_ = false;
    pendingInitializeMs_ = 0.0;
    submit_ = {};
    stageSink_ = {};
    const auto initializeBegin = std::chrono::steady_clock::now();
    merge_ = merge;
    algorithm_ = algorithm;
    hdrplus_ = hdrplus;
    submit_ = std::move(submit);
    stageSink_ = std::move(stageSink);
    width_ = w;
    height_ = h;
    if (stageSink_) stageSink_(Stage::ArenaInitializeBegin, 0, 0);
    ensureExecutionInfra(physical, device, qf);
    initializeArenaLocked(physical, device);
    arenaReady_ = true;
    if (stageSink_) stageSink_(Stage::ArenaInitializeEnd, arena_.physicalImageBytes(), arena_.physicalBufferBytes());
    resourcesReused_ = false;
    pipelineCacheReused_ = warmedInfra;
    pendingInitializeMs_ =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - initializeBegin).count();
}
AndroidBurstCoordinator::ChunkTiming AndroidBurstCoordinator::executeChunk(std::uint32_t chunkCode,
                                                                          std::uint32_t frameIndex,
                                                                          std::uint32_t queryCount,
                                                                          const std::function<void()>& record) {
    if (queryCount == 0u || queryCount > kTimestampQueryCapacity) throw std::invalid_argument("multiframe timestamp query count");
    using Clock = std::chrono::steady_clock;
    const auto begin = Clock::now();
    Clock::time_point submitBegin = begin, waitBegin = begin;
    if (stageSink_) stageSink_(Stage::ChunkBegin, chunkCode, frameIndex);
    try {
        if (submissionInFlight_) {
            const VkResult prior = vkWaitForFences(device_, 1, &fence_, VK_TRUE, UINT64_MAX);
            submissionInFlight_ = false;
            check(prior, "multiframe prior fence");
        }
        check(vkResetCommandBuffer(command_, 0), "multiframe reset command buffer");
        executor_.beginBatch();
        if (stageSink_) stageSink_(Stage::RecordBegin, arena_.physicalImageBytes(), arena_.physicalBufferBytes());
        VkCommandBufferBeginInfo bi{};
        bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        check(vkBeginCommandBuffer(command_, &bi), "multiframe begin");
        if (timestampsSupported_) vkCmdResetQueryPool(command_, timestampPool_, 0u, queryCount);
        record();
        check(vkEndCommandBuffer(command_), "multiframe end");
        if (stageSink_) stageSink_(Stage::RecordEnd, arena_.physicalImageBytes(), arena_.physicalBufferBytes());
        VkSubmitInfo si{};
        si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        si.commandBufferCount = 1;
        si.pCommandBuffers = &command_;
        // One-shot cross-queue edge (e.g. prior-queue writes to borrowed
        // inputs before a multiframe queue takes over). Consumed once.
        // NB: stage/semaphore must be locals: pWaitSemaphores must stay
        // valid through submit_, so they cannot alias the cleared member.
        VkSemaphore initialWait = initialWait_;
        VkPipelineStageFlags waitStage = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
        initialWait_ = VK_NULL_HANDLE;
        if (initialWait != VK_NULL_HANDLE) {
            si.waitSemaphoreCount = 1;
            si.pWaitSemaphores = &initialWait;
            si.pWaitDstStageMask = &waitStage;
        }
        check(vkResetFences(device_, 1, &fence_), "multiframe reset fence");
        if (stageSink_) stageSink_(Stage::SubmitBegin, arena_.physicalImageBytes(), arena_.physicalBufferBytes());
        submitBegin = Clock::now();
        submit_(si, fence_);
        submissionInFlight_ = true;
        waitBegin = Clock::now();
        if (stageSink_) stageSink_(Stage::SubmitEnd, arena_.physicalImageBytes(), arena_.physicalBufferBytes());
        if (stageSink_)
            stageSink_(Stage::FenceWaitBegin, arena_.physicalImageBytes(), arena_.physicalBufferBytes());
        const VkResult executed = vkWaitForFences(device_, 1, &fence_, VK_TRUE, UINT64_MAX);
        submissionInFlight_ = false;
        if (stageSink_) stageSink_(Stage::FenceWaitEnd, arena_.physicalImageBytes(), arena_.physicalBufferBytes());
        check(executed, "multiframe execute");
    } catch (const std::exception& e) {
        throw std::runtime_error("multiframe chunk=" + std::to_string(chunkCode) +
                                 " frame=" + std::to_string(frameIndex) + ": " + e.what());
    }
    if (stageSink_) stageSink_(Stage::ChunkEnd, chunkCode, frameIndex);
    std::vector<double> gpuIntervals;
    if (timestampsSupported_ && queryCount > 1u) {
        std::array<std::uint64_t, kTimestampQueryCapacity> values{};
        check(vkGetQueryPoolResults(device_, timestampPool_, 0u, queryCount, queryCount * sizeof(values[0]),
                                    values.data(), sizeof(values[0]), VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT),
              "multiframe timestamp results");
        gpuIntervals.reserve(queryCount - 1u);
        for (std::uint32_t i = 1u; i < queryCount; ++i) {
            gpuIntervals.push_back(double(values[i] - values[i - 1u]) * double(timestampPeriodNs_) / 1.0e6);
        }
    }
    const auto end = Clock::now();
    const auto ms = [](Clock::duration d) { return std::chrono::duration<double, std::milli>(d).count(); };
    const double wall = ms(end - begin);
    ++chunkStats_.chunkCount;
    chunkStats_.chunkWallMs += wall;
    chunkStats_.chunkRecordMs += ms(submitBegin - begin);
    chunkStats_.chunkSubmitMs += ms(waitBegin - submitBegin);
    chunkStats_.chunkWaitMs += ms(end - waitBegin);
    for (const double g : gpuIntervals) chunkStats_.chunkGpuMs += g;
    return std::pair<double, std::vector<double>>(wall, std::move(gpuIntervals));
}
void AndroidBurstCoordinator::recordTimestamp(std::uint32_t query) {
    if (timestampsSupported_)
        vkCmdWriteTimestamp(command_, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, timestampPool_, query);
}
bool AndroidBurstCoordinator::recordRawHotPx(const ArenaImage& healed, VkImageView rawView,
                                             const RawNormalization& norm) {
    if (!rawHotPxActive()) return false;
    if (!rawView || healed.view == VK_NULL_HANDLE) return false;
    RawHotPxPc pc{};
    pc.width = std::int32_t(width_);
    pc.height = std::int32_t(height_);
    pc.cfa = static_cast<std::uint32_t>(merge_.cfa);
    for (int p = 0; p < 4; ++p) {
        pc.black[p] = norm.blackByPhase[std::size_t(p)];
        pc.white[p] = norm.whiteLevel;
    }
    pc.model[0] = merge_.rawHotPxNoise;
    pc.model[1] = merge_.rawHotPxSigma;
    pc.model[2] = 1.0f + (merge_.rawHotPxProfileValid ? 2.0f : 0.0f);  // bit0 enabled, bit1 profileValid
    for (int c = 0; c < 3; ++c) {
        pc.profileA[c] = merge_.rawHotPxA[std::size_t(c)];
        pc.profileB[c] = merge_.rawHotPxB[std::size_t(c)];
    }
    executor_.record(command_, ShaderId::RawHotPx,
                     {{ImageBinding{0u, rawView, VK_IMAGE_LAYOUT_GENERAL},
                       ImageBinding{1u, healed.view, VK_IMAGE_LAYOUT_GENERAL}},
                      {}},
                     &pc, sizeof(pc), ((width_ + 1u) / 2u + 7u) / 8u, ((height_ + 1u) / 2u + 7u) / 8u, 1u);
    computeWriteBarrier(command_);
    return true;
}
// Burst noise estimation: fits the noise profile from the reference and a neighbouring frame (flat static blocks). Sets
// merge_.sensorNoiseProfile on success; the caller restores merge_ afterwards. Returns whether a fit was used.
bool AndroidBurstCoordinator::estimateNoiseFromBurst(const std::vector<BurstFrame>& frames, std::uint32_t ref,
                                                     const FrameLoad& frameLoad, BurstStageTimings& timings) {
    const auto timestamp = [&](std::uint32_t query) { recordTimestamp(query); };
    bool noiseEstimated = false;
    lastPairGain_ = {1.0f, 1.0f, 1.0f, 1.0f};
    lastPairOffset_ = {};
    lastPairRegistered_ = false;
    companionGainSample_ = 1.0f;
    if (merge_.estimateNoiseFromBurst && frames.size() >= 2) {
        const std::uint32_t neighbour = ref + 1u < frames.size() ? ref + 1u : ref - 1u;
        if (frameLoad) frameLoad(neighbour);
        const std::uint32_t blocksX = (width_ + kNoiseBlockSize - 1u) / kNoiseBlockSize;
        const std::uint32_t blocksY = (height_ + kNoiseBlockSize - 1u) / kNoiseBlockSize;
        ensureHostBuffer(noiseStats_, VkDeviceSize(blocksX) * blocksY * kNoiseBlockFloats * sizeof(float));
        NoiseEstimatePc pc{};
        for (std::size_t s = 0; s < 4u; ++s) {
            pc.referenceBlack[s] = frames[ref].parameters.normalization.blackByPhase[s];
            pc.neighbourBlack[s] = frames[neighbour].parameters.normalization.blackByPhase[s];
            pc.neighbourGain[s] = 1.0f;
            pc.neighbourOffset[s] = 0.0f;
        }
        pc.referenceWhite = frames[ref].parameters.normalization.whiteLevel;
        pc.neighbourWhite = frames[neighbour].parameters.normalization.whiteLevel;
        pc.width = std::int32_t(width_);
        pc.height = std::int32_t(height_);
        pc.blocksX = std::int32_t(blocksX);
        // Exposure and pair registration: hybrid DCG burst only. A same-mode burst measures noise on two frames of one
        // transfer curve, so the difference is noise already and the original single pass is what it used.
        if (merge_.mixedModeBurst) {
            // Exposure first: AE may still be settling, and a pure exposure ratio is known from metadata, so it never
            // needs the second pass. This is what the merge already does to its companions (exposureGain).
            const float exposure = exposureGain(frames, ref, neighbour);
            for (std::size_t s = 0; s < 4u; ++s) pc.neighbourGain[s] = exposure;
        } else {
            for (std::size_t s = 0; s < 4u; ++s) {
                pc.neighbourGain[s] = 1.0f;
                pc.neighbourOffset[s] = 0.0f;
            }
        }
        const auto runPass = [&] {
            const auto timing = executeChunk(2u, neighbour, 2u, [&] {
                timestamp(0u);
                executor_.record(command_, ShaderId::NoiseEstimate,
                                 {{{0u, frames[ref].raw.view}, {1u, frames[neighbour].raw.view}},
                                  {{2u, noiseStats_.buffer}}},
                                 &pc, sizeof(pc), blocksX, blocksY, 1u);
                VkMemoryBarrier toHost{};
                toHost.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
                toHost.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
                toHost.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
                vkCmdPipelineBarrier(command_, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1,
                                     &toHost, 0, nullptr, 0, nullptr);
                timestamp(1u);
            });
            timings.noiseEstimateMs += timing.second.empty() ? timing.first : timing.second.front();
        };
        runPass();
        // Hybrid DCG burst only: bandwidth is symmetric but the transfer curves are not — a mode-1 base opposite a
        // mode-6 companion has a DCG knee that is not an exposure ratio, so part of the measured "difference" is signal.
        // Register the pair on its flat blocks and redo the pass with the residual affine, so the difference is noise
        // again. A same-mode burst keeps the original single pass.
        bool registered = false;
        if (merge_.mixedModeBurst) {
            const PairAffine affine = fitPairAffine(static_cast<const float*>(noiseStats_.mapped), blocksX * blocksY);
            for (std::uint32_t s = 0; s < 4u; ++s) {
                if (!affine.fitted[s]) continue;
                if (std::fabs(affine.gain[s] - 1.0f) < 1.0e-3f && std::fabs(affine.offset[s]) < 1.0e-5f) continue;
                pc.neighbourGain[s] *= affine.gain[s];
                pc.neighbourOffset[s] = affine.offset[s];
                registered = true;
            }
            if (registered) runPass();
        }
        for (std::uint32_t s = 0; s < 4u; ++s) {
            lastPairGain_[s] = pc.neighbourGain[s];
            lastPairOffset_[s] = pc.neighbourOffset[s];
        }
        lastPairRegistered_ = registered;
        const auto fit = fitBurstNoise(static_cast<const float*>(noiseStats_.mapped), blocksX * blocksY);
        if (fit) {
            merge_.sensorNoiseProfile = fit->profile;
            merge_.highSignalNoiseProfile.reset();
            merge_.noiseKneeBySite.fill(0.0f);
            noiseEstimated = true;
        }
    }
    return noiseEstimated;
}
BurstRunResult AndroidBurstCoordinator::run(const std::vector<BurstFrame>& frames, std::uint32_t ref,
                                            FrameConsumed frameConsumed, FrameLoad frameLoad, bool livePreview) {
    std::lock_guard<std::mutex> runLock(runMutex_);
    if (!device_ || !arenaReady_ || frames.size() < 2 || ref >= frames.size())
        throw std::invalid_argument("multiframe burst: invalid run");
    if (frames[ref].raw.ref.width != width_ || frames[ref].raw.ref.height != height_)
        throw std::invalid_argument("multiframe burst: RAW geometry mismatch");
    // Chunk codes are stable trace ABI for device diagnostics. Companion work
    // deliberately remains split at scheduling boundaries so preview submits can
    // interleave on the shared graphics queue. Alignment is additionally split
    // per coarse-to-fine level (chunk 11 repeats): a whole companion's
    // alignment holds the GPU for ~35ms, starving 30/60fps preview, while a
    // single level holds it for ~1-20ms. Recorded commands are unchanged.
    // 1=reference, 11=prepare/alignment, 12=kernel/stats,
    // 13=robustness, 14=accumulate, 20=finalize.
    chunkStats_ = {};
    if (algorithm_ == MergeAlgorithm::Rexture) return runRexture(frames, ref, frameConsumed, frameLoad, livePreview);
    return runHdrPlusFrequency(frames, ref, frameConsumed, frameLoad);
}
BurstRunResult AndroidBurstCoordinator::runRexture(const std::vector<BurstFrame>& frames, std::uint32_t ref,
                                                   const FrameConsumed& frameConsumed, const FrameLoad& frameLoad, bool livePreview) {
    // The journal loader replaces the entire RAW view, including its geometry, on the prefetch thread.
    for (const auto& frame : frames) {
        if (frame.raw.ref.width != width_ || frame.raw.ref.height != height_)
            throw std::invalid_argument("multiframe burst: RAW geometry mismatch");
    }
    if (frameLoad) frameLoad(ref);
    using Clock = std::chrono::steady_clock;
    const auto runBegin = Clock::now();
    BurstStageTimings timings{};
    timings.initializeMs = pendingInitializeMs_;
    const auto gpuOrWall = [](const ChunkTiming& t) { return t.second.empty() ? t.first : t.second.front(); };
    // The burst-fitted noise profile (when it fits) replaces the configured one for this run only.
    struct RestoreMerge {
        rawr::raw_merge_common::Config& target;
        rawr::raw_merge_common::Config saved;
        ~RestoreMerge() { target = saved; }
    } restoreMerge{merge_, merge_};
    const bool noiseFitted = estimateNoiseFromBurst(frames, ref, frameLoad, timings);
    // An external alignment anchor (Hybrid Rexture): the DCG burst is aligned to the full-size base, and no frame of the
    // burst is special — every one of them is accumulated.
    const bool anchored = alignmentReference_.view != VK_NULL_HANDLE;
    const AnchoredDefaults anchoredDefault = anchored ? makeAnchoredDefault(alignmentReference_) : AnchoredDefaults{};
    // Large frames: the next companion (journal read, staging copy, upload and its fence wait, ~100 ms at 50 MP) loads on a
    // worker while the GPU merges the current one, instead of between the chunks. One frame more is resident. The loader
    // is only ever called by one thread at a time: this one up to here (the base and the noise neighbour), then the worker,
    // which starts with the first companion while the base frame is prepared.
    const bool prefetchEnabled = frameLoad && rexturePrefetchEnabled(width_, height_);
    std::future<void> prefetch;
    std::uint32_t prefetchIndex = UINT32_MAX;
    if (prefetchEnabled) {
        const std::uint32_t first = anchored ? 0u : (ref == 0u ? 1u : 0u);
        if (first < frames.size()) {
            prefetchIndex = first;
            prefetch = std::async(std::launch::async, [&frameLoad, first] { frameLoad(first); });
        }
    }
    // Scalar noise model: the mean of the four CFA-site pairs (the alignment convention), else the configured pair.
    rawr::raw_merge_rexture_gpu::Config config{};
    config.cfa = static_cast<rawr::raw_merge_rexture_gpu::CfaPattern>(static_cast<std::uint32_t>(merge_.cfa));
    config.noiseAlpha = merge_.noiseAlpha;
    config.noiseBeta = merge_.noiseBeta;
    if (merge_.sensorNoiseProfile) {
        const auto& n = *merge_.sensorNoiseProfile;
        config.noiseAlpha = .25f * (n.slopeBySite[0] + n.slopeBySite[1] + n.slopeBySite[2] + n.slopeBySite[3]);
        config.noiseBeta = .25f * (n.offsetBySite[0] + n.offsetBySite[1] + n.offsetBySite[2] + n.offsetBySite[3]);
    }
    config.whiteBalance = anchored ? anchoredDefault.whiteBalance : frames[ref].parameters.whiteBalance;
    config.burstFrames = float(frames.size());
    config.detailRestore = rextureDetailRestore_;
    config.movingRestore = rextureMovingRestore_;
    config.lumaBand0Target = rextureLumaBand0Target_;
    RextureRecorder recorder(arena_, executor_, config);
    // RAWR_REXTURE_PROFILE: GPU time per dispatch group (timestamps after each group), per-chunk wall time and the host time
    // between chunks, printed at the end. Never set in production.
    const bool profile = std::getenv("RAWR_REXTURE_PROFILE") != nullptr;
    std::map<std::string, double> profGpu;
    double wallInChunks = 0.0, gpuInChunks = 0.0, hostLoad = 0.0;
    std::uint32_t chunkCount = 0;
    const auto profiled = [&](std::uint32_t code, std::uint32_t frame, std::uint32_t marks, const std::function<void()>& rec) {
        ++chunkCount;
        if (!profile) return gpuOrWall(executeChunk(code, frame, 2u, [&] {
            recordTimestamp(0u);
            rec();
            recordTimestamp(1u);
        }));
        std::vector<const char*> names;
        std::uint32_t q = 0;
        recorder.setMark([&](const char* n) {
            names.push_back(n);
            recordTimestamp(++q);
        });
        const auto t = executeChunk(code, frame, marks + 1u, [&] {
            recordTimestamp(0u);
            rec();
        });
        recorder.setMark({});
        double gpu = 0.0;
        for (std::size_t k = 0; k < t.second.size() && k < names.size(); ++k) {
            profGpu[names[k]] += t.second[k];
            gpu += t.second[k];
        }
        wallInChunks += t.first;
        gpuInChunks += gpu;
        return gpu > 0.0 ? gpu : t.first;
    };
    const bool initializeLayouts = !layoutsInitialized_;
    const std::uint32_t fitMark = rextureDetailRestore_ ? 1u : 0u;  // the detail fit's own profiling marks
    // Healed raw views (vkdt hotpx): the base's raw is healed once into
    // rx_raw_hotpx_ref; each companion into rx_raw_hotpx_a/b before prepare and
    // kept for its accumulate/fitMotion.
    const ArenaImage& hotPxBase = arena_.image("rx_raw_hotpx_ref");
    const VkImageView baseRawView = anchored ? alignmentReference_.view : frames[ref].raw.view;
    VkImageView healedBaseView = baseRawView;
    std::vector<VkImageView> healedCompanion(frames.size(), VK_NULL_HANDLE);
    timings.referencePrepareMs = profiled(1u, ref, 3u + fitMark, [&] {
        if (initializeLayouts) arena_.recordInitializeLayouts(command_);
        recorder.recordBurstClear(command_);
        if (recordRawHotPx(hotPxBase, baseRawView,
                           anchored ? anchoredDefault.parameters.normalization : frames[ref].parameters.normalization))
            healedBaseView = hotPxBase.view;
        recorder.recordPrepare(command_, true, healedBaseView,
                               anchored ? alignmentReference_.parameters : frames[ref].parameters);
    });
    if (initializeLayouts) layoutsInitialized_ = true;
    if (rextureObserver_) rextureObserver_("base_prepare", ref, arena_);
    timings.referenceStatsMs = profiled(2u, ref, rextureDebug_ ? 5u : 4u, [&] {
        recorder.recordBaseKernel(command_, rextureDebug_);
        recorder.recordBaseTiles(command_);
    });
    if (rextureObserver_) rextureObserver_("base_kernel", ref, arena_);
    // Fallback demosaic of the base: production runs it strip by strip inside the final pass; the verification build runs it
    // once on the whole frame here so that it can be dumped.
    if (rextureDebug_) {
        // Anchored: frames[ref] is an ordinary frame, and the debug demosaic is of the anchor, which is already prepared.
        const bool demosaicRef = !anchored && frames[ref].raw.view != alignmentReference_.view;
        if (demosaicRef) {
            timings.referenceStatsMs += profiled(3u, ref, 6u, [&] {
                recorder.recordBaseDemosaic(command_, healedBaseView, frames[ref].parameters);
            });
            if (rextureObserver_) rextureObserver_("base_demosaic", ref, arena_);
        }
    }
    bool samePairLevels = true;  // pair accumulation needs one black / white level set for the burst
    for (const auto& fr : frames) {
        const auto& target = anchored ? alignmentReference_.parameters : frames[ref].parameters;
        samePairLevels = samePairLevels && fr.parameters.normalization.whiteLevel == target.normalization.whiteLevel &&
                         fr.parameters.normalization.blackByPhase == target.normalization.blackByPhase;
    }
    // Anchored: frames[ref] is an ordinary frame, so every loop must visit it (the skip below is about the reference).
    if (anchored) samePairLevels = false;
    // AE may still be settling while the ZSL ring fills: every companion is scaled to the base's exposure, as in the HDR+ path.
    const auto gainOf = [&](std::uint32_t i) {
        return anchored ? exposureGainTo(frames[i].exposure, anchoredDefault.exposure) : exposureGain(frames, ref, i);
    };
    int pending = -1;  // first frame of a pair waiting for its partner (production path)
    std::uint32_t companions = 0;
    for (std::uint32_t i = 0; i < frames.size(); ++i) {
        if (!anchored && i == ref) continue;
        const auto loadBegin = Clock::now();
        if (prefetch.valid() && prefetchIndex == i) {
            prefetch.get();  // rethrows a load failure here, as the synchronous load would
            prefetchIndex = UINT32_MAX;
        } else if (frameLoad) {
            frameLoad(i);
        }
        hostLoad += std::chrono::duration<double, std::milli>(Clock::now() - loadBegin).count();
        if (prefetchEnabled) {
            std::uint32_t next = i + 1u;
            if (!anchored && next == ref) ++next;
            if (next < frames.size()) {
                prefetchIndex = next;
                prefetch = std::async(std::launch::async, [&frameLoad, next] { frameLoad(next); });
            }
        }
        if (rextureObserver_) {
            // Verification build: one submission per stage group so every stage can be dumped.
            const ArenaImage& healed = arena_.image("rx_raw_hotpx_a");
            timings.companionPrepareMs += profiled(11u, i, 3u, [&] {
                if (recordRawHotPx(healed, frames[i].raw.view, frames[i].parameters.normalization))
                    healedCompanion[i] = healed.view;
                recorder.recordPrepare(command_, false,
                                       healedCompanion[i] ? healedCompanion[i] : frames[i].raw.view,
                                       frames[i].parameters, gainOf(i));
            });
            const VkImageView rawView = healedCompanion[i] ? healedCompanion[i] : frames[i].raw.view;
            rextureObserver_("companion_prepare", i, arena_);
            for (std::uint32_t level = 0; level < 4u; ++level)
                timings.alignmentMs += profiled(11u, i, RextureRecorder::alignmentMarks(level), [&] {
                    recorder.recordAlignmentLevel(command_, level, rextureDebug_);
                });
            rextureObserver_("companion_align", i, arena_);
            timings.robustnessMs += profiled(13u, i, 1u + fitMark, [&] {
                recorder.recordRobustness(command_, rextureDebug_);
                recorder.recordFitMotion(command_, rawView, frames[i].parameters, gainOf(i));
            });
            rextureObserver_("companion_robust", i, arena_);
            timings.accumulationMs += profiled(14u, i, 1u, [&] {
                recorder.recordAccumulate(command_, rawView, frames[i].parameters, rextureDebug_, gainOf(i));
            });
        } else if (!samePairLevels) {
            const ArenaImage& healed = arena_.image("rx_raw_hotpx_a");
            timings.companionPrepareMs += profiled(11u, i, 3u + recorder.levelMarks(0) + recorder.levelMarks(1) + recorder.levelMarks(2), [&] {
                if (recordRawHotPx(healed, frames[i].raw.view, frames[i].parameters.normalization))
                    healedCompanion[i] = healed.view;
                recorder.recordPrepare(command_, false,
                                       healedCompanion[i] ? healedCompanion[i] : frames[i].raw.view,
                                       frames[i].parameters, gainOf(i));
                for (std::uint32_t level = 0; level < 3u; ++level) recorder.recordAlignmentLevel(command_, level, false);
            });
            const VkImageView rawView = healedCompanion[i] ? healedCompanion[i] : frames[i].raw.view;
            timings.alignmentMs += profiled(11u, i, 3u + 1u + fitMark, [&] {
                recorder.recordAlignmentLevel(command_, 3u, false);
                recorder.recordRobustness(command_, false);
                recorder.recordFitMotion(command_, rawView, frames[i].parameters, gainOf(i));
            });
            timings.accumulationMs += profiled(14u, i, 1u, [&] {
                recorder.recordAccumulate(command_, rawView, frames[i].parameters, false, gainOf(i));
            });
        } else {
            // Three submissions per companion (a submission costs ~1.4 ms of GPU idle on Adreno, and the preview needs a gap
            // at least every ~25 ms): prepare + coarse alignment (~15 ms), finest level + robustness (~20 ms), accumulate
            // (~24 ms, one dispatch).
            // Companions are accumulated in pairs: the per-pixel state is read and written once per two frames. The first
            // of a pair waits (its raw stays pinned) while the second is prepared and aligned.
            const std::uint32_t slot = pending < 0 ? 0u : 1u;  // pairing is only used when every frame shares the levels
            const ArenaImage& healed = arena_.image(slot == 0u ? "rx_raw_hotpx_a" : "rx_raw_hotpx_b");
            const std::uint32_t kMarks1 = 3u + recorder.levelMarks(0) + recorder.levelMarks(1) + recorder.levelMarks(2);
            timings.companionPrepareMs += profiled(11u, i, kMarks1, [&] {
                if (recordRawHotPx(healed, frames[i].raw.view, frames[i].parameters.normalization))
                    healedCompanion[i] = healed.view;
                recorder.recordPrepare(command_, false,
                                       healedCompanion[i] ? healedCompanion[i] : frames[i].raw.view,
                                       frames[i].parameters, gainOf(i));
                for (std::uint32_t level = 0; level < 3u; ++level) recorder.recordAlignmentLevel(command_, level, false);
            });
            const VkImageView rawView = healedCompanion[i] ? healedCompanion[i] : frames[i].raw.view;
            timings.alignmentMs += profiled(11u, i, 3u + 1u + fitMark, [&] {
                recorder.recordAlignmentLevel(command_, 3u, false, slot);
                recorder.recordRobustness(command_, false, slot);
                recorder.recordFitMotion(command_, rawView, frames[i].parameters, gainOf(i), slot);
            });
            if (pending < 0) {
                pending = static_cast<int>(i);
                continue;
            }
            const VkImageView pendingRaw = healedCompanion[static_cast<std::size_t>(pending)]
                                              ? healedCompanion[static_cast<std::size_t>(pending)]
                                              : frames[pending].raw.view;
            timings.accumulationMs += profiled(14u, i, 1u, [&] {
                recorder.recordAccumulatePair(command_, pendingRaw, rawView, frames[i].parameters,
                                              gainOf(static_cast<std::uint32_t>(pending)), gainOf(i));
            });
            ++companions;
            if (frameConsumed) frameConsumed(static_cast<std::uint32_t>(pending));
            pending = -1;
        }
        ++companions;
        if (frameConsumed) frameConsumed(i);
    }
    if (pending >= 0) {  // odd companion count: the last frame alone
        const auto i = static_cast<std::uint32_t>(pending);
        const VkImageView rawView =
            healedCompanion[i] ? healedCompanion[i] : frames[i].raw.view;
        timings.accumulationMs += profiled(14u, i, 1u, [&] {
            recorder.recordAccumulate(command_, rawView, frames[i].parameters, false, gainOf(i));
        });
        ++companions;
        if (frameConsumed) frameConsumed(i);
    }
    if (rextureObserver_) rextureObserver_("companions_done", ref, arena_);
    // Anchored: the fallback demosaic reads the anchor itself (the binned full-size base), matching recordPrepare(base),
    // so the donor's low-frequency colour sits in the same pose as the full-size merge.
    const VkImageView finalizeRaw = healedBaseView;
    const MultiframeFrameParameters& finalizeParams =
        anchored ? anchoredDefault.parameters : frames[ref].parameters;
    if (!livePreview || rextureDebug_) {
        const auto marks = RextureRecorder::finalizeMarks(height_, rextureDebug_, config.detailRestore,
                                                          config.movingRestore);
        timings.finalizeMs = profiled(20u, ref, marks, [&] {
            recorder.recordFinalize(command_, finalizeRaw, finalizeParams, rextureDebug_);
        });
    } else {
        // A single full-image finalization can hold the GPU for several preview frames.
        // Fence each dependent group so pending preview work can run between them.
        timings.finalizeMs = profiled(20u, ref, RextureRecorder::finalImageMarks(height_, false), [&] {
            recorder.recordFinalImage(command_, finalizeRaw, finalizeParams, false);
        });
        timings.finalizeMs += profiled(20u, ref, 1u, [&] { recorder.recordGrainPass(command_); });
        const std::uint32_t restoreMarks = (config.detailRestore ? 2u : 0u) + (config.movingRestore ? 1u : 0u);
        if (restoreMarks > 0u) {
            timings.finalizeMs += profiled(20u, ref, restoreMarks, [&] {
                recorder.recordRestoration(command_, finalizeRaw, finalizeParams);
            });
        }
    }
    if (profile) {
        std::fprintf(stderr, "rexture_profile companions=%u chunks=%u gpu_ms=%.2f chunk_wall_ms=%.2f frame_load_ms=%.2f stages:",
                     companions, chunkCount, gpuInChunks, wallInChunks, hostLoad);
        for (const auto& kv : profGpu) std::fprintf(stderr, " %s=%.2f", kv.first.c_str(), kv.second);
        std::fprintf(stderr, "\n");
    }
    if (rextureObserver_) rextureObserver_("final", ref, arena_);
    timings.totalMs = std::chrono::duration<double, std::milli>(Clock::now() - runBegin).count();
    timings.chunkCount = chunkStats_.chunkCount;
    timings.chunkWallMs = chunkStats_.chunkWallMs;
    timings.chunkRecordMs = chunkStats_.chunkRecordMs;
    timings.chunkSubmitMs = chunkStats_.chunkSubmitMs;
    timings.chunkWaitMs = chunkStats_.chunkWaitMs;
    timings.chunkGpuMs = chunkStats_.chunkGpuMs;
    const auto& out = arena_.image("linear_output");
    BurstRunResult result{};
    result.referenceIndex = ref;
    result.frameCount = std::uint32_t(frames.size());
    result.output = out.image;
    result.outputView = out.view;
    result.outputFormat = out.format;
    result.outputExtent = out.extent;
    {
        const auto& support = arena_.image("rx_support");
        result.supportImage = support.image;
        result.supportView = support.view;
        result.supportExtent = support.extent;
    }
    result.physicalImageBytes = arena_.physicalImageBytes();
    result.physicalBufferBytes = arena_.physicalBufferBytes();
    result.submissionCount = 1u + companions;
    result.resourcesReused = resourcesReused_;
    result.pipelineCacheReused = pipelineCacheReused_;
    result.timings = timings;
    result.noiseEstimated = noiseFitted;
    if (noiseFitted) result.estimatedNoise = *merge_.sensorNoiseProfile;
    // The anchor is for one run only; the next burst supplies its own.
    alignmentReference_ = AlignmentReference{};
    return result;
}
BurstRunResult AndroidBurstCoordinator::runHdrPlusFrequency(const std::vector<BurstFrame>& frames, std::uint32_t ref,
                                                            const FrameConsumed& frameConsumed,
                                                            const FrameLoad& frameLoad) {
    // Four passes revisit every companion: all frames stay resident.
    if (frameLoad)
        for (std::uint32_t i = 0; i < frames.size(); ++i) frameLoad(i);
    // Four half-tile-shifted passes. Companions are aligned in pass 0 only
    // (align-once, default) or re-aligned on each pass's padding (upstream).
    // Chunk codes: 1=pass reference, 11=companion prepare/alignment,
    // 14=frequency merge, 15=pass finish, 20=finalize. Ring frames are
    // consumed only after the last pass.
    using Clock = std::chrono::steady_clock;
    const auto runBegin = Clock::now();
    BurstStageTimings timings{};
    timings.initializeMs = pendingInitializeMs_;
    const auto gpuOrWall = [](const ChunkTiming& t) { return t.second.empty() ? t.first : t.second.front(); };
    const auto geometry = rawr::raw_merge_hdrplus_gpu::makeFrequencyGeometry(width_, height_, hdrplus_);
    HdrPlusFrequencyRecorder recorder(arena_, executor_, hdrplus_, geometry);
    // Noise model for the displacement statistic: the burst-fitted profile when it fits (as the Rexture merge does),
    // else the configured one; converted from normalized units to the merge's raw units. The fit also goes to the result,
    // for the JPEG chroma denoise.
    bool noiseFitted = false;
    rawr::raw_merge_common::CfaNoiseProfile fittedNoise{};
    {
        struct RestoreMerge {
            rawr::raw_merge_common::Config& target;
            rawr::raw_merge_common::Config saved;
            ~RestoreMerge() { target = saved; }
        } restoreMerge{merge_, merge_};
        noiseFitted = estimateNoiseFromBurst(frames, ref, frameLoad, timings);
        if (noiseFitted && merge_.sensorNoiseProfile) fittedNoise = *merge_.sensorNoiseProfile;
        std::array<float, 4> alpha{merge_.noiseAlpha, merge_.noiseAlpha, merge_.noiseAlpha, merge_.noiseAlpha};
        std::array<float, 4> beta{merge_.noiseBeta, merge_.noiseBeta, merge_.noiseBeta, merge_.noiseBeta};
        if (merge_.sensorNoiseProfile) {
            if (merge_.mixedModeBurst) {
                // Hybrid DCG burst only: per site, not the mean. Its RGBA channels are the 2x2 cell's sites
                // (hdrq_to_rgba) and the chroma sites are noisier than the greens. Collapsing them under-estimates chroma
                // and keeps the reference's own chroma noise in bins the companions should otherwise win.
                alpha = merge_.sensorNoiseProfile->slopeBySite;
                beta = merge_.sensorNoiseProfile->offsetBySite;
            } else {
                // Standard HDR+ Quality: one scalar for all four sites, exactly as before the hybrid work.
                const auto& n = *merge_.sensorNoiseProfile;
                const float meanSlope =
                    .25f * (n.slopeBySite[0] + n.slopeBySite[1] + n.slopeBySite[2] + n.slopeBySite[3]);
                const float meanOffset =
                    .25f * (n.offsetBySite[0] + n.offsetBySite[1] + n.offsetBySite[2] + n.offsetBySite[3]);
                alpha = {meanSlope, meanSlope, meanSlope, meanSlope};
                beta = {meanOffset, meanOffset, meanOffset, meanOffset};
            }
        }
        const auto& norm = frames[ref].parameters.normalization;
        const float black = .25f * (norm.blackByPhase[0] + norm.blackByPhase[1] + norm.blackByPhase[2] + norm.blackByPhase[3]);
        const float range = std::max(1.0f, norm.whiteLevel - black);
        std::array<float, 4> slope{}, offset{};
        for (std::uint32_t i = 0; i < 4u; ++i) {
            slope[i] = alpha[i] * range;
            offset[i] = beta[i] * range * range;
        }
        recorder.setNoise(slope, offset);
    }
    {
        std::vector<float> gains(frames.size(), 1.0f);
        for (std::uint32_t i = 0; i < frames.size(); ++i) gains[i] = exposureGain(frames, ref, i);
        // Code-space normalization, hybrid DCG burst only. The merge works in raw code units (hdrp_prepare has no white
        // level), so two frames whose code ranges differ by a factor are not comparable: hdrq_mismatch then measures a
        // uniform fractional difference that no amount of noise modelling explains. The hybrid path hits exactly that —
        // the binned base is rebased to white 4092 / black 256 by applyReducedRawMetadata while the DCG companions report
        // white 16383 / black 1024 — so every tile's displacement statistic saturates and effectiveFrames collapses to 1.
        // Scale each companion's black-subtracted range onto the reference's, which is what hdrp_prepare's `gain` does.
        // A same-mode burst shares one white level, so the ratio is 1 and the standard merge is untouched.
        if (merge_.mixedModeBurst) {
            const auto& refNorm = frames[ref].parameters.normalization;
            const float refBlack = .25f * (refNorm.blackByPhase[0] + refNorm.blackByPhase[1] + refNorm.blackByPhase[2] +
                                           refNorm.blackByPhase[3]);
            const float refRange = std::max(1.0f, refNorm.whiteLevel - refBlack);
            for (std::uint32_t i = 0; i < frames.size(); ++i) {
                if (i == ref) continue;
                const auto& n = frames[i].parameters.normalization;
                const float b = .25f * (n.blackByPhase[0] + n.blackByPhase[1] + n.blackByPhase[2] + n.blackByPhase[3]);
                const float range = std::max(1.0f, n.whiteLevel - b);
                gains[i] *= refRange / range;
            }
        }
        // Report one companion's gain before the vector is moved into the recorder.
        for (std::uint32_t i = 0; i < frames.size(); ++i)
            if (i != ref) {
                companionGainSample_ = gains[i];
                break;
            }
        recorder.setExposureNormalization(std::move(gains));
    }
    const std::size_t pairs = std::min<std::size_t>(merge_.hotPixels.size() / 2u, 1u << 20);
    if (pairs > 0u) {
        ensureHostBuffer(hotPixels_, VkDeviceSize(pairs) * 2u * sizeof(std::int32_t));
        std::memcpy(hotPixels_.mapped, merge_.hotPixels.data(), pairs * 2u * sizeof(std::int32_t));
        recorder.alignment().setHotPixels(hotPixels_.buffer, std::uint32_t(pairs));
    }
    const auto frameCount = std::uint32_t(frames.size());
    for (std::uint32_t i = 0; i < frameCount; ++i)
        if (frames[i].raw.ref.width != width_ || frames[i].raw.ref.height != height_)
            throw std::invalid_argument("multiframe burst: RAW geometry mismatch");
    std::vector<std::uint32_t> order;
    for (std::uint32_t i = 0; i < frameCount; ++i)
        if (i != ref) order.push_back(i);
    // Gate-statistics diagnostic: debug.rawr.hdrp_gate_stats=1 (see the dump below).
    bool gateStats = false;
    if (const char* v = std::getenv("RAWR_HDRP_GATE_STATS")) gateStats = v[0] != '0';
#ifdef __ANDROID__
    {
        char prop[PROP_VALUE_MAX] = {};
        if (__system_property_get("debug.rawr.hdrp_gate_stats", prop) > 0) gateStats = prop[0] != '0';
    }
#endif
    const std::uint32_t firstCompanion = order.empty() ? UINT32_MAX : order.front();
    // Gate diagnostic results (copied to the result at the end).
    std::uint32_t gateTiles = 0, gateGatedTiles = 0;
    float gateZMean = 0.0f, gateZMin = 0.0f, gateZMax = 0.0f;
    float gateMismatchMean = 0.0f, gateMismatchMin = 0.0f, gateMismatchMax = 0.0f;
    std::uint32_t companions = 0;
    float effectiveFrames = 0.0f;
    std::vector<float> tileSupport;
    std::uint32_t tileSupportWidth = 0, tileSupportHeight = 0;
    float tileSupportFull = 0.0f;
    for (std::uint32_t pass = 0; pass < 4u; ++pass) {
        recorder.beginPass(pass);
        const bool initializeLayouts = !layoutsInitialized_;
        timings.referencePrepareMs += gpuOrWall(executeChunk(1u, ref, 2u, [&] {
            recordTimestamp(0u);
            if (initializeLayouts) arena_.recordInitializeLayouts(command_);
            const ArenaImage& healed = arena_.image("hdrp_raw_hotpx_ref");
            const VkImageView refRaw = recordRawHotPx(healed, frames[ref].raw.view, frames[ref].parameters.normalization)
                                           ? healed.view
                                           : frames[ref].raw.view;
            recorder.recordReference(command_, refRaw, frames[ref].parameters.normalization);
            recordTimestamp(1u);
        }));
        if (initializeLayouts) layoutsInitialized_ = true;
        for (const std::uint32_t i : order) {
            // Aligning passes: prepare + coarse levels, then the finest level
            // (+ shift store) as its own submission. One submission held the
            // GPU ~70 ms per companion on Adreno and dropped preview frames.
            // Other passes: only the padded frame.
            const bool aligns = recorder.alignsThisPass();
            double alignMs = 0.0;
            if (aligns) {
                alignMs += gpuOrWall(executeChunk(11u, i, 2u, [&] {
                    recordTimestamp(0u);
                    const ArenaImage& healed = arena_.image("hdrp_raw_hotpx_comp");
                    const VkImageView compRaw =
                        recordRawHotPx(healed, frames[i].raw.view, frames[i].parameters.normalization)
                            ? healed.view
                            : frames[i].raw.view;
                    recorder.recordCompanionAlignCoarse(command_, compRaw, frames[i].parameters.normalization, i);
                    recordTimestamp(1u);
                }));
                alignMs += gpuOrWall(executeChunk(11u, i, 2u, [&] {
                    recordTimestamp(0u);
                    recorder.recordCompanionAlignFinest(command_, i);
                    recordTimestamp(1u);
                }));
            } else {
                alignMs = gpuOrWall(executeChunk(11u, i, 2u, [&] {
                    recordTimestamp(0u);
                    const ArenaImage& healed = arena_.image("hdrp_raw_hotpx_comp");
                    const VkImageView compRaw =
                        recordRawHotPx(healed, frames[i].raw.view, frames[i].parameters.normalization)
                            ? healed.view
                            : frames[i].raw.view;
                    recorder.recordCompanionAlign(command_, compRaw, frames[i].parameters.normalization, i);
                    recordTimestamp(1u);
                }));
            }
            (aligns ? timings.alignmentMs : timings.companionPrepareMs) += alignMs;
            const bool profile = std::getenv("RAWR_HDRP_PROFILE") != nullptr;
            // Query order: 0 start, 1 warp, [2 mismatch when profiling], then fft, norm, merge.
            const auto mergeTiming = executeChunk(14u, i, profile ? 6u : 5u, [&] {
                recordTimestamp(0u);
                recorder.recordCompanionMerge(command_, frameCount, i, [&](std::uint32_t k) {
                    if (k == 5u) {
                        if (profile) recordTimestamp(2u);  // mismatch boundary, profiling only
                    } else {
                        recordTimestamp(profile && k >= 2u ? k + 1u : k);
                    }
                });
                recordTimestamp(profile ? 5u : 4u);
            });
            double mergeMs = mergeTiming.first;
            if (!mergeTiming.second.empty()) {
                mergeMs = 0.0;
                for (const double ms : mergeTiming.second) mergeMs += ms;
            }
            timings.accumulationMs += mergeMs;
            // Diagnostic (debug.rawr.hdrp_gate_stats=1): dump the gate's view of the first companion, pass 0, so a burst
            // whose companions are all rejected can be diagnosed. A zmap near/above kGateHigh (2.6) over the whole frame
            // means the difference is not read as noise anywhere (reference scale/registration); a few bad tiles mean
            // alignment. Kept behind a property and the first companion only: it costs a readback of two tile maps.
            if (gateStats && pass == 0u && i == firstCompanion) {
                const auto tiles = recorder.tileCount();
                const VkDeviceSize bytes = VkDeviceSize(tiles.first) * tiles.second * sizeof(float);
                ensureHostBuffer(gateZmap_, bytes);
                ensureHostBuffer(gateMismatch_, bytes);
                executeChunk(33u, i, 2u, [&] {
                    recordTimestamp(0u);
                    recorder.recordGateStatsCopy(command_, gateZmap_.buffer, gateMismatch_.buffer);
                    recordTimestamp(1u);
                });
                check(vkWaitForFences(device_, 1, &fence_, VK_TRUE, UINT64_MAX), "multiframe gate stats fence");
                const auto* z = static_cast<const float*>(gateZmap_.mapped);
                const auto* m = static_cast<const float*>(gateMismatch_.mapped);
                const std::size_t count = std::size_t(tiles.first) * tiles.second;
                if (z && m && count > 0u) {
                    double zSum = 0, mSum = 0;
                    float zMin = z[0], zMax = z[0], mMin = m[0], mMax = m[0];
                    std::size_t gated = 0;  // tiles past kGateLow, i.e. where companions start being rejected
                    for (std::size_t t = 0; t < count; ++t) {
                        zSum += z[t];
                        mSum += m[t];
                        zMin = std::min(zMin, z[t]);
                        zMax = std::max(zMax, z[t]);
                        mMin = std::min(mMin, m[t]);
                        mMax = std::max(mMax, m[t]);
                        if (z[t] >= 1.6f) ++gated;
                    }
                    gateTiles = std::uint32_t(count);
                    gateGatedTiles = std::uint32_t(gated);
                    gateZMean = float(zSum / double(count));
                    gateZMin = zMin;
                    gateZMax = zMax;
                    gateMismatchMean = float(mSum / double(count));
                    gateMismatchMin = mMin;
                    gateMismatchMax = mMax;
                }
            }
            if (profile && mergeTiming.second.size() == 5u)
                std::fprintf(stderr, "hdrq_profile pass=%u frame=%u warp=%.3f mismatch=%.3f fft=%.3f norm=%.3f merge=%.3f\n",
                             pass, i, mergeTiming.second[0], mergeTiming.second[1], mergeTiming.second[2],
                             mergeTiming.second[3], mergeTiming.second[4]);
            if (pass == 3u) {
                ++companions;
                if (frameConsumed) frameConsumed(i);
            }
        }
        if (pass == 3u) {
            const auto tiles = recorder.tileCount();
            const VkDeviceSize bytes = VkDeviceSize(tiles.first) * tiles.second * sizeof(float);
            ensureHostBuffer(effectiveFrames_, bytes);
            executeChunk(32u, ref, 2u, [&] {
                recordTimestamp(0u);
                recorder.recordEffectiveFramesCopy(command_, effectiveFrames_.buffer);
                recordTimestamp(1u);
            });
            check(vkWaitForFences(device_, 1, &fence_, VK_TRUE, UINT64_MAX), "multiframe effective frames fence");
            submissionInFlight_ = false;
            const auto* acc = static_cast<const float*>(effectiveFrames_.mapped);
            double inverse = 0.0;
            const std::size_t count = std::size_t(tiles.first) * tiles.second;
            for (std::size_t t = 0; t < count; ++t) inverse += 1.0 / (1.0 + double(std::max(acc[t], 0.0f)));
            effectiveFrames = count ? float(double(count) / inverse) : 0.0f;
            // Keep the tile map itself for the detail injection: 1 + frames merged is the support the gate left there.
            if (acc && count > 0u) {
                tileSupport.resize(count);
                for (std::size_t t = 0; t < count; ++t) tileSupport[t] = 1.0f + std::max(acc[t], 0.0f);
                tileSupportWidth = tiles.first;
                tileSupportHeight = tiles.second;
                tileSupportFull = float(frameCount);
            }
        }
        timings.finalizeMs += gpuOrWall(executeChunk(15u, ref, 2u, [&] {
            recordTimestamp(0u);
            recorder.recordPassFinish(command_, frameCount);
            recordTimestamp(1u);
        }));
    }
    timings.finalizeMs += gpuOrWall(executeChunk(20u, ref, 2u, [&] {
        recordTimestamp(0u);
        recorder.recordFinalize(command_);
        recordTimestamp(1u);
    }));
    timings.totalMs = std::chrono::duration<double, std::milli>(Clock::now() - runBegin).count();
    timings.chunkCount = chunkStats_.chunkCount;
    timings.chunkWallMs = chunkStats_.chunkWallMs;
    timings.chunkRecordMs = chunkStats_.chunkRecordMs;
    timings.chunkSubmitMs = chunkStats_.chunkSubmitMs;
    timings.chunkWaitMs = chunkStats_.chunkWaitMs;
    timings.chunkGpuMs = chunkStats_.chunkGpuMs;
    const auto& out = arena_.image("hdrp_output");
    const auto& cfa = arena_.image("hdrp_cfa");
    BurstRunResult result{};
    result.referenceIndex = ref;
    result.frameCount = frameCount;
    result.output = out.image;
    result.outputView = out.view;
    result.outputFormat = out.format;
    result.outputExtent = out.extent;
    result.physicalImageBytes = arena_.physicalImageBytes();
    result.physicalBufferBytes = arena_.physicalBufferBytes();
    result.submissionCount = 4u * (2u + companions * 2u) + 1u;
    result.resourcesReused = resourcesReused_;
    result.pipelineCacheReused = pipelineCacheReused_;
    result.timings = timings;
    result.cfaImage = cfa.image;
    result.cfaView = cfa.view;
    result.tileSupport = std::move(tileSupport);
    result.tileSupportWidth = tileSupportWidth;
    result.tileSupportHeight = tileSupportHeight;
    result.tileSupportFull = tileSupportFull;
    result.noiseEstimated = noiseFitted;
    if (noiseFitted) result.estimatedNoise = fittedNoise;
    result.noisePairGain = lastPairGain_;
    result.noisePairOffset = lastPairOffset_;
    result.noisePairRegistered = lastPairRegistered_;
    result.companionGainSample = companionGainSample_;
    result.gateTiles = gateTiles;
    result.gateGatedTiles = gateGatedTiles;
    result.gateZMean = gateZMean;
    result.gateZMin = gateZMin;
    result.gateZMax = gateZMax;
    result.gateMismatchMean = gateMismatchMean;
    result.gateMismatchMin = gateMismatchMin;
    result.gateMismatchMax = gateMismatchMax;
    result.effectiveFrames = effectiveFrames;
    return result;
}
void AndroidBurstCoordinator::releaseScratch() noexcept {
    if (device_ && fence_ && submissionInFlight_) {
        (void)vkWaitForFences(device_, 1, &fence_, VK_TRUE, UINT64_MAX);
        submissionInFlight_ = false;
    }
    destroyHostBuffers();
    arena_.reset();
    arenaReady_ = false;
    layoutsInitialized_ = false;
    resourcesReused_ = false;
    pendingInitializeMs_ = 0.0;
}
void AndroidBurstCoordinator::reset() noexcept {
    std::lock_guard<std::mutex> lock(initMutex_);
    resetLocked();
}
void AndroidBurstCoordinator::resetLocked() noexcept {
    if (device_ && fence_ && submissionInFlight_) {
        (void)vkWaitForFences(device_, 1, &fence_, VK_TRUE, UINT64_MAX);
        submissionInFlight_ = false;
    }
    resetInfraLocked();
    arena_.reset();
    queueFamily_ = width_ = height_ = 0;
    arenaReady_ = false;
    layoutsInitialized_ = false;
    submissionInFlight_ = false;
    resourcesReused_ = false;
    pipelineCacheReused_ = false;
    pendingInitializeMs_ = 0.0;
    submit_ = {};
    stageSink_ = {};
}
}  // namespace rawr::raw_gpu_pipeline
