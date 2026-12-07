#include "capture/multiframe/mfsr/MergeProcessor.h"

#include <stdexcept>

#include "capture/multiframe/CpuAlignPolicy.h"
#include "capture/multiframe/CpuFlowAligner.h"
#include "capture/multiframe/MergeExposure.h"
#include "capture/multiframe/MultiframeQueueHelpers.h"
#include "diagnostics/logging/NativeLog.h"
namespace rawrcam::capture::multiframe {
rawr::raw_gpu_pipeline::BurstRunResult MergeProcessor::run(
    vulkan::VulkanContext& context, rawr::raw_gpu_pipeline::AndroidBurstCoordinator& coordinator, FrozenBurst& burst,
    uint32_t width, uint32_t height, uint32_t cfa, const MultiframeTuning& tuning, bool dumpRzslRequested,
    const rawr::raw_gpu_pipeline::AndroidBurstCoordinator::Submit& queueSubmit,
    const rawr::raw_gpu_pipeline::AndroidBurstCoordinator::Submit& mergeSubmit) {
    const bool useMfQueue = context.hasMultiframeQueue();
    // The noise model is fitted from the burst; the merges read only the CFA, the burst fit switch and the hot pixels.
    rawr::raw_merge_common::Config mergeConfig{};
    mergeConfig.cfa = static_cast<rawr::raw_merge_common::CfaPattern>(cfa);
    mergeConfig.estimateNoiseFromBurst = true;
    mergeConfig.hotPixels = burst.referenceMetadata.hotPixelMap;
    auto stageSink = rawrcam::capture::multiframe::makeTraceStageSink();
    // One Rexture window holds ~72 bytes of arena per pixel. The job splits larger frames into strips of at most
    // kRextureMaxPixels; a window above it is refused, which takes the existing failure path (base frame out, capture kept).
    if (tuning.mergeAlgorithm == kMergeAlgorithmRexture && std::uint64_t(width) * height > kRextureMaxPixels)
        throw std::runtime_error("Rexture: merge window above kRextureMaxPixels");
    // Captures journaled by older builds with a removed merge algorithm (super-resolution, HDR+, HDR+ Bracketed) are not
    // merged: the failure path outputs the base frame and keeps the capture.
    if (tuning.mergeAlgorithm != kMergeAlgorithmRexture && tuning.mergeAlgorithm != kMergeAlgorithmHdrPlusQuality)
        throw std::runtime_error("unsupported merge algorithm " + std::to_string(tuning.mergeAlgorithm));
    const auto algorithm = tuning.mergeAlgorithm == kMergeAlgorithmRexture
                               ? rawr::raw_gpu_pipeline::MergeAlgorithm::Rexture
                               : rawr::raw_gpu_pipeline::MergeAlgorithm::HdrPlusFrequency;
    // Per-frame exposure from the (journaled) metadata: both merges scale every companion to the reference exposure
    // (AE may still be settling across the ring).
    if (burst.metadata.size() == burst.frames.size())
        for (std::size_t i = 0; i < burst.frames.size(); ++i)
            burst.frames[i].exposure = float(linearExposure(burst.metadata[i]) * 1.0e-6);
    rawr::raw_merge_hdrplus_gpu::Config hdrplusConfig{};
    // Strength and tile size are fixed (Config defaults); the journaled tuning slots are reserved.
    coordinator.setRextureDetailRestore(tuning.rextureDetailRestore != 0);
    std::optional<std::uint32_t> firstLongFrame;
    const auto longCount = tuning.rextureLongFrameCount;
    if (tuning.mergeAlgorithm == kMergeAlgorithmRexture && longCount > 0u && longCount <= kMaxRextureLongFrames &&
        burst.frames.size() == burst.metadata.size() && burst.frames.size() >= longCount + 2u) {
        const auto normalCount = burst.frames.size() - longCount;
        if (burst.referenceIndex < normalCount &&
            std::all_of(burst.metadata.begin() + normalCount, burst.metadata.end(), [&](const auto& longer) {
                return usableRextureLongFrame(burst.metadata[burst.referenceIndex], longer);
            }))
            firstLongFrame = static_cast<std::uint32_t>(normalCount);
    }
    coordinator.setRextureShadowWeighting(firstLongFrame.has_value(), firstLongFrame);
    coordinator.initialize(context.physicalDevice(), context.device(), context.queueFamily(), mergeSubmit, width,
                           height, stageSink, mergeConfig, algorithm, hdrplusConfig);
    ScopedSemaphore mfStartSem(context.device(), useMfQueue);
    if (useMfQueue) {
        // Empty signal ordered after all prior queue-0 work (decodes, base
        // readback); the first merge chunk waits on it. No host wait needed.
        VkSemaphore bridgeSem = mfStartSem.get();
        VkSubmitInfo bridge{};
        bridge.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        bridge.signalSemaphoreCount = 1;
        bridge.pSignalSemaphores = &bridgeSem;
        queueSubmit(bridge, VK_NULL_HANDLE);
        coordinator.setInitialWaitSemaphore(bridgeSem);
    }
    LOGI("MULTIFRAME_QUEUE mode=%s lowpri=%d", useMfQueue ? "dualq" : "singleq",
         context.multiframeQueueLowPriority() ? 1 : 0);
    // CPU alignment (trial): frames whose flow the CPU has finished skip the GPU alignment.
    struct ClearExternalFlow {
        rawr::raw_gpu_pipeline::AndroidBurstCoordinator& coordinator;
        ~ClearExternalFlow() { coordinator.setExternalFlow({}, {}); }
    } clearExternalFlow{coordinator};
    const std::shared_ptr<CpuFlowAligner> cpuFlow = burst.cpuFlow;
    if (cpuFlow && algorithm == rawr::raw_gpu_pipeline::MergeAlgorithm::Rexture && !burst.loadFrame)
        coordinator.setExternalFlow([cpuFlow](float alpha, float beta) { cpuFlow->begin(alpha, beta); },
                                    [cpuFlow](std::uint32_t frame, std::uint32_t gridW, std::uint32_t gridH) {
                                        return cpuFlow->fetch(frame, gridW, gridH);
                                    });
    else
        coordinator.setExternalFlow({}, {});
    auto result = coordinator.run(
        burst.frames, burst.referenceIndex,
        [&burst, dumpRzslRequested](std::uint32_t index) {
            if (!dumpRzslRequested && burst.snapshot && index < burst.frames.size() && index != burst.referenceIndex &&
                (!burst.pinsMayRelease || burst.pinsMayRelease())) {
                burst.snapshot->release(burst.frames[index].raw.ref.frameId);
            }
            // Journal-backed: the companion's image goes once merged.
            if (burst.releaseFrame && index != burst.referenceIndex) burst.releaseFrame(index);
        },
        burst.loadFrame ? rawr::raw_gpu_pipeline::AndroidBurstCoordinator::FrameLoad(
                              [&burst](std::uint32_t index) { burst.loadFrame(index); })
                        : rawr::raw_gpu_pipeline::AndroidBurstCoordinator::FrameLoad{},
        burst.snapshot != nullptr);

    if (cpuFlow) {
        const auto stats = cpuFlow->stats();
        LOGI("MULTIFRAME_CPU_ALIGN cpuFrames=%u gpuFrames=%u referenceMs=%.1f prepareMs=%.1f alignMs=%.1f waitMs=%.1f",
             stats.cpuFrames, stats.gpuFrames, stats.referenceMs, stats.prepareMs, stats.alignMs, stats.waitMs);
        burst.cpuAlignedFrames = int(stats.cpuFrames);
        burst.gpuAlignedFrames = int(stats.gpuFrames);
        burst.cpuFlow.reset();  // the journal keeps its own reference until it has read the last frame
    }
    // What the GPU's own alignment cost per companion and megapixel: the CPU-alignment gate learns it from the companions the GPU
    // aligned (a handful at least; frames the CPU supplied are not in it).
    if (algorithm == rawr::raw_gpu_pipeline::MergeAlgorithm::Rexture && result.timings.gpuAlignedCompanions >= 3u &&
        burst.referenceIndex < burst.frames.size()) {
        const auto& extent = burst.frames[burst.referenceIndex].raw.ref;
        const double megapixels = double(extent.width) * double(extent.height) / 1.0e6;
        if (megapixels > 0.0)
            CpuAlignPolicy::instance().recordGpuAlignment(result.timings.gpuAlignedMs / double(result.timings.gpuAlignedCompanions) /
                                                          megapixels);
    }
    return result;
}
}  // namespace rawrcam::capture::multiframe
