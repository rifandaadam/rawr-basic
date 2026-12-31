#include "capture/multiframe/mfsr/MfsrCaptureJob.h"
#include "diagnostics/timing/CaptureStageTimer.h"

#include <android/log.h>
#include <sys/system_properties.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <thread>
#include <tuple>
#include <utility>

#include "capture/multiframe/MergeExposure.h"
#include "capture/multiframe/MergeArenaEstimate.h"
#include "capture/multiframe/MergedEdgeCrop.h"
#include "capture/multiframe/hybrid_detail/HybridDetailGpu.h"
#include "capture/multiframe/hybrid_detail/HybridDetailPlan.h"
#include "capture/multiframe/chroma_transfer/ChromaTransferGpu.h"
#include "capture/multiframe/RawBurstUpload.h"
#include "rawr/vk/OwnedImage.h"
#include "capture/multiframe/MultiframeDescription.h"
#include "capture/multiframe/MultiframeQueueHelpers.h"
#include "capture/multiframe/RzslCaptureWriter.h"
#include "capture/multiframe/StripMerge.h"
#include "capture/multiframe/StripBlendGpu.h"
#include "capture/multiframe/luma_denoise/LumaDenoiseGpu.h"
#include "capture/multiframe/luma_demosaic/LumaDemosaicGpu.h"
#include "capture/multiframe/mfsr/MergeProcessor.h"
#include "capture/persistence/AcquiredRawJournal.h"
#include "capture/persistence/CaptureJob.h"
#include "capture/persistence/FrameRecipe.h"
#include "capture/persistence/ProcessingRecipe.h"
#include "capture/single/SingleFrameCaptureContextBuilder.h"
#include "capture/single/SingleFrameCaptureDevelop.h"
#include "capture/single/StillEdgeCrop.h"
#include "color/ColorMath.h"
#include "color/FilmExposure.h"
#include "color/WhiteBalance.h"
#include "develop/DevelopContextBuilder.h"
#include "develop/demosaic/AmazeStillProcessor.h"
#include "develop/demosaic/DualStillProcessor.h"
#include "develop/demosaic/RcdStillProcessor.h"
#include "develop/highlight/LensShadingMapSnapshot.h"
#include "develop/render/StillImageRenderer.h"
#include "diagnostics/logging/RuntimeTraceRecorder.h"
#include "encoding/dng/DngCaptureWriter.h"
#include "encoding/SoftwareName.h"
#include "encoding/jpeg/JpegPublicDescription.h"
#include "encoding/jpeg/JpegCaptureWriter.h"
#include "encoding/jpeg/JpegLensMetadata.h"
#include "encoding/jpeg/JpegTimingsFormat.h"
#include "encoding/rzsl/RzslBundleSink.h"
#include "geometry/CfaPattern.h"
#include "geometry/OrientationTransform.h"
#include "geometry/RawGeometry.h"
#include "imaging/RawSnapshot.h"
#include "rawr/raw_gpu_pipeline/AndroidBurstCoordinator.h"
#include "rawr/raw_gpu_pipeline/ReplayMetadata.h"
#include "rawr/raw_multiframe_output/MultiframeOutputAdapter.h"
#include "rawr/zsl_codec/ZslCodec.h"
#include "rawr/zsl_ring/RawImageRing.h"
#include "rawr/zsl_ring/ZslRing.h"

namespace rawrcam::capture::multiframe {
namespace {
constexpr const char* kTag = "RawrCamNative";
// Whole-frame merge window. The arena is laid out for the window, so this
// threshold bounds the per-window arena (~3.40 GiB HDR+ / ~3.4 GiB Rexture at
// 56 MP, ~0.77 / ~1.26 GiB at 12.5 MP). It is not a memory budget by itself.
constexpr std::uint64_t kStripMergePixels = 56'000'000;
static_assert(kRextureMaxPixels >= kStripMergePixels, "a strip window must fit a Rexture merge");
// Smallest window the memory plan will choose: below it the overlap re-merged by every strip costs more than it saves.
constexpr std::uint64_t kMinStripPixels = 16'000'000;
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, kTag, __VA_ARGS__)
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, kTag, __VA_ARGS__)

void vkCheck(VkResult r, const char* what) {
    if (r != VK_SUCCESS) {
        throw std::runtime_error(std::string(what) + " VkResult=" + std::to_string(r));
    }
}

// `debug.rawr.hybrid_detail=0` turns the 50 MP detail injection off (A/B against
// the plain 12.5 MP merge); `debug.rawr.hybrid_detail_lambda` overrides the fit strength.
HybridDetailPlan hybridDetailPlanFor(const FrozenBurst& burst, bool stripMerge) {
    char value[PROP_VALUE_MAX] = {};
    bool enabled = true;
    if (__system_property_get("debug.rawr.hybrid_detail", value) > 0) enabled = std::strcmp(value, "0") != 0;
    value[0] = '\0';
    float lambda = kHybridDetailDefaultLambda;
    if (__system_property_get("debug.rawr.hybrid_detail_lambda", value) > 0) {
        char* end = nullptr;
        const float parsed = std::strtof(value, &end);
        if (end && end != value) lambda = parsed;  // unparsable keeps the default
    }
    return planHybridDetail(burst.hybridSupport, burst.hybridFullJournal || !burst.hybridFullFrames.empty(), enabled,
                            stripMerge, lambda);
}

// /proc MemAvailable; 0 when unreadable (callers log it, never gate on 0).
std::uint64_t readMemAvailableBytes() {
    std::ifstream in("/proc/meminfo");
    std::string key, unit;
    std::uint64_t kb = 0;
    while (in >> key >> kb >> unit)
        if (key == "MemAvailable:") return kb * 1024u;
    return 0;
}

}  // namespace

void MfsrCaptureJob::run() noexcept {
    const std::uint64_t requestId = work_->requestId;
    diagnostics::CaptureStageTimer jobTiming("burst_process_and_outputs", requestId);
    const std::string baseName = work_->baseDng.displayName, mergedName = work_->mergedDng.displayName,
                      jpegName = work_->mergedJpeg.output.displayName;
    const bool wantBase = work_->baseDng.outputFd.valid(), wantMerged = work_->mergedDng.outputFd.valid(),
               wantJpeg = work_->jpegRequested;
    Published published;
    std::string error;
    try {
        runStages(published);
        return;
    } catch (const std::exception& e) {
        error = std::string("multiframe_job_failed: ") + e.what();
    } catch (...) {
        error = "multiframe_job_failed";
    }
    LOGE("MULTIFRAME_JOB_FAIL requestId=%llu %s", static_cast<unsigned long long>(requestId), error.c_str());
    // Unwinding closed every output descriptor the stages still held.
    const std::string prefix = std::to_string(requestId) + "\t0\t";
    try {
        if (wantBase && !published.base) context_.dngBox.push(prefix + baseName + "\t" + error);
        if (wantMerged && !published.merged) context_.dngBox.push(prefix + mergedName + "\t" + error);
        if (wantJpeg && !published.jpeg) context_.jpegBox.push(prefix + jpegName + "\t" + error + "\t0");
    } catch (...) {
        LOGE("MULTIFRAME_JOB_FAIL completions not published requestId=%llu", static_cast<unsigned long long>(requestId));
    }
}

void MfsrCaptureJob::runStages(Published& published) {
    auto& ctx = context_;
    auto& work = work_;
    const std::uint64_t requestId = work->requestId;
    auto job = std::move(work->capture);
    // Merging on the live frames while the journal is written: the capture (and its ring pins) must outlive the
    // journal writer, so wait for it on every exit path, before `job` goes.
    struct DurableGuard {
        std::function<void()> wait;
        ~DurableGuard() {
            if (wait) wait();
        }
    } durableGuard{work->awaitDurable};
    auto baseDng = std::move(work->baseDng);
    auto mergedDng = std::move(work->mergedDng);
    auto mergedJpeg = std::move(work->mergedJpeg);
    // Raw hot-pixel suppression settings (vkdt hotpx) as the JPEG recipe carries them.
    rawr::raw_hotpx::Params rawHotPx{};
    rawHotPx.enabled = mergedJpeg.develop.hotPixelSuppressionEnabled;
    rawHotPx.noise = mergedJpeg.develop.hotPixelNoise;
    rawHotPx.sigma = mergedJpeg.develop.hotPixelSigma;
    if (rawHotPx.enabled)
        LOGI("MULTIFRAME_RAW_HOTPX requestId=%llu noise=%.4f sigma=%.2f", static_cast<unsigned long long>(requestId),
             rawHotPx.noise, rawHotPx.sigma);
    // A burst too large for one merge arena (vivo 200 MP: ~8 GB) merges in
    // overlapping strips the size of a 50 MP merge, stitched on the CPU.
    // DNG only: the merged CFA never exists on the GPU whole.
    // The window follows the memory the phone has right now: a frame whose arena (plus its resident frames) fits
    // merges whole at full speed, one that does not is split into the tallest windows that do. The arena is sized
    // by the window geometry, not the frame count, so splitting is the only lever that shortens it. A 12 GB 17U at
    // 8160x6144 needs ~3.8 GB with ~2.8 GB available and was killed. debug.rawr.strip_mp (16..56 MP) overrides.
    const auto residentFrames = [&](std::uint32_t rows) -> std::size_t {
        if (!job) return 0;
        if (!job->loadFrame || work->tuning.mergeAlgorithm == kMergeAlgorithmHdrPlusQuality) return job->frames.size();
        // Rexture holds the base, up to two companions for accumulation, and optionally one frame ahead.
        const unsigned companions = rawr::raw_gpu_pipeline::rexturePrefetchEnabled(ctx.rawWidth, rows) ? 3u : 2u;
        // The noise fit loads the base's neighbour before the first pair. It stays resident until its turn.
        const unsigned noiseNeighbour = job->referenceIndex >= companions ? 1u : 0u;
        return std::min<std::size_t>(job->frames.size(), 1u + companions + noiseNeighbour);
    };
    std::uint64_t memAvailable = readMemAvailableBytes();
    std::uint64_t stripPixels = kStripMergePixels;
    const char* stripReason = "whole";
    {
        char value[PROP_VALUE_MAX] = {};
        // debug.rawr.mem_avail_mb (256..65536) replaces the measured MemAvailable in the plan only, to exercise the
        // memory-fit choice on a phone with plenty of memory. The merge still runs on the real memory.
        if (__system_property_get("debug.rawr.mem_avail_mb", value) > 0) {
            const long mb = std::atol(value);
            if (mb >= 256 && mb <= 65536) memAvailable = std::uint64_t(mb) * 1024u * 1024u;
        }
        value[0] = '\0';
        const int mp = __system_property_get("debug.rawr.strip_mp", value) > 0 ? std::atoi(value) : 0;
        if (mp >= 16 && mp <= 56) {
            stripPixels = std::uint64_t(mp) * 1'000'000u;
            stripReason = "property";
        } else if (job && job->setRowWindow && memAvailable != 0) {
            // Merging next to the system's own working set: leave the rest of what is available to it, and to the
            // stitched frame and the develop/JPEG that follow the merge. The old 3/4-of-MemAvailable budget did not
            // reserve the develop, so a 50 MP whole merge (2930 MB arena + resident frames) was chosen while later
            // stages pushed a 12 GB phone into LMK.
            constexpr std::uint64_t kDevelopReserveBytes = 768ull * 1024u * 1024u;
            const std::uint64_t budget =
                memAvailable > kDevelopReserveBytes ? memAvailable - kDevelopReserveBytes : 0u;
            const std::uint64_t fit = memoryFitStripPixels(
                ctx.rawWidth, ctx.rawHeight, kStripMergePixels, kMinStripPixels, budget, [&](std::uint32_t rows) {
                    return estimateMergeArenaBytes(ctx.rawWidth, rows, work->tuning.mergeAlgorithm) +
                           std::uint64_t(ctx.rawWidth) * rows * sizeof(std::uint16_t) * residentFrames(rows);
                });
            if (fit < kStripMergePixels) {
                stripPixels = fit;
                stripReason = "memory";
            }
        }
    }
    const auto strips = job && job->setRowWindow
                            ? stripWindows(ctx.rawWidth, ctx.rawHeight, stripPixels, 256, 128,
                                           /*balanced=*/std::strcmp(stripReason, "memory") == 0)
                            : std::vector<StripWindow>{};
    const bool stripMode = strips.size() > 1;
    const bool jpegRequested = work->jpegRequested && !stripMode;
    // A frame split only to fit memory (<= 56 MP) still gets its JPEG: the stitched CFA is on the CPU at full size and
    // develops like a single still once the arena is released. Larger frames (vivo 200 MP) stay DNG-only.
    const bool stripJpeg =
        stripMode && work->jpegRequested && std::uint64_t(ctx.rawWidth) * ctx.rawHeight <= kStripMergePixels;
    bool stripJpegPublished = !stripJpeg;
    // Rexture JPEG from its own RGB (setting "JPEG demosaic: Rexture native"); the DNG is the mosaic either way.
    const bool nativeRgb = work->tuning.mergeAlgorithm == kMergeAlgorithmRexture && jpegRequested &&
                           mergedJpeg.develop.multiframeNativeRgb;
    const bool dumpRzslRequested = work->dumpRzslRequested;
    {
        // Pre-merge footprint: the arena grows with the window geometry, and
        // HDR+ Quality keeps every journaled frame resident (Rexture
        // and HDR+ stream one companion). Logged so a device trace shows which
        // side of the limit a failed burst ran on.
        const std::uint32_t mergeRows = stripMode ? strips.front().rows : ctx.rawHeight;
        const std::uint64_t arenaEstimate = estimateMergeArenaBytes(ctx.rawWidth, mergeRows, work->tuning.mergeAlgorithm);
        const std::uint64_t frameBytes = std::uint64_t(ctx.rawWidth) * mergeRows * sizeof(std::uint16_t);
        LOGI("MULTIFRAME_MEMORY_PLAN raw=%ux%u mergeRows=%u frames=%zu strips=%zu stripMP=%.1f reason=%s "
             "arena1xMaxMB=%.0f residentFrameMB=%.0f availMB=%.0f",
             ctx.rawWidth, ctx.rawHeight, mergeRows, job->frames.size(), strips.size(), double(stripPixels) / 1e6,
             stripReason, double(arenaEstimate) / (1024.0 * 1024.0),
             double(frameBytes * residentFrames(mergeRows)) / (1024.0 * 1024.0), double(memAvailable) / (1024.0 * 1024.0));
    }
    // Both merges work on the RAW grid.
    const auto tuning = [&] {
        auto t = work->tuning;
        t.outputScale = 1.0f;
        return t;
    }();
    auto frozenTonemap = work->frozenTonemap;
    const auto baseFrameMode = work->baseFrameMode;
    const auto sharpnessScores = work->sharpnessScores;
    const double sharpnessMs = work->sharpnessMs;
    double baseReadMs = 0.0, projectMs = 0.0, rgbPrepMs = 0.0;
    auto wallMs = [](const std::chrono::steady_clock::time_point& t0) {
        return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    };
    // Shared EXIF inputs (capture settings; timings attach per file horizon).
    MultiframeTuningView tuningView{};
    tuningView.outputScale = tuning.outputScale;
    tuningView.mergeAlgorithm = tuning.mergeAlgorithm;
    tuningView.baseFrameMode = baseFrameMode;
    MultiframeOutputInfo outputInfo{};
    outputInfo.noiseProfile = "Burst (fitted per capture)";
    if (nativeRgb) outputInfo.jpegInput = "merged RGB (Rexture native, no re-demosaic)";
    outputInfo.demosaicLabel = "n/a";
    outputInfo.dualLabel = "n/a";
    outputInfo.fccSteps = mergedJpeg.develop.fccSteps;
    outputInfo.captureSharpenIterations = mergedJpeg.develop.captureSharpenIterations;
    outputInfo.lscEnabled = mergedJpeg.develop.lensShadingCorrectionEnabled;
    outputInfo.highlightReconstructionEnabled = mergedJpeg.develop.highlightReconstructionEnabled;
    outputInfo.highlightMethodLabel =
        rawrcam::encoding::highlightMethodLabel(mergedJpeg.develop.highlightReconstructionMethod);
    outputInfo.jpegQuality = mergedJpeg.output.quality;
    outputInfo.subsampling = rawrcam::encoding::jpeg::subsamplingLabel(mergedJpeg.output.subsampling);
    outputInfo.colorProfile = mergedJpeg.output.rendererDisplayName;
    const TonemapUiValues toneUi =
        rawrcam::encoding::jpeg::toneParametersFrom(frozenTonemap, mergedJpeg.develop.colorRenderProfile);
    MultiframeStageTimings mfStages{};
    mfStages.sharpnessMs = sharpnessMs;
    mfStages.baseSelectMs = work->baseSelectMs;
    mfStages.baseSelectFrames = work->baseSelectFrames;
    using rawr::raw_multiframe_output::MultiframeOutputAdapter;
    using rawrcam::develop::rendered::RenderedStillCompletion;
    using rawrcam::develop::rendered::RenderedStillContext;
    using rawrcam::develop::rendered::StillImageRenderer;
    using rawrcam::encoding::dng::DngCaptureWriter;
    using rawrcam::encoding::dng::DngWriteCompletion;
    using rawrcam::encoding::jpeg::JpegCaptureWriter;
    using rawrcam::encoding::jpeg::JpegWriteCompletion;
    using rawrcam::imaging::RawSnapshot;

    const std::string baseDisplayName = baseDng.displayName;
    const std::string mergedDisplayName = mergedDng.displayName;
    const std::string jpegDisplayName = mergedJpeg.output.displayName;
    auto publishDng = [&](const DngWriteCompletion& done) {
        __android_log_print(ANDROID_LOG_INFO, "RawrCamNative",
            "BURST_DNG_DONE requestId=%llu name=%s success=%d writeMs=%.1f fsyncMs=%.1f",
            static_cast<unsigned long long>(done.requestId), done.displayName.c_str(),
            done.success ? 1 : 0, done.writeMs, done.fsyncMs);
        std::ostringstream out;
        out << done.requestId << '\t' << (done.success ? 1 : 0) << '\t' << done.displayName << '\t' << done.error;
        ctx.dngBox.push(out.str());
        if (done.displayName == baseDisplayName) published.base = true;
        if (done.displayName == mergedDisplayName) published.merged = true;
    };
    const bool wantBase = baseDng.outputFd.valid(), wantMerged = mergedDng.outputFd.valid();
    auto failDng = [&](const std::string& displayName, const std::string& error) {
        if ((displayName == baseDisplayName && !wantBase) || (displayName == mergedDisplayName && !wantMerged)) return;
        DngWriteCompletion done{};
        done.requestId = requestId;
        done.displayName = displayName;
        done.error = error;
        publishDng(done);
    };
    auto publishJpeg = [&](const JpegWriteCompletion& done) {
        std::ostringstream out;
        out << done.requestId << '\t' << (done.success ? 1 : 0) << '\t' << done.displayName << '\t' << done.error
            << '\t' << (done.filmFallbackMemory ? 1 : 0);
        ctx.jpegBox.push(out.str());
        published.jpeg = true;
    };
    auto failJpeg = [&](const std::string& error) {
        JpegWriteCompletion done{};
        done.requestId = requestId;
        done.displayName = jpegDisplayName;
        done.error = error;
        publishJpeg(done);
    };
    if (stripMode && work->jpegRequested && !stripJpeg) {
        mergedJpeg.output.outputFd.reset();
        failJpeg("strip_merge_dng_only");
    }
    auto makeCaptured = [&](rawr::raw_multiframe_output::PackedRaw16 packed) {
        auto captured = std::make_shared<rawrcam::imaging::RawSnapshot>();
        captured->requestId = requestId;
        captured->timestampNs = job->referenceMetadata.timestampNs;
        captured->width = packed.width;
        captured->height = packed.height;
        captured->packedRowStrideBytes = packed.rowStrideBytes;
        captured->sourceRowStrideBytes = static_cast<int32_t>(packed.rowStrideBytes);
        captured->sourcePixelStrideBytes = static_cast<int32_t>(sizeof(std::uint16_t));
        captured->metadata = job->referenceMetadata;
        captured->colorState = job->referenceColor;
        captured->raw16 = std::move(packed.pixels);
        // Padded raw edges (lens profile image.cropEdges) leave the base,
        // merged and strip DNGs like a single still's. Only on the raw grid:
        // a super-resolved merge has no raw-edge coordinates.
        if (captured->width == ctx.rawWidth && captured->height == ctx.rawHeight)
            rawrcam::capture::keepCroppedEdges(*captured);
        return captured;
    };
    auto queueSubmit = [&](const VkSubmitInfo& info, VkFence fence) {
        vkCheck(ctx.vulkan.primaryQueue().submit(info, fence), "multiframe output queue submit");
    };
    // Merge compute targets the second same-family queue when present so
    // preview submits no longer wait behind whole merge chunks in one FIFO.
    // Same family => no queue-ownership transfers for any image.
    const bool useMfQueue = ctx.vulkan.hasMultiframeQueue();
    const VkQueue mfQueue = ctx.vulkan.multiframeQueue();
    auto mfQueueSubmit = [&](const VkSubmitInfo& info, VkFence fence) {
        vkCheck(ctx.vulkan.multiframeSubmission().submit(info, fence), "multiframe queue submit");
    };
    rawr::raw_gpu_pipeline::AndroidBurstCoordinator::Submit mergeSubmit = queueSubmit;
    if (useMfQueue) mergeSubmit = mfQueueSubmit;

    DngCaptureWriter baseWriter;
    DngCaptureWriter mergedWriter;
    bool baseStarted = false;
    bool mergedStarted = false;
    const bool baseRequested = baseDng.outputFd.valid();
    const bool mergedRequested = mergedDng.outputFd.valid();
    bool basePublished = !baseRequested;
    bool mergedPublished = !mergedRequested;
    bool jpegPublished = !jpegRequested;
    bool rzslDumpAttempted = false;
    // Noise is fitted from the burst at merge time; offline replay re-fits it
    // (--noise-source burst), so the replay record carries the legacy model.
    rawr::raw_merge_common::Config resolvedNoise{};
    auto dumpRzsl = [&]() {
        if (!dumpRzslRequested || rzslDumpAttempted) return;
        rzslDumpAttempted = true;
        const std::filesystem::path failedPath =
            std::filesystem::path(ctx.filesDir) / "rawrcam_zsl_bundle_latest.failed";
        std::error_code removeError;
        std::filesystem::remove(failedPath, removeError);
        try {
            std::ostringstream replayMetadata;
            replayMetadata << rawr::raw_gpu_pipeline::serializeReplayNoise(resolvedNoise) << "rawrReferenceIndex\t"
                           << job->referenceIndex << '\n'
                           << "rawrRawHotPx\t" << (rawHotPx.enabled ? 1 : 0) << ' ' << rawHotPx.noise << ' '
                           << rawHotPx.sigma << '\n'
                           << "rawrRextureDetailRestore\t" << (tuning.rextureDetailRestore ? 1 : 0) << '\n'
                           << "rawrRextureMovingRestore\t1\n";
            // Hybrid Rexture: the full-size (detail) frames live in the hybrid journal outside the ring. Hand them to
            // the RZSL writer so one bundle carries both the donor and the full-size burst for host replay.
            RzslHybridFullFrames hybridFrames;
            const RzslHybridFullFrames* hybridPtr = nullptr;
            if (job && job->hybridRoute == rawrcam::capture::multiframe::HybridRoute::Rexture &&
                job->hybridBaseMetadata.cameraContext) {
                const auto& baseMeta = job->hybridBaseMetadata;
                const auto& g = baseMeta.cameraContext->geometry;
                const std::uint32_t fullCount = job->hybridFullJournal
                                                    ? job->hybridFullCount
                                                    : static_cast<std::uint32_t>(job->hybridFullFrames.size());
                replayMetadata << "rawrHybridRoute\trexture\n"
                               << "rawrHybridBaseIndex\t" << job->hybridBaseIndex << '\n'
                               << "rawrHybridFullCount\t" << fullCount << '\n';
                if (fullCount > 0 && g.rawBufferWidth && g.rawBufferHeight) {
                    hybridFrames.width = g.rawBufferWidth;
                    hybridFrames.height = g.rawBufferHeight;
                    hybridFrames.count = fullCount;
                    hybridFrames.baseIndex = job->hybridBaseIndex;
                    hybridFrames.baseMetadata = baseMeta;
                    const std::size_t frameBytes =
                        std::size_t(g.rawBufferWidth) * g.rawBufferHeight * sizeof(std::uint16_t);
                    hybridFrames.readFrame = [&job, frameBytes](std::uint32_t index, std::vector<std::uint8_t>& out) {
                        if (job->hybridFullJournal) {
                            out.resize(frameBytes);
                            job->hybridFullJournal->readFrameInto(index, out.data());
                            return;
                        }
                        if (index >= job->hybridFullFrames.size() || !job->hybridFullFrames[index] ||
                            job->hybridFullFrames[index]->size() < frameBytes)
                            throw std::runtime_error("hybrid_frame_index_invalid");
                        out.assign(job->hybridFullFrames[index]->begin(),
                                   job->hybridFullFrames[index]->begin() + std::ptrdiff_t(frameBytes));
                    };
                    hybridPtr = &hybridFrames;
                }
            }
            writePostShutterRzsl(ctx.vulkan, ctx.queue0Mutex, ctx.filesDir, ctx.cfa, job->frames, job->metadata,
                                 sharpnessScores, replayMetadata.str(), hybridPtr);
            rawrcam::diagnostics::RuntimeTraceRecorder::instance().record(
                rawrcam::diagnostics::RuntimeTraceStage::ZslDumpComplete, 0, 0, -1, 0, 0,
                static_cast<uint32_t>(job->frames.size() + (hybridPtr ? hybridPtr->count : 0u)), 0);
        } catch (const std::exception& e) {
            std::ofstream failed(failedPath, std::ios::trunc);
            failed << e.what() << '\n';
            rawrcam::diagnostics::RuntimeTraceRecorder::instance().record(
                rawrcam::diagnostics::RuntimeTraceStage::ZslDumpFail, 0, 0, -1, 0, 0, 1u, 0);
            LOGE("POST_SHUTTER_RZSL_FAIL %s", e.what());
        }
    };
    MultiframeOutputAdapter outputAdapter;
    bool outputAdapterReady = false;
    const HybridDetailPlan hybridPlan = hybridDetailPlanFor(*job, stripMode);
    // Hybrid Rexture merges the DCG ring frames (mergeResult->frameCount) plus a few full-size frames (hybridFullCount);
    // the DNG/JPEG metadata says so explicitly ("4 + 17").
    const std::uint32_t hybridFullRes =
        job->hybridRoute == rawrcam::capture::multiframe::HybridRoute::Rexture ? job->hybridFullCount : 0u;
    // A hybrid burst's full-size base: its geometry comes from the base frame's own
    // metadata (the merge runs on the 2x binned support grid), and its pixels are
    // copied into the base DNG while the originals stay for the detail injection.
    const rawrcam::metadata::FrameMetadataSnapshot* hybridBaseMeta =
        hybridPlan.inject ? &job->hybridBaseMetadata : nullptr;
    const rawrcam::metadata::CameraContextMetadata* hybridBaseContext =
        hybridBaseMeta ? hybridBaseMeta->cameraContext.get() : nullptr;
    const std::uint32_t hybridBaseWidth = hybridBaseContext ? hybridBaseContext->geometry.rawBufferWidth : 0;
    const std::uint32_t hybridBaseHeight = hybridBaseContext ? hybridBaseContext->geometry.rawBufferHeight : 0;
    // The full-size frames live in a journal on disk (N x ~100 MB of RAM was too heavy). One frame at a time is read out
    // into a reused buffer; the fallback vector is kept for the case where the journal could not be created.
    const std::size_t hybridFrameBytes =
        hybridBaseWidth && hybridBaseHeight ? std::size_t(hybridBaseWidth) * hybridBaseHeight * sizeof(std::uint16_t) : 0;
    std::vector<std::uint8_t> hybridFrameBuffer;
    const auto readHybridFrame = [&](std::uint32_t index, std::uint8_t* destination) {
        if (!destination) throw std::runtime_error("hybrid_frame_null");
        if (job->hybridFullJournal) {
            job->hybridFullJournal->readFrameInto(index, destination);
            return;
        }
        if (index >= job->hybridFullFrames.size() || !job->hybridFullFrames[index] ||
            job->hybridFullFrames[index]->size() < hybridFrameBytes)
            throw std::runtime_error("hybrid_frame_index_invalid");
        std::memcpy(destination, job->hybridFullFrames[index]->data(), hybridFrameBytes);
    };
    const std::uint32_t hybridFullCount = job->hybridFullJournal ? job->hybridFullCount
                                                                : std::uint32_t(job->hybridFullFrames.size());
    // The base DNG is published like every output, only once the journal is durable. The journal is written while the
    // merge runs, so the base writer starts after the merge (or on the way out when the merge fails) instead of holding
    // the merge back until the journal is in.
    std::function<void()> startBaseDng;
    if (baseRequested && hybridPlan.inject && hybridBaseMeta && hybridBaseWidth && hybridBaseHeight &&
        hybridFullCount > 0 && job->hybridBaseIndex < hybridFullCount) try {
            const auto baseBegin = std::chrono::steady_clock::now();
            auto baseFrame = std::make_shared<rawrcam::imaging::RawSnapshot>();
            baseFrame->requestId = requestId;
            baseFrame->timestampNs = hybridBaseMeta->timestampNs;
            baseFrame->width = hybridBaseWidth;
            baseFrame->height = hybridBaseHeight;
            baseFrame->packedRowStrideBytes = hybridBaseWidth * sizeof(std::uint16_t);
            baseFrame->sourceRowStrideBytes = static_cast<int32_t>(baseFrame->packedRowStrideBytes);
            baseFrame->sourcePixelStrideBytes = static_cast<int32_t>(sizeof(std::uint16_t));
            baseFrame->metadata = *hybridBaseMeta;
            baseFrame->colorState = job->referenceColor;
            const std::size_t baseBytes =
                std::size_t(baseFrame->packedRowStrideBytes) * baseFrame->height;
            if (baseBytes != hybridFrameBytes) throw std::runtime_error("hybrid_base_geometry");
            baseFrame->raw16.resize(baseBytes);
            readHybridFrame(job->hybridBaseIndex, baseFrame->raw16.data());
            rawrcam::capture::keepCroppedEdges(*baseFrame);
            baseReadMs = wallMs(baseBegin);
            baseDng.imageDescription =
                std::string(rawrcam::encoding::kCapturedWith) + "\nMultiframe base frame (full size)\n";
            auto context = std::make_shared<rawrcam::encoding::dng::DngCaptureContext>(std::move(baseDng));
            rawrcam::capture::persistence::attachFrameRecipes(*context, *baseFrame);
            LOGI("MULTIFRAME_BASE_FULL requestId=%llu raw=%ux%u",
                 static_cast<unsigned long long>(requestId), baseFrame->width, baseFrame->height);
            startBaseDng = [&, baseFrame, context] {
                if (work->awaitDurable) work->awaitDurable();  // publishing: the journal must be durable first
                try {
                    baseStarted = baseWriter.start(baseFrame, std::move(*context));
                    if (!baseStarted) {
                        failDng(baseDisplayName, "base_dng_start_rejected");
                        basePublished = true;
                    }
                } catch (const std::exception& e) {
                    context->outputFd.reset();
                    failDng(baseDisplayName, std::string("base_output_failed: ") + e.what());
                    basePublished = true;
                }
            };
        } catch (const std::exception& e) {
            baseDng.outputFd.reset();
            failDng(baseDisplayName, std::string("base_output_failed: ") + e.what());
            basePublished = true;
        }
    else if (baseRequested) try {
            outputAdapter.initialize(ctx.vulkan.physicalDevice(), ctx.vulkan.device(), ctx.vulkan.queueFamily(),
                                     queueSubmit, ctx.rawWidth, ctx.rawHeight);
            outputAdapterReady = true;
            const auto baseReadBegin = std::chrono::steady_clock::now();
            auto basePacked = outputAdapter.readBase(job->frames[job->referenceIndex].raw.image);
            baseReadMs = wallMs(baseReadBegin);
            outputAdapter.reset();
            outputAdapterReady = false;
            auto baseFrame = makeCaptured(std::move(basePacked));
            baseDng.imageDescription = std::string(rawrcam::encoding::kCapturedWith) + "\nMultiframe base frame\n";
            auto context = std::make_shared<rawrcam::encoding::dng::DngCaptureContext>(std::move(baseDng));
            rawrcam::capture::persistence::attachFrameRecipes(*context, *baseFrame);
            startBaseDng = [&, baseFrame, context] {
                if (work->awaitDurable) work->awaitDurable();  // publishing: the journal must be durable first
                try {
                    baseStarted = baseWriter.start(baseFrame, std::move(*context));
                    if (!baseStarted) {
                        failDng(baseDisplayName, "base_dng_start_rejected");
                        basePublished = true;
                    }
                } catch (const std::exception& e) {
                    context->outputFd.reset();
                    failDng(baseDisplayName, std::string("base_output_failed: ") + e.what());
                    basePublished = true;
                }
            };
        } catch (const std::exception& e) {
            baseDng.outputFd.reset();
            failDng(baseDisplayName, std::string("base_output_failed: ") + e.what());
            basePublished = true;
        }

    std::optional<rawr::raw_gpu_pipeline::BurstRunResult> mergeResult;
    std::shared_ptr<rawrcam::imaging::RawSnapshot> mergedFrame;
    // project_cfa_u16 indexes black by physical position (colour order in metadata).
    // 16-bit merged DNG: widen codes so white maps to 65535 and the merge's
    // sub-code precision survives; HDR+ also projects from its full-precision
    // R32F CFA plane instead of the RGBA16F output.
    auto projectionFor = [&](const rawr::raw_gpu_pipeline::BurstRunResult& merged) {
        rawr::raw_multiframe_output::CfaProjectionParameters projection{};
        projection.blackByPhase =
            rawrcam::geometry::reorderRggbByCode(job->referenceMetadata.blackLevelPhysicalRggb, ctx.cfa);
        projection.whiteLevel = job->referenceMetadata.effectiveWhiteLevel;
        projection.cfa = ctx.cfa;
        projection.codeScale = rawr::raw_multiframe_output::sixteenBitCodeScale(projection.whiteLevel);
        projection.sourceIsCfaR32f = merged.cfaView != VK_NULL_HANDLE;
        return projection;
    };
    auto projectMerged = [&](const rawr::raw_gpu_pipeline::BurstRunResult& merged) {
        const auto projection = projectionFor(merged);
        return projection.sourceIsCfaR32f ? outputAdapter.projectMerged(merged.cfaImage, merged.cfaView, projection)
                                          : outputAdapter.projectMerged(merged.output, merged.outputView, projection);
    };
    std::optional<rawr::raw_multiframe_output::PackedRaw16> stitched;
    // Strip merge JPEG: the stitched CFA in the merged DNG's widened 16-bit codes, developed and written like a single
    // still after the merge arena is released, so the peak is the frame plus the develop. The develop normalizes with
    // the frame's black/white, so they are widened with the codes. Rounding back to sensor codes would throw away the
    // merge's sub-code precision: on a 10-bit sensor the denoised shadows collapse onto black and one-code steps
    // (flat black patches and single-colour speckle once the render lifts them).
    std::shared_ptr<rawrcam::imaging::RawSnapshot> stripJpegFrame;
    // Hybrid burst: the 50 MP detail-injected CFA the JPEG develops from, in place of the 12.5 MP merge RGB path.
    std::shared_ptr<rawrcam::imaging::RawSnapshot> hybridJpegFrame;
    // Hybrid burst direct-RGB JPEG: the 50 MP hybrid RGB (after chroma transfer + luma coring) is prepared through the
    // same adapter path as Rexture's native RGB render, so the JPEG never goes through CFA projection + demosaic.
    bool hybridRgbReady = false;
    std::uint32_t hybridRgbWidth = 0, hybridRgbHeight = 0;
    // Hybrid luma-from-demosaic outcome (see the hybrid block): label for the output info.
    bool hybridDemosaicApplied = false;
    std::string hybridDemosaicLabel;
    auto stripWideCodes = [&](const rawr::raw_multiframe_output::PackedRaw16& full) {
        auto captured = makeCaptured(full);
        const float codeScale =
            rawr::raw_multiframe_output::sixteenBitCodeScale(job->referenceMetadata.effectiveWhiteLevel);
        for (auto& black : captured->metadata.blackLevelPhysicalRggb) black *= codeScale;
        captured->metadata.effectiveWhiteLevel *= codeScale;
        return captured;
    };
    struct CfaJpegSpec {
        const char* errorTag;
        const char* demosaicLabel;
        const char* jpegInput;
        std::uint32_t width;
        std::uint32_t height;
    };
    auto renderCfaJpeg = [&](std::shared_ptr<rawrcam::imaging::RawSnapshot> captured, const CfaJpegSpec& spec) {
        const auto begin = std::chrono::steady_clock::now();
        // Strip-merged / hybrid-fallback CFA JPEG: pass the burst-fitted merged noise model to the single-frame develop
        // so its chroma-only wavelet matches the direct multiframe JPEG.
        if (mergedJpeg.develop.multiframeChromaDenoise && mergedJpeg.develop.multiframeChromaNoiseA <= 0.0f &&
            mergeResult && mergeResult->noiseEstimated) {
            const auto& n = mergeResult->estimatedNoise;
            constexpr std::uint32_t kRextureChromaModelFrames = 4u;
            const float frames = mergeResult->effectiveFrames > 0.0f
                                     ? std::max(mergeResult->effectiveFrames, 1.0f)
                                     : float(std::clamp<std::uint32_t>(mergeResult->frameCount, 1u,
                                                                       kRextureChromaModelFrames));
            const float a = .5f * (n.slopeBySite[1] + n.slopeBySite[2]) / frames;
            const float b = .5f * (n.offsetBySite[1] + n.offsetBySite[2]) / frames;
            if (std::isfinite(a) && a > 0.0f && std::isfinite(b) && b >= 0.0f) {
                mergedJpeg.develop.multiframeChromaNoiseA = a;
                mergedJpeg.develop.multiframeChromaNoiseB = b;
                mergedJpeg.develop.multiframeChromaFrames = frames;
            }
        }
        rawrcam::capture::SingleFrameCaptureDevelop develop(
            ctx.vulkan, ctx.queue0Mutex, ctx.filesDir,
            [](const std::string& line) { __android_log_print(ANDROID_LOG_INFO, "RawrCamNative", "%s", line.c_str()); });
        develop.setAssetManager(ctx.assetManager);
        if (!develop.start(captured, frozenTonemap, frozenTonemap.aePostGain, work->filmEnabled, work->filmLook,
                           mergedJpeg)) {
            throw std::runtime_error(std::string(spec.errorTag) + "_develop_rejected");
        }
        std::optional<rawrcam::capture::SingleFrameDevelopResult> result;
        while (!(result = develop.pollCompletion())) std::this_thread::sleep_for(std::chrono::milliseconds(5));
        const auto& completed = result->completion;
        if (!completed.success) {
            develop.shutdown();
            throw std::runtime_error(std::string(spec.errorTag) + "_render_failed: " + completed.error);
        }
        auto jpegContext = std::move(mergedJpeg);
        // EXIF orientation, exposure and lens tags (the merged-JPEG block that sets them does not run for these).
        rawrcam::capture::applySingleFrameCaptureMetadata(jpegContext.output, *captured);
        jpegContext.output.appliedLensShadingCorrection = jpegContext.develop.lensShadingCorrectionEnabled;
        jpegContext.output.appliedFccSteps = jpegContext.develop.fccSteps;
        outputInfo.demosaicLabel = spec.demosaicLabel;
        outputInfo.jpegInput = spec.jpegInput;
        const bool stripChromaDenoise = jpegContext.develop.multiframeChromaFrames > 0.0f && result->context &&
                                        result->context->denoiseStrength > 0.0f &&
                                        result->context->denoiseForceY <= 0.0f;
        outputInfo.chromaDenoiseLabel =
            stripChromaDenoise ? "wavelet chroma (burst noise / " +
                                      std::to_string(jpegContext.develop.multiframeChromaFrames) + ")"
                               : "off";
        {
            const bool filmActual = completed.filmRendered && !jpegContext.output.filmDescription.empty();
            jpegContext.output.imageDescription =
                buildExifHeader() +
                buildParametersBlock(tuningView, outputInfo, toneUi, filmActual ? jpegContext.output.filmDescription : "",
                                     filmActual, mergeResult->frameCount, spec.width, spec.height) +
                buildSharpnessSection(baseFrameMode, job->pressWindowBase ? job->pressWindowScores : sharpnessScores, job->referenceIndex,
                                      static_cast<std::uint32_t>(job->frames.size()),
                                      tuning.mergeAlgorithm == kMergeAlgorithmRexture, job->pressWindowBase);
            jpegContext.output.hasMultiframeTimings = mergeResult.has_value();
            jpegContext.output.multiframeTimingsBlock = formatMultiframeTimings(mfStages, baseFrameMode);
            jpegContext.output.multiframeTotalMs = mfStages.multiframeTotalMs();
            jpegContext.output.mfBaseReadMs = baseReadMs;
            jpegContext.output.mfProjectMs = projectMs;
            jpegContext.output.acceptedAt = work->acceptedAt;
        }
        JpegCaptureWriter writer;
        const auto& px = result->pixels;
        const bool ultraHdr = jpegContext.output.ultraHdr.enabled && px.gainmapPixels && px.gainmapBytes > 0;
        const bool accepted =
            ultraHdr ? writer.startUltraHdr(requestId, px.pixels, px.bytes, completed.width, completed.height,
                                            px.gainmapPixels, px.gainmapBytes, px.gainmapWidth, px.gainmapHeight,
                                            std::move(jpegContext.output))
                     : writer.start(requestId, px.pixels, px.bytes, completed.width, completed.height,
                                    std::move(jpegContext.output));
        if (!accepted) {
            develop.shutdown();
            throw std::runtime_error(std::string(spec.errorTag) + "_writer_start_rejected");
        }
        std::optional<JpegWriteCompletion> done;
        while (!(done = writer.pollCompletion())) std::this_thread::sleep_for(std::chrono::milliseconds(5));
        develop.releasePixels();
        develop.shutdown();
        publishJpeg(*done);
        LOGI("MULTIFRAME_CFA_JPEG requestId=%llu tag=%s success=%d totalMs=%.1f", static_cast<unsigned long long>(requestId),
             spec.errorTag, done->success ? 1 : 0, wallMs(begin));
    };
    auto renderStripJpeg = [&](std::shared_ptr<rawrcam::imaging::RawSnapshot> captured) {
        renderCfaJpeg(std::move(captured),
                      CfaJpegSpec{"strip_jpeg", "single-frame demosaic on the stitched merge", "stitched strip merge CFA",
                                  ctx.rawWidth, ctx.rawHeight});
    };
    auto runStripJpeg = [&]() {
        if (!stripJpegFrame) return;
        try {
            renderStripJpeg(std::move(stripJpegFrame));
        } catch (const std::exception& e) {
            mergedJpeg.output.outputFd.reset();
            failJpeg(std::string("strip_jpeg_failed: ") + e.what());
            LOGE("MULTIFRAME_STRIP_JPEG_FAIL %s", e.what());
        }
        stripJpegFrame.reset();
        stripJpegPublished = true;
    };
    try {
        auto& coordinator = ctx.burstCoordinator;
        if (stripMode) {
            // Each window: its rows of every frame from the journal, merged and
            // projected like a whole burst, then crossfaded into the full CFA.
            const auto stripsBegin = std::chrono::steady_clock::now();
            rawr::raw_multiframe_output::PackedRaw16 packed;
            packed.width = ctx.rawWidth;
            packed.height = ctx.rawHeight;
            packed.rowStrideBytes = ctx.rawWidth * sizeof(std::uint16_t);
            packed.pixels.resize(std::size_t(packed.rowStrideBytes) * ctx.rawHeight);
            auto* full = reinterpret_cast<std::uint16_t*>(packed.pixels.data());
            const auto hotPixels = job->referenceMetadata.hotPixelMap;
            rawr::raw_gpu_pipeline::BurstStageTimings total{};
            for (const auto& window : strips) {
                diagnostics::CaptureStageTimer stripTiming("merge_strip", requestId, window.y0);
                CAPTURE_DEBUG_LOG("MERGE_STRIP_BEGIN requestId=%llu y0=%u rows=%u frames=%zu algorithm=%u",
                     static_cast<unsigned long long>(requestId), window.y0, window.rows, job->frames.size(), tuning.mergeAlgorithm);
                job->setRowWindow(window.y0, window.rows);
                auto& stripHot = job->referenceMetadata.hotPixelMap;
                stripHot.clear();
                for (std::size_t i = 0; i + 1 < hotPixels.size(); i += 2)
                    if (hotPixels[i + 1] >= int32_t(window.y0) && hotPixels[i + 1] < int32_t(window.y0 + window.rows)) {
                        stripHot.push_back(hotPixels[i]);
                        stripHot.push_back(hotPixels[i + 1] - int32_t(window.y0));
                    }
                diagnostics::CaptureStageTimer mergeTiming("merge_strip_compute_and_load", requestId, window.y0);
                auto merged = MergeProcessor::run(ctx.vulkan, coordinator, *job, ctx.rawWidth, window.rows, ctx.cfa,
                                                  tuning, false, queueSubmit, mergeSubmit, rawHotPx);
                mergeTiming.finish();
                diagnostics::CaptureStageTimer projectionTiming("merge_strip_project_and_stitch", requestId, window.y0);
                if (!outputAdapterReady) {
                    outputAdapter.initialize(ctx.vulkan.physicalDevice(), ctx.vulkan.device(),
                                             ctx.vulkan.queueFamily(), mergeSubmit, ctx.rawWidth, window.rows);
                    outputAdapterReady = true;
                }
                const auto projectBegin = std::chrono::steady_clock::now();
                const auto packed = projectMerged(merged);
                projectMs += wallMs(projectBegin);
                writeStrip(full, ctx.rawWidth, window, reinterpret_cast<const std::uint16_t*>(packed.pixels.data()));
                projectionTiming.finish();
                const auto& t = merged.timings;
                CAPTURE_DEBUG_LOG("MERGE_STRIP_STAGES requestId=%llu y0=%u initMs=%.3f noiseMs=%.3f refMs=%.3f prepMs=%.3f alignMs=%.3f kernelMs=%.3f robustMs=%.3f accumMs=%.3f finalizeMs=%.3f totalMs=%.3f",
                     static_cast<unsigned long long>(requestId), window.y0, t.initializeMs, t.noiseEstimateMs,
                     t.referencePrepareMs + t.referenceStatsMs, t.companionPrepareMs, t.alignmentMs,
                     t.kernelStatsMs, t.robustnessMs, t.accumulationMs, t.finalizeMs, t.totalMs);
                total.initializeMs += t.initializeMs;
                total.noiseEstimateMs += t.noiseEstimateMs;
                total.referencePrepareMs += t.referencePrepareMs;
                total.referenceStatsMs += t.referenceStatsMs;
                total.companionPrepareMs += t.companionPrepareMs;
                total.alignmentMs += t.alignmentMs;
                total.kernelStatsMs += t.kernelStatsMs;
                total.robustnessMs += t.robustnessMs;
                total.accumulationMs += t.accumulationMs;
                total.finalizeMs += t.finalizeMs;
                total.totalMs += t.totalMs;
                LOGI("MULTIFRAME_STRIP y0=%u rows=%u write=%u..%u blend=%u mergeMs=%.1f", window.y0, window.rows,
                     window.writeBegin, window.writeEnd, window.blendEnd - window.writeBegin, t.totalMs);
                mergeResult = std::move(merged);
            }
            job->referenceMetadata.hotPixelMap = hotPixels;
            job->setRowWindow(0, 0);
            mergeResult->timings = total;
            mergeResult->outputExtent = {ctx.rawWidth, ctx.rawHeight};
            stitched = std::move(packed);
            LOGI("MULTIFRAME_STRIPS count=%zu totalMs=%.1f", strips.size(), wallMs(stripsBegin));
        } else {
            diagnostics::CaptureStageTimer mergeTiming("merge_whole_compute_and_load", requestId);
            mergeResult = MergeProcessor::run(ctx.vulkan, coordinator, *job, ctx.rawWidth, ctx.rawHeight, ctx.cfa,
                                              tuning, dumpRzslRequested, queueSubmit, mergeSubmit, rawHotPx);
        }
        if (work->awaitDurable) work->awaitDurable();  // outputs follow: the journal must be durable first
        if (startBaseDng) std::exchange(startBaseDng, {})();
        if (stripJpeg && stitched) try {
                stripJpegFrame = stripWideCodes(*stitched);  // before the merged DNG consumes the stitched CFA
                outputAdapter.releaseDngResources();  // per-strip projection buffers: nothing reads them any more
            } catch (const std::exception& e) {
                mergedJpeg.output.outputFd.reset();
                failJpeg(std::string("strip_jpeg_failed: ") + e.what());
                LOGE("MULTIFRAME_STRIP_JPEG_FAIL %s", e.what());
                stripJpegPublished = true;
            }
        // Merge timings feed both horizons (merged DNG and JPEG). Populate
        // here — not inside the merged-DNG gate below — so JPEG-only captures
        // (no merged DNG requested) still report the merge/alignment stages
        // instead of an all-zero block.
        {
            mfStages.baseReadMs = baseReadMs;
            mfStages.initMs = mergeResult->timings.initializeMs;
            mfStages.noiseMs = mergeResult->timings.noiseEstimateMs;
            mfStages.refPrepareMs = mergeResult->timings.referencePrepareMs;
            mfStages.refStatsMs = mergeResult->timings.referenceStatsMs;
            mfStages.companionPrepareMs = mergeResult->timings.companionPrepareMs;
            mfStages.alignMs = mergeResult->timings.alignmentMs;
            mfStages.kernelMs = mergeResult->timings.kernelStatsMs;
            mfStages.robustnessMs = mergeResult->timings.robustnessMs;
            mfStages.accumMs = mergeResult->timings.accumulationMs;
            mfStages.finalizeMs = mergeResult->timings.finalizeMs;
            const auto& t = mergeResult->timings;
            const auto& n = mergeResult->estimatedNoise;
            LOGI(
                "MULTIFRAME_MERGE_TIMING frames=%u noiseMs=%.1f refMs=%.1f prepMs=%.1f alignMs=%.1f "
                "kernelMs=%.1f robustMs=%.1f accumMs=%.1f finalizeMs=%.1f totalMs=%.1f noiseBurst=%d "
                "slope=%g offset=%g arenaImgMB=%.0f arenaBufMB=%.0f effectiveFrames=%.2f",
                mergeResult->frameCount, t.noiseEstimateMs, t.referencePrepareMs + t.referenceStatsMs,
                t.companionPrepareMs, t.alignmentMs, t.kernelStatsMs, t.robustnessMs, t.accumulationMs, t.finalizeMs,
                t.totalMs, mergeResult->noiseEstimated ? 1 : 0,
                .25f * (n.slopeBySite[0] + n.slopeBySite[1] + n.slopeBySite[2] + n.slopeBySite[3]),
                .25f * (n.offsetBySite[0] + n.offsetBySite[1] + n.offsetBySite[2] + n.offsetBySite[3]),
                double(mergeResult->physicalImageBytes) / (1024.0 * 1024.0),
                double(mergeResult->physicalBufferBytes) / (1024.0 * 1024.0), mergeResult->effectiveFrames);
            // Per CFA site: the merge weights each channel by its own noise now, and chroma vs green is the whole
            // point (see docs/hybrid_detail.md, "Chroma noise"). site0..3 are the 2x2 cell in hdrq_to_rgba order.
            if (mergeResult->noiseEstimated)
                LOGI("MULTIFRAME_NOISE_SITES slope=%.4g/%.4g/%.4g/%.4g offset=%.4g/%.4g/%.4g/%.4g",
                     n.slopeBySite[0], n.slopeBySite[1], n.slopeBySite[2], n.slopeBySite[3], n.offsetBySite[0],
                     n.offsetBySite[1], n.offsetBySite[2], n.offsetBySite[3]);
            // The pair the fit measured: registered=1 means a second statistics pass ran with the fitted affine, i.e.
            // the two frames were not on one transfer curve (the hybrid path: mode-1 base against a mode-6 companion).
            LOGI("MULTIFRAME_NOISE_PAIR registered=%d gain=%.4g/%.4g/%.4g/%.4g offset=%+.3g/%+.3g/%+.3g/%+.3g",
                 mergeResult->noisePairRegistered ? 1 : 0, mergeResult->noisePairGain[0],
                 mergeResult->noisePairGain[1], mergeResult->noisePairGain[2], mergeResult->noisePairGain[3],
                 mergeResult->noisePairOffset[0], mergeResult->noisePairOffset[1], mergeResult->noisePairOffset[2],
                 mergeResult->noisePairOffset[3]);
            // The companion gain the merge actually applied (exposure ratio x the registration residual). If this is
            // 1.0 on the hybrid path, the companions were merged on the wrong scale and the gate rejects them.
            LOGI("MULTIFRAME_COMPANION_GAIN first=%.4g ref=%u frames=%u effectiveFrames=%.2f",
                 mergeResult->companionGainSample, mergeResult->referenceIndex, mergeResult->frameCount,
                 mergeResult->effectiveFrames);
            // debug.rawr.hdrp_gate_stats=1: the gate's own numbers for the first companion. gated near 100% over the
            // whole frame means the difference is never read as noise (reference scale), a small share means alignment.
            if (mergeResult->gateTiles > 0u)
                LOGI("MULTIFRAME_GATE_STATS tiles=%u gated=%u (%.1f%%) z mean=%.3f min=%.3f max=%.3f "
                     "mismatch mean=%.4f min=%.4f max=%.4f",
                     mergeResult->gateTiles, mergeResult->gateGatedTiles,
                     100.0 * double(mergeResult->gateGatedTiles) / double(mergeResult->gateTiles),
                     double(mergeResult->gateZMean), double(mergeResult->gateZMin), double(mergeResult->gateZMax),
                     double(mergeResult->gateMismatchMean), double(mergeResult->gateMismatchMin),
                     double(mergeResult->gateMismatchMax));
            // Wall time versus the GPU-timestamp stages above: chunks = submissions, gpu = summed GPU intervals, wait =
            // host blocked on the fence (GPU work plus queue latency), rec/sub = host recording and queue submit,
            // between = host time outside any submission.
            LOGI("MULTIFRAME_MERGE_WALL chunks=%u wallMs=%.1f chunkWallMs=%.1f gpuMs=%.1f waitMs=%.1f recMs=%.1f "
                 "subMs=%.1f betweenMs=%.1f idleMs=%.1f",
                 t.chunkCount, t.totalMs, t.chunkWallMs, t.chunkGpuMs, t.chunkWaitMs, t.chunkRecordMs, t.chunkSubmitMs,
                 t.totalMs - t.chunkWallMs, t.chunkWaitMs - t.chunkGpuMs);
            mfStages.mergeWallMs = t.totalMs;
            mfStages.mergeGpuMs = t.chunkGpuMs;
            mfStages.mergeWaitMs = t.chunkWaitMs;
            mfStages.initNote = mergeResult->resourcesReused
                                    ? "pipelines warm"
                                    : (mergeResult->pipelineCacheReused ? "pipeline cache reused" : "cold");
        }
        // 50 MP detail injection (hybrid burst): add the base's high frequencies
        // onto the 12.5 MP merge, on the CFA grid, at the base's full geometry.
        // The result replaces the merged DNG and feeds the JPEG; a failure leaves
        // the 12.5 MP merge outputs in place.
        std::shared_ptr<rawrcam::imaging::RawSnapshot> detailFrame;
        // Hybrid Rexture route: Merge B (the 12.5 MP DCG merge just run) supplies clean chroma, a fresh 50 MP Rexture
        // merge of the full-size frames (streamed from the journal) supplies detail, and the chroma is transferred onto it. The result is a
        // 50 MP CFA in the same shape the detail injection produced, so the DNG/JPEG path below is unchanged. A failure
        // leaves the 12.5 MP merge outputs in place.
        if (job->hybridRoute == rawrcam::capture::multiframe::HybridRoute::Rexture && hybridBaseWidth &&
            hybridBaseHeight) {
            try {
                const auto begin = std::chrono::steady_clock::now();
                const auto& baseMeta = job->hybridBaseMetadata;
                const std::uint32_t donorW = ctx.rawWidth, donorH = ctx.rawHeight;
                const std::uint32_t fullW = hybridBaseWidth, fullH = hybridBaseHeight;

                // debug.rawr.chroma_transfer=0: skip the transfer and project Merge A alone, to tell whether the "two
                // layers" is Merge A's own ghosting or the chroma transfer.
                char transferValue[PROP_VALUE_MAX] = {};
                const bool transferOn = !(__system_property_get("debug.rawr.chroma_transfer", transferValue) > 0 &&
                                          std::strcmp(transferValue, "0") == 0);
                rawr::vk::OwnedImage donor{};
                rawr::vk::OwnedImage supportCopy{};
                VkImageView supportView = VK_NULL_HANDLE;
                const std::uint32_t supW = mergeResult->supportExtent.width;
                const std::uint32_t supH = mergeResult->supportExtent.height;
                if (transferOn) {
                // Copy Merge B's output out of the arena before the 50 MP re-init frees it.
                donor = rawr::vk::createOwnedImage(
                    ctx.vulkan.physicalDevice(), ctx.vulkan.device(), donorW, donorH, VK_FORMAT_R16G16B16A16_SFLOAT,
                    VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT);
                // Donor support (cell grid, r16f): copied out too, so the transfer can keep Merge A's chroma where the
                // donor had no companion coverage (the anchor-only border).
                if (mergeResult->supportView != VK_NULL_HANDLE && supW && supH) {
                    supportCopy = rawr::vk::createOwnedImage(
                        ctx.vulkan.physicalDevice(), ctx.vulkan.device(), supW, supH, VK_FORMAT_R16_SFLOAT,
                        VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT);
                    supportView = supportCopy.view;
                }
                {
                    VkCommandPoolCreateInfo pci{};
                    pci.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
                    pci.queueFamilyIndex = ctx.vulkan.queueFamily();
                    VkCommandPool pool = VK_NULL_HANDLE;
                    vkCheck(vkCreateCommandPool(ctx.vulkan.device(), &pci, nullptr, &pool), "chroma copy pool");
                    VkCommandBufferAllocateInfo cbi{};
                    cbi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
                    cbi.commandPool = pool;
                    cbi.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
                    cbi.commandBufferCount = 1;
                    VkCommandBuffer cmd = VK_NULL_HANDLE;
                    vkCheck(vkAllocateCommandBuffers(ctx.vulkan.device(), &cbi, &cmd), "chroma copy command");
                    VkCommandBufferBeginInfo bi{};
                    bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
                    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
                    vkCheck(vkBeginCommandBuffer(cmd, &bi), "chroma copy begin");
                    VkImageMemoryBarrier barriers[2]{};
                    for (auto& b : barriers) {
                        b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
                        b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
                        b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                        b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
                    }
                    barriers[0].oldLayout = VK_IMAGE_LAYOUT_GENERAL;
                    barriers[0].image = mergeResult->output;
                    barriers[0].srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
                    barriers[0].dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
                    barriers[1].oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
                    barriers[1].image = donor.image;
                    barriers[1].dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
                    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0,
                                         nullptr, 0, nullptr, 2, barriers);
                    rawr::vk::recordImageCopy(cmd, mergeResult->output, donor.image, donorW, donorH);
                    VkImageMemoryBarrier after{};
                    after.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
                    after.oldLayout = after.newLayout = VK_IMAGE_LAYOUT_GENERAL;
                    after.srcQueueFamilyIndex = after.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                    after.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
                    after.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
                    after.image = donor.image;
                    after.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
                    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0,
                                         nullptr, 0, nullptr, 1, &after);
                    if (supportView != VK_NULL_HANDLE) {
                        VkImageMemoryBarrier sb[2]{};
                        for (auto& b : sb) {
                            b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
                            b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
                            b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                            b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
                        }
                        sb[0].oldLayout = VK_IMAGE_LAYOUT_GENERAL;
                        sb[0].image = mergeResult->supportImage;
                        sb[0].srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
                        sb[0].dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
                        sb[1].oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
                        sb[1].image = supportCopy.image;
                        sb[1].dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
                        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0,
                                             nullptr, 0, nullptr, 2, sb);
                        rawr::vk::recordImageCopy(cmd, mergeResult->supportImage, supportCopy.image, supW, supH);
                        VkImageMemoryBarrier sa = after;
                        sa.image = supportCopy.image;
                        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                             0, 0, nullptr, 0, nullptr, 1, &sa);
                    }
                    vkCheck(vkEndCommandBuffer(cmd), "chroma copy end");
                    VkFenceCreateInfo fci{};
                    fci.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
                    VkFence fence = VK_NULL_HANDLE;
                    vkCheck(vkCreateFence(ctx.vulkan.device(), &fci, nullptr, &fence), "chroma copy fence");
                    VkSubmitInfo si{};
                    si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
                    si.commandBufferCount = 1;
                    si.pCommandBuffers = &cmd;
                    mergeSubmit(si, fence);
                    vkCheck(vkWaitForFences(ctx.vulkan.device(), 1, &fence, VK_TRUE, UINT64_MAX), "chroma copy wait");
                    vkDestroyFence(ctx.vulkan.device(), fence, nullptr);
                    vkDestroyCommandPool(ctx.vulkan.device(), pool, nullptr);
                }
                }

                // Merge A: the full-size frames streamed from the journal, Rexture with both restore stages on. When the
                // 50 MP arena does not fit, the same row windows the plain Rexture strip merge uses are merged one at a
                // time and blended into a full-size RGBA16F image; the chroma transfer then runs once on that image.
                rawr::raw_merge_common::Config cfg{};
                cfg.cfa = static_cast<rawr::raw_merge_common::CfaPattern>(ctx.cfa);
                cfg.estimateNoiseFromBurst = true;
                cfg.mixedModeBurst = false;
                rawr::raw_merge_hdrplus_gpu::Config hp{};
                const std::uint64_t arenaBytes =
                    estimateMergeArenaBytes(fullW, fullH, rawrcam::capture::multiframe::kMergeAlgorithmRexture);
                const std::uint64_t fullFrameBytes = std::uint64_t(fullW) * fullH * sizeof(std::uint16_t);
                const std::uint64_t poolBytes = 4u * fullFrameBytes;  // a few frames in flight, not the whole burst
                // MemAvailable already counts reclaimable page cache, but the kernel can reclaim more while the driver
                // allocates; the old whole-burst upload proved a peak above it still runs. Refuse only when even the
                // arena plus one frame is out of reach, so the 17-frame streamed merge is attempted like a 4-frame one.
                const std::uint64_t kReclaimHeadroomBytes = 1024ull * 1024u * 1024u;
                const std::uint64_t availBytes = readMemAvailableBytes();
                const std::uint64_t fullPixels = std::uint64_t(fullW) * fullH;
                const std::uint64_t rowBytes = std::uint64_t(fullW) * sizeof(std::uint16_t);
                constexpr std::uint64_t kDevelopReserveBytes = 768ull * 1024u * 1024u;
                const std::uint64_t budget =
                    availBytes > kDevelopReserveBytes ? availBytes - kDevelopReserveBytes : 0u;
                const auto stripNeed = [&](std::uint32_t rows) {
                    return estimateMergeArenaBytes(fullW, rows, rawrcam::capture::multiframe::kMergeAlgorithmRexture) +
                           4u * std::uint64_t(rows) * rowBytes;
                };
                const std::uint64_t fitPixels =
                    availBytes != 0
                        ? memoryFitStripPixels(fullW, fullH, fullPixels, kMinStripPixels, budget, stripNeed)
                        : fullPixels;
                const bool hybridStrip = fitPixels < fullPixels;
                const auto strips = hybridStrip ? stripWindows(fullW, fullH, fitPixels, 256, 128, /*balanced=*/true)
                                                : std::vector<StripWindow>{StripWindow{0, fullH, 0, 0, fullH}};
                LOGI("MULTIFRAME_HYBRID_PLAN arenaMB=%.0f poolMB=%.0f availMB=%.0f frames=%u strips=%zu stripMP=%.1f",
                     double(arenaBytes) / (1024.0 * 1024.0), double(poolBytes) / (1024.0 * 1024.0),
                     double(availBytes) / (1024.0 * 1024.0), hybridFullCount, strips.size(),
                     double(fitPixels) / 1e6);
                if (availBytes != 0 && availBytes + kReclaimHeadroomBytes < stripNeed(strips.front().rows)) {
                    LOGI("MULTIFRAME_HYBRID_SKIP reason=memory");
                    throw std::runtime_error("hybrid_memory_insufficient");
                }
                auto& mutableCoordinator = ctx.burstCoordinator;
                const std::uint32_t uploadCount = hybridFullCount;
                if (uploadCount == 0) throw std::runtime_error("chroma_route_no_frames");
                const std::uint32_t baseRefIndex =
                    std::min<std::uint32_t>(job->hybridBaseIndex, uploadCount - 1u);
                const auto readHybridRows = [&](std::uint32_t index, std::uint32_t y0, std::uint32_t rows,
                                                std::uint8_t* destination) {
                    if (!destination) throw std::runtime_error("hybrid_frame_null");
                    const std::uint64_t offset = std::uint64_t(y0) * rowBytes;
                    const std::uint64_t bytes = std::uint64_t(rows) * rowBytes;
                    if (job->hybridFullJournal) {
                        job->hybridFullJournal->readRangeInto(index, offset, bytes, destination);
                        return;
                    }
                    if (index >= job->hybridFullFrames.size() || !job->hybridFullFrames[index] ||
                        job->hybridFullFrames[index]->size() < offset + bytes)
                        throw std::runtime_error("hybrid_frame_index_invalid");
                    std::memcpy(destination, job->hybridFullFrames[index]->data() + offset, bytes);
                };
                struct OwnedRgb {
                    rawr::vk::OwnedImage image{};
                    VkDevice device = VK_NULL_HANDLE;
                    ~OwnedRgb() {
                        if (image.image != VK_NULL_HANDLE) rawr::vk::destroyOwnedImage(device, image);
                    }
                } mergedRgb{rawr::vk::OwnedImage{}, ctx.vulkan.device()};
                if (hybridStrip) {
                    mergedRgb.image = rawr::vk::createOwnedImage(
                        ctx.vulkan.physicalDevice(), ctx.vulkan.device(), fullW, fullH,
                        VK_FORMAT_R16G16B16A16_SFLOAT,
                        VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                            VK_IMAGE_USAGE_TRANSFER_DST_BIT);
                }
                // Stream one frame at a time: the merge asks for a frame right before its first use and releases it once
                // consumed, so only the reference plus the frame in flight are resident (the plain Rexture path's
                // pattern). The uploaded copies are gone when run() returns, long before the transfer and the DNG/JPEG.
                rawr::raw_gpu_pipeline::BurstRunResult resA;
                {
                    const std::uint32_t stripRows = strips.front().rows;
                    const std::uint64_t stripFrameBytes = std::uint64_t(fullW) * stripRows * sizeof(std::uint16_t);
                    rawrcam::capture::multiframe::RawBurstUpload pool;
                    pool.initialize(ctx.vulkan, stripFrameBytes);
                    hybridFrameBuffer.resize(stripFrameBytes);
                    rawrcam::capture::multiframe::StripBlendGpu blender;
                    if (hybridStrip)
                        blender.initialize(ctx.vulkan.physicalDevice(), ctx.vulkan.device(),
                                           ctx.vulkan.queueFamily(), mergeSubmit);
                    for (const auto& window : strips) {
                        mutableCoordinator.releaseScratch();
                        mutableCoordinator.setRextureDetailRestore(true);
                        mutableCoordinator.setRextureMovingRestore(true);
                        // The hybrid full-size merge runs without a demosaic: its pixel-scale luma alternation (rx_even's
                        // band 0, 1 px) shows as a checkerboard at high zoom. A lower band-0 luma target evens that band
                        // down (debug.rawr.hybrid_luma_band0 overrides the default, 0 = off, for A/B).
                        float lumaBand0 = 0.03f;
                        char lumaBand0Value[PROP_VALUE_MAX] = {};
                        if (__system_property_get("debug.rawr.hybrid_luma_band0", lumaBand0Value) > 0) {
                            const float parsed = std::strtof(lumaBand0Value, nullptr);
                            if (std::isfinite(parsed) && parsed >= 0.0f && parsed <= 0.25f) lumaBand0 = parsed;
                        }
                        mutableCoordinator.setRextureLumaBand0Target(lumaBand0);
                        // Hot pixel rows are relative to the window's top.
                        cfg.hotPixels.clear();
                        for (std::size_t k = 0; k + 1 < baseMeta.hotPixelMap.size(); k += 2)
                            if (baseMeta.hotPixelMap[k + 1] >= int32_t(window.y0) &&
                                baseMeta.hotPixelMap[k + 1] < int32_t(window.y0 + window.rows)) {
                                cfg.hotPixels.push_back(baseMeta.hotPixelMap[k]);
                                cfg.hotPixels.push_back(baseMeta.hotPixelMap[k + 1] - int32_t(window.y0));
                            }
                        mutableCoordinator.initialize(ctx.vulkan.physicalDevice(), ctx.vulkan.device(),
                                                      ctx.vulkan.queueFamily(), mergeSubmit, fullW, window.rows, {},
                                                      cfg, rawr::raw_gpu_pipeline::MergeAlgorithm::Rexture, hp);
                        std::vector<rawr::raw_gpu_pipeline::BurstFrame> framesA;
                        framesA.reserve(uploadCount);
                        for (std::uint32_t i = 0; i < uploadCount; ++i) {
                            rawr::raw_gpu_pipeline::BurstFrame f{};
                            f.raw.ref = {i + 1u, baseMeta.timestampNs, fullW, window.rows};
                            f.parameters.normalization.blackByPhase =
                                rawrcam::geometry::reorderRggbByCode(baseMeta.blackLevelPhysicalRggb, ctx.cfa);
                            f.parameters.normalization.whiteLevel = baseMeta.effectiveWhiteLevel;
                            f.parameters.whiteBalance =
                                rawrcam::color::collapseRggbToRgb(job->referenceColor.baselineWbRggb);
                            framesA.push_back(f);
                        }
                        const auto frameLoad = [&](std::uint32_t i) {
                            if (i >= framesA.size()) throw std::runtime_error("hybrid_frame_index_invalid");
                            auto& frame = framesA[i];
                            if (frame.raw.image != VK_NULL_HANDLE) return;
                            readHybridRows(i, window.y0, window.rows, hybridFrameBuffer.data());
                            frame.raw = pool.add(ctx.vulkan, ctx.vulkan.mfSubmitMutex(), fullW, window.rows,
                                                 baseMeta.timestampNs, hybridFrameBuffer.data(), stripFrameBytes);
                        };
                        const auto frameConsumed = [&](std::uint32_t i) {
                            if (i >= framesA.size() || framesA[i].raw.image == VK_NULL_HANDLE) return;
                            pool.release(framesA[i].raw);
                            framesA[i].raw.image = VK_NULL_HANDLE;
                            framesA[i].raw.view = VK_NULL_HANDLE;
                        };
                        auto stripResult = mutableCoordinator.run(framesA, baseRefIndex, frameConsumed, frameLoad);
                        if (hybridStrip) {
                            if (!blender.run(stripResult.outputView, fullW, window.rows, mergedRgb.image.image,
                                             mergedRgb.image.view, window.y0, window.writeBegin, window.blendEnd,
                                             window.writeEnd))
                                throw std::runtime_error("hybrid_strip_blend_failed");
                            LOGI("MULTIFRAME_HYBRID_STRIP y0=%u rows=%u write=%u..%u blend=%u", window.y0, window.rows,
                                 window.writeBegin, window.writeEnd, window.blendEnd - window.writeBegin);
                            mutableCoordinator.releaseScratch();
                        }
                        resA = std::move(stripResult);
                    }
                    hybridFrameBuffer = {};
                }
                const VkImage mergeAImage = hybridStrip ? mergedRgb.image.image : resA.output;
                const VkImageView mergeAView = hybridStrip ? mergedRgb.image.view : resA.outputView;

                // Chroma transfer: donor = the copied 12.5 MP merge, full = Merge A output.
                rawrcam::capture::multiframe::chroma_transfer::ChromaTransferGpu transfer;
                rawrcam::capture::multiframe::chroma_transfer::Result tr;
                float hybridExposureGain = 1.0f;
                if (transferOn) {
                    transfer.initialize(ctx.vulkan.physicalDevice(), ctx.vulkan.device(), ctx.vulkan.queueFamily(),
                                        mergeSubmit);
                    rawrcam::capture::multiframe::chroma_transfer::Params tp{};
                    tp.donorWidth = donorW;
                    tp.donorHeight = donorH;
                    tp.fullWidth = fullW;
                    tp.fullHeight = fullH;
                    tp.eps = 1e-4f;
                    tp.supportView = supportView;
                    {
                        char gainValue[PROP_VALUE_MAX] = {};
                        if (__system_property_get("debug.rawr.hybrid_exposure_gain", gainValue) > 0) {
                            const float parsed = std::strtof(gainValue, nullptr);
                            if (parsed > 0.05f && parsed < 20.0f) {
                                tp.exposureGain = parsed;
                                tp.autoExposureGain = false;
                            }
                        }
                    }
                    // Write the transferred chroma back into Merge A's own output: no second 50 MP image.
                    tp.outView = mergeAView;
                    {
                        char value[PROP_VALUE_MAX] = {};
                        if (__system_property_get("debug.rawr.chroma_edge_lo", value) > 0) {
                            const float parsed = std::strtof(value, nullptr);
                            if (parsed >= 0.0f) tp.edgeLo = parsed;
                        }
                        value[0] = '\0';
                        if (__system_property_get("debug.rawr.chroma_edge_hi", value) > 0) {
                            const float parsed = std::strtof(value, nullptr);
                            if (parsed > 0.0f) tp.edgeHi = parsed;
                        }
                        // Noise-aware edge gate: compare the luma mismatch against the noise model of the full merge
                        // (and donor) so dark noisy areas do not fall back to Merge A's chroma.
                        value[0] = '\0';
                        if (__system_property_get("debug.rawr.chroma_edge_sig_lo", value) > 0) {
                            const float parsed = std::strtof(value, nullptr);
                            if (parsed >= 0.0f) tp.edgeSigLo = parsed;
                        }
                        value[0] = '\0';
                        if (__system_property_get("debug.rawr.chroma_edge_sig_hi", value) > 0) {
                            const float parsed = std::strtof(value, nullptr);
                            if (parsed > 0.0f) tp.edgeSigHi = parsed;
                        }
                        float fullA = 0.0f, fullB = 0.0f;
                        if (resA.noiseEstimated) {
                            const float frames =
                                resA.effectiveFrames > 0.0f
                                    ? std::max(resA.effectiveFrames, 1.0f)
                                    : float(std::max<std::uint32_t>(resA.frameCount, 1u));
                            const auto& n = resA.estimatedNoise;
                            fullA = 0.25f * (n.slopeBySite[0] + n.slopeBySite[1] + n.slopeBySite[2] +
                                             n.slopeBySite[3]) /
                                    frames;
                            fullB = 0.25f * (n.offsetBySite[0] + n.offsetBySite[1] + n.offsetBySite[2] +
                                             n.offsetBySite[3]) /
                                    frames;
                        }
                        if (std::isfinite(fullA) && fullA > 0.0f && std::isfinite(fullB) && fullB >= 0.0f) {
                            tp.fullLumaNoiseA = fullA;
                            tp.fullLumaNoiseB = fullB;
                        }
                        LOGI("MULTIFRAME_CHROMA_EDGE lo=%.2f hi=%.2f sigLo=%.1f sigHi=%.1f fullA=%.3g fullB=%.3g",
                             tp.edgeLo, tp.edgeHi, tp.edgeSigLo, tp.edgeSigHi, tp.fullLumaNoiseA,
                             tp.fullLumaNoiseB);
                    }
                    // Adaptive multi-band chroma coring on the donor cell grid: the per-channel noise model of the
                    // donor merge (already averaged over the merged frames and the 2x2 donor cell) sets the threshold.
                    {
                        const auto& dn = mergeResult->estimatedNoise;
                        const float frames = mergeResult->effectiveFrames > 0.0f
                                                 ? std::max(mergeResult->effectiveFrames, 1.0f)
                                                 : float(std::max<std::uint32_t>(mergeResult->frameCount, 1u));
                        // Donor pixel noise is spatially correlated (merge_b dump: pixel lag-1 ~0.15-0.2, cell-grid
                        // lag-1 ~0.14-0.31, band fractions match a separable AR(1) field with rho ~0.20). A 2x2 cell
                        // average therefore reduces the variance by (1+rho)^2/4, not by 1/4.
                        float rho = 0.20f;
                        char rhoValue[PROP_VALUE_MAX] = {};
                        if (__system_property_get("debug.rawr.chroma_core_rho", rhoValue) > 0) {
                            const float parsed = std::strtof(rhoValue, nullptr);
                            if (parsed >= 0.0f && parsed <= 0.8f) rho = parsed;
                        }
                        const float cellVarGain = 0.25f * (1.0f + rho) * (1.0f + rho);
                        const float inv = cellVarGain / frames;
                        // Post-merge demosaic (R/B are interpolated from sparse sites) amplifies the R and B channel
                        // noise above the per-site burst-fit model: merge_b flat blocks show cell R/B sigma ~1.2-1.3x
                        // above G relative to the model, i.e. ~1.5x variance. Calibrate the R and B variance terms.
                        float calR = 1.5f, calG = 1.0f, calB = 1.5f;
                        char calValue[PROP_VALUE_MAX] = {};
                        if (__system_property_get("debug.rawr.chroma_cal_r", calValue) > 0) {
                            const float parsed = std::strtof(calValue, nullptr);
                            if (parsed > 0.1f && parsed < 8.0f) calR = parsed;
                        }
                        calValue[0] = '\0';
                        if (__system_property_get("debug.rawr.chroma_cal_g", calValue) > 0) {
                            const float parsed = std::strtof(calValue, nullptr);
                            if (parsed > 0.1f && parsed < 8.0f) calG = parsed;
                        }
                        calValue[0] = '\0';
                        if (__system_property_get("debug.rawr.chroma_cal_b", calValue) > 0) {
                            const float parsed = std::strtof(calValue, nullptr);
                            if (parsed > 0.1f && parsed < 8.0f) calB = parsed;
                        }
                        const std::array<float, 3> slope = {dn.slopeBySite[0] * inv * calR,
                                                           0.5f * (dn.slopeBySite[1] + dn.slopeBySite[2]) * inv *
                                                               calG,
                                                           dn.slopeBySite[3] * inv * calB};
                        const std::array<float, 3> offset = {dn.offsetBySite[0] * inv * calR,
                                                            0.5f * (dn.offsetBySite[1] + dn.offsetBySite[2]) * inv *
                                                                calG,
                                                            dn.offsetBySite[3] * inv * calB};
                        const bool valid = mergeResult->noiseEstimated &&
                                           std::isfinite(slope[0]) && std::isfinite(slope[1]) &&
                                           std::isfinite(slope[2]) && std::isfinite(offset[0]) &&
                                           std::isfinite(offset[1]) && std::isfinite(offset[2]) &&
                                           (slope[0] > 0.0f || offset[0] > 0.0f) &&
                                           (slope[1] > 0.0f || offset[1] > 0.0f) &&
                                           (slope[2] > 0.0f || offset[2] > 0.0f);
                        tp.donorNoiseSlope = slope;
                        tp.donorNoiseOffset = offset;
                        tp.donorNoiseCorr = rho;
                        tp.coreLow = 1.0f;
                        tp.coreHigh = 2.0f;
                        char value[PROP_VALUE_MAX] = {};
                        bool coresOn = true;
                        if (__system_property_get("debug.rawr.chroma_core", value) > 0)
                            coresOn = std::strcmp(value, "0") != 0;
                        value[0] = '\0';
                        if (__system_property_get("debug.rawr.chroma_core_t1", value) > 0) {
                            const float parsed = std::strtof(value, nullptr);
                            if (parsed >= 0.05f) tp.coreLow = parsed;
                        }
                        value[0] = '\0';
                        if (__system_property_get("debug.rawr.chroma_core_t2", value) > 0) {
                            const float parsed = std::strtof(value, nullptr);
                            if (parsed > 0.05f) tp.coreHigh = parsed;
                        }
                        tp.chromaCore = valid && coresOn;
                        LOGI("MULTIFRAME_CHROMA_CORE enabled=%d tLow=%.2f tHigh=%.2f rho=%.2f cellVarGain=%.3f "
                             "cal=%.2f/%.2f/%.2f slope=%.3g/%.3g/%.3g offset=%.3g/%.3g/%.3g",
                             tp.chromaCore ? 1 : 0, tp.coreLow, tp.coreHigh, rho, cellVarGain, calR, calG, calB,
                             slope[0], slope[1], slope[2], offset[0], offset[1], offset[2]);
                    }
                    const bool ok = transfer.run(donor.image, donor.view, mergeAImage, mergeAView, tp, &tr);
                    if (!ok) throw std::runtime_error("chroma_transfer_failed");
                    hybridExposureGain = tr.exposureGain;
                    LOGI("MULTIFRAME_HYBRID_EXPOSURE_GAIN gain=%.4f auto=%d", tr.exposureGain,
                         tp.autoExposureGain ? 1 : 0);
                }

                // Multi-band Wiener luma denoise with the DCG merge as the prior: lowers the full-size merge's noise
                // toward the DCG level while keeping its high-resolution detail (the delta is added equally to R,G,B,
                // so the chroma differences from the additive transfer stay untouched). The RGB pixels stay Merge A's.
                {
                    char value[PROP_VALUE_MAX] = {};
                    const bool enabled =
                        !(__system_property_get("debug.rawr.luma_denoise", value) > 0 && std::strcmp(value, "0") == 0);
                    const auto mergedNoise = [](const rawr::raw_gpu_pipeline::BurstRunResult& r, float& a, float& b) {
                        if (!r.noiseEstimated) return false;
                        const float frames = r.effectiveFrames > 0.0f
                                                 ? std::max(r.effectiveFrames, 1.0f)
                                                 : float(std::max<std::uint32_t>(r.frameCount, 1u));
                        const auto& n = r.estimatedNoise;
                        a = 0.25f * (n.slopeBySite[0] + n.slopeBySite[1] + n.slopeBySite[2] + n.slopeBySite[3]) / frames;
                        b = 0.25f * (n.offsetBySite[0] + n.offsetBySite[1] + n.offsetBySite[2] +
                                     n.offsetBySite[3]) / frames;
                        return std::isfinite(a) && a > 0.0f && std::isfinite(b) && b >= 0.0f;
                    };
                    if (enabled && donor.image != VK_NULL_HANDLE) try {
                        rawrcam::capture::multiframe::LumaDenoiseGpu luma;
                        rawrcam::capture::multiframe::LumaDenoiseGpu::Params lp{};
                        lp.width = fullW;
                        lp.height = fullH;
                        lp.donorWidth = donorW;
                        lp.donorHeight = donorH;
                        lp.donorExposureGain = hybridExposureGain;
                        if (mergedNoise(resA, lp.slope50, lp.offset50) &&
                            mergedNoise(*mergeResult, lp.slopeD, lp.offsetD)) {
                            // Adaptive per-coefficient coring: the band noise variance and the DCG prior energy are
                            // computed in the GPU pass; only the dimensionless transition (tLow..tHigh times the
                            // threshold) is tunable. |c| >= tHigh*T keeps 100% of its amplitude.
                            lp.tLow = 0.6f;
                            lp.tHigh = 1.2f;
                            if (__system_property_get("debug.rawr.luma_denoise_t1", value) > 0) {
                                const float parsed = std::strtof(value, nullptr);
                                if (parsed >= 0.1f) lp.tLow = parsed;
                            }
                            value[0] = '\0';
                            if (__system_property_get("debug.rawr.luma_denoise_t2", value) > 0) {
                                const float parsed = std::strtof(value, nullptr);
                                if (parsed > 0.25f) lp.tHigh = parsed;
                            }
                            luma.initialize(ctx.vulkan.physicalDevice(), ctx.vulkan.device(),
                                            ctx.vulkan.queueFamily(), mergeSubmit);
                            const bool applied = luma.run(mergeAImage, mergeAView, donor.image, donor.view, lp);
                            LOGI("MULTIFRAME_LUMA_DENOISE applied=%d tLow=%.2f tHigh=%.2f a50=%.3g b50=%.3g aD=%.3g bD=%.3g donorGain=%.3f",
                                 applied ? 1 : 0, lp.tLow, lp.tHigh, lp.slope50, lp.offset50, lp.slopeD, lp.offsetD,
                                 lp.donorExposureGain);
                        } else {
                            LOGI("MULTIFRAME_LUMA_DENOISE_SKIP no_noise_model");
                        }
                    } catch (const std::exception& e) {
                        LOGE("MULTIFRAME_LUMA_DENOISE_FAIL %s", e.what());
                    }
                }

                // Hybrid luma from demosaic (option B): project the hybrid RGB to CFA, demosaic it with the shot's
                // algorithm, then take only its luma (the hybrid keeps its donor chroma). Demosaic of a CFA projection
                // that carries the 2 px luma alternation turns it into colour differences; keeping the hybrid chroma
                // discards those and keeps the smoothed luma. Unity LSC here: mergeAView is not LSC yet (prepareRgb
                // applies it below), so the two lumas being diffed are on the same scale. `debug.rawr.hybrid_demosaic=0`
                // turns it off (A/B).
                outputAdapter.initialize(ctx.vulkan.physicalDevice(), ctx.vulkan.device(), ctx.vulkan.queueFamily(),
                                         mergeSubmit, fullW, fullH);
                hybridDemosaicApplied = false;
                hybridDemosaicLabel.clear();
                {
                    char value[PROP_VALUE_MAX] = {};
                    const bool wanted =
                        !(__system_property_get("debug.rawr.hybrid_demosaic", value) > 0 &&
                          std::strcmp(value, "0") == 0);
                    const std::uint64_t avail = readMemAvailableBytes();
                    constexpr std::uint64_t kDemosaicHeadroomBytes = 1536ull * 1024ull * 1024ull;
                    if (!wanted) {
                        LOGI("MULTIFRAME_HYBRID_LUMA_DEMOSAIC_SKIP reason=disabled");
                    } else if (avail != 0u && avail < kDemosaicHeadroomBytes) {
                        LOGI("MULTIFRAME_HYBRID_LUMA_DEMOSAIC_SKIP reason=memory availMB=%.0f",
                             double(avail) / (1024.0 * 1024.0));
                    } else if (job->referenceMetadata.cameraContext) try {
                        const auto& camera = *job->referenceMetadata.cameraContext;
                        const auto demosaicBegin = std::chrono::steady_clock::now();
                        // Unity LSC for the internal CFA; prepareRgb below applies the real map. The CFA pattern
                        // still has to be set (prepare_packed_cfa maps cells by p.cfa), without sensor clip.
                        rawr::raw_multiframe_output::SensorClipParams clipParams{};
                        clipParams.cfa = ctx.cfa;
                        outputAdapter.preparePackedCfa(mergeAView, 0, 0, {}, clipParams);
                        const auto geometry = develop::StillDemosaicGeometry::SensorNative;
                        VkQueue demosaicQueue = useMfQueue ? mfQueue : VK_NULL_HANDLE;
                        std::mutex* demosaicMutex = useMfQueue ? &ctx.vulkan.mfSubmitMutex() : nullptr;
                        const auto algorithm = mergedJpeg.develop.demosaicAlgorithm;
                        const auto waitDemosaic = [&](auto& processor) {
                            std::optional<develop::demosaic::StillCompletion> done;
                            while (!(done = processor.pollCompletion()))
                                std::this_thread::sleep_for(std::chrono::milliseconds(2));
                            if (!done->success)
                                throw std::runtime_error("hybrid_demosaic_failed: " + done->error);
                            processor.releaseWorkspaceKeepOutput();
                            return std::make_pair(processor.outputImage(), processor.outputView());
                        };
                        VkImage demosaicImage = VK_NULL_HANDLE;
                        VkImageView demosaicView = VK_NULL_HANDLE;
                        std::optional<develop::demosaic::amaze::AmazeStillProcessor> amazeProc;
                        std::optional<develop::demosaic::rcd::RcdStillProcessor> rcdProc;
                        std::optional<develop::demosaic::dual::DualStillProcessor> dualProc;
                        const char* algorithmName = "mod";
                        if (algorithm == develop::DemosaicAlgorithm::Amaze) {
                            amazeProc.emplace();
                            amazeProc->configure(ctx.vulkan, ctx.queue0Mutex, camera.cameraContextGeneration,
                                                 camera.cameraId, fullW, fullH, ctx.cfa, geometry, demosaicQueue,
                                                 demosaicMutex, /*externalPackedInput=*/true);
                            if (!amazeProc->startExternalPacked(outputAdapter.rgbImage(), outputAdapter.rgbView(),
                                                                job->referenceColor.baselineWbRggb, requestId,
                                                                baseMeta.timestampNs))
                                throw std::runtime_error("hybrid_demosaic_start_rejected");
                            std::tie(demosaicImage, demosaicView) = waitDemosaic(*amazeProc);
                            algorithmName = "amaze";
                        } else if (algorithm == develop::DemosaicAlgorithm::Rcd) {
                            rcdProc.emplace();
                            rcdProc->configure(ctx.vulkan, ctx.queue0Mutex, camera.cameraContextGeneration,
                                               camera.cameraId, fullW, fullH, ctx.cfa,
                                               develop::demosaic::rcd::RcdStillInputMode::SharedHighlightPacked,
                                               geometry, demosaicQueue, demosaicMutex, /*externalPackedInput=*/true);
                            if (!rcdProc->startExternalPacked(outputAdapter.rgbImage(), outputAdapter.rgbView(),
                                                              requestId, baseMeta.timestampNs))
                                throw std::runtime_error("hybrid_demosaic_start_rejected");
                            std::tie(demosaicImage, demosaicView) = waitDemosaic(*rcdProc);
                            algorithmName = "rcd";
                        } else {
                            const bool amazePrimary = algorithm == develop::DemosaicAlgorithm::DualAmazeVng4;
                            dualProc.emplace();
                            dualProc->configure(ctx.vulkan, ctx.queue0Mutex, camera.cameraContextGeneration,
                                                camera.cameraId, fullW, fullH, ctx.cfa,
                                                mergedJpeg.develop.dualAutoContrast,
                                                mergedJpeg.develop.dualContrastPercent,
                                                mergedJpeg.develop.pipelineDiagnosticsEnabled, geometry,
                                                demosaicQueue, demosaicMutex, /*externalPackedInput=*/true,
                                                amazePrimary ? ::dual::Primary::Amaze : ::dual::Primary::Rcd);
                            if (!dualProc->startExternalPacked(outputAdapter.rgbImage(), outputAdapter.rgbView(),
                                                               requestId, baseMeta.timestampNs,
                                                               job->referenceColor.baselineWbRggb))
                                throw std::runtime_error("hybrid_demosaic_start_rejected");
                            std::tie(demosaicImage, demosaicView) = waitDemosaic(*dualProc);
                            algorithmName = amazePrimary ? "dual_amaze_vng4" : "dual_rcd_vng4";
                        }
                        LumaDemosaicGpu swap;
                        swap.initialize(ctx.vulkan.physicalDevice(), ctx.vulkan.device(), ctx.vulkan.queueFamily(),
                                        mergeSubmit);
                        const bool swapped = swap.run(mergeAImage, mergeAView, demosaicView, fullW, fullH);
                        swap.reset();
                        if (!swapped) throw std::runtime_error("hybrid_luma_demosaic_swap_failed");
                        hybridDemosaicApplied = true;
                        hybridDemosaicLabel = algorithmName;
                        LOGI("MULTIFRAME_HYBRID_LUMA_DEMOSAIC alg=%s size=%ux%u ms=%.1f", algorithmName, fullW, fullH,
                             wallMs(demosaicBegin));
                        (void)demosaicImage;
                    } catch (const std::exception& e) {
                        LOGI("MULTIFRAME_HYBRID_LUMA_DEMOSAIC_SKIP reason=error %s", e.what());
                    }
                }

                // Project the (transferred, or Merge A alone) RGB to 16-bit CFA at the full frame's levels.
                outputAdapter.reset();
                outputAdapter.initialize(ctx.vulkan.physicalDevice(), ctx.vulkan.device(), ctx.vulkan.queueFamily(),
                                         mergeSubmit, fullW, fullH);
                outputAdapterReady = true;
                rawr::raw_multiframe_output::CfaProjectionParameters proj{};
                proj.blackByPhase = rawrcam::geometry::reorderRggbByCode(baseMeta.blackLevelPhysicalRggb, ctx.cfa);
                proj.whiteLevel = baseMeta.effectiveWhiteLevel;
                proj.cfa = ctx.cfa;
                proj.codeScale = rawr::raw_multiframe_output::sixteenBitCodeScale(proj.whiteLevel);
                proj.sourceIsCfaR32f = false;
                auto packed = transferOn ? outputAdapter.projectMerged(tr.image, tr.view, proj)
                                         : outputAdapter.projectMerged(mergeAImage, mergeAView, proj);
                outputAdapter.releaseDngResources();
                if (transferOn) transfer.releaseOutput();
                transfer.reset();
                // The donor copies are only needed by the transfer.
                rawr::vk::destroyOwnedImage(ctx.vulkan.device(), donor);
                if (supportCopy.image != VK_NULL_HANDLE) rawr::vk::destroyOwnedImage(ctx.vulkan.device(), supportCopy);
                // Optional direct-RGB JPEG: copy the hybrid RGB once into the adapter (LSC applied) while the merge
                // output is still alive, so the JPEG render does not reproject to CFA and demosaic (which turns the
                // per-pixel luma noise into colour speckle). DNG still uses the CFA projection above.
                if (jpegRequested) try {
                    const auto lsc = rawrcam::develop::highlight::LensShadingMapSnapshot::fromMetadata(
                        job->referenceMetadata, mergedJpeg.develop.lensShadingCorrectionEnabled);
                    const auto rgbPrepBegin = std::chrono::steady_clock::now();
                    outputAdapter.prepareRgb(mergeAView, lsc.width, lsc.height, lsc.gains,
                                             rawr::raw_multiframe_output::SensorClipParams{},
                                             rawr::raw_multiframe_output::SiteChromaParams{});
                    rgbPrepMs = wallMs(rgbPrepBegin);
                    hybridRgbReady = true;
                    hybridRgbWidth = fullW;
                    hybridRgbHeight = fullH;
                    LOGI("MULTIFRAME_HYBRID_RGB jpeg=direct size=%ux%u prepMs=%.1f lsc=%d", fullW, fullH, rgbPrepMs,
                         lsc.valid() ? 1 : 0);
                } catch (const std::exception& e) {
                    LOGE("MULTIFRAME_HYBRID_RGB_FAIL %s (fallback CFA JPEG)", e.what());
                    hybridRgbReady = false;
                }
                // The 50 MP arena (~3.45 GiB) is only needed until the CFA projection and the RGB copy have read it.
                mutableCoordinator.releaseScratch();

                detailFrame = std::make_shared<rawrcam::imaging::RawSnapshot>();
                detailFrame->requestId = requestId;
                detailFrame->timestampNs = baseMeta.timestampNs;
                detailFrame->width = packed.width;
                detailFrame->height = packed.height;
                detailFrame->packedRowStrideBytes = packed.rowStrideBytes;
                detailFrame->sourceRowStrideBytes = static_cast<int32_t>(packed.rowStrideBytes);
                detailFrame->sourcePixelStrideBytes = static_cast<int32_t>(sizeof(std::uint16_t));
                detailFrame->metadata = baseMeta;
                detailFrame->colorState = job->referenceColor;
                detailFrame->raw16 = std::move(packed.pixels);
                rawrcam::capture::keepCroppedEdges(*detailFrame);
                for (auto& black : detailFrame->metadata.blackLevelPhysicalRggb) black *= proj.codeScale;
                detailFrame->metadata.effectiveWhiteLevel *= proj.codeScale;
                LOGI("MULTIFRAME_HYBRID_REXTURE donor=%ux%u full=%ux%u frames=%u strips=%zu ms=%.1f", donorW, donorH,
                     fullW, fullH, uploadCount, strips.size(), wallMs(begin));
            } catch (const std::exception& e) {
                LOGE("MULTIFRAME_HYBRID_REXTURE_FAIL %s", e.what());
                detailFrame.reset();
            }
        } else if (hybridPlan.inject) {
            try {
                rawrcam::capture::multiframe::hybrid_detail::HybridDetailGpu detail;
                detail.initialize(ctx.vulkan.physicalDevice(), ctx.vulkan.device(), ctx.vulkan.queueFamily(),
                                  mergeSubmit);
                rawrcam::capture::multiframe::hybrid_detail::Params params{};
                params.baseWidth = hybridBaseWidth;
                params.baseHeight = hybridBaseHeight;
                params.mergedWidth = mergeResult->outputExtent.width;
                params.mergedHeight = mergeResult->outputExtent.height;
                params.cfa = ctx.cfa;
                params.blackByPhase =
                    rawrcam::geometry::reorderRggbByCode(hybridBaseMeta->blackLevelPhysicalRggb, ctx.cfa);
                params.whiteLevel = hybridBaseMeta->effectiveWhiteLevel;
                params.codeScale = rawr::raw_multiframe_output::sixteenBitCodeScale(params.whiteLevel);
                params.fitLambda = hybridPlan.lambda;
                params.residualGain = job->hybridResidualGain;
                // Single-frame noise SD of the merged image, normalized units, at 18% gray. The noise profile is fitted in
                // the merge's own normalized space, so sigma = sqrt(slope * v + offset). The apply pass uses it as the
                // Rexture-style step bound (boundRel * value + 2 * noiseSd), which stops the injection from overshooting
                // by more than a few noise SDs at steep edges, where the dots came from.
                if (mergeResult->noiseEstimated) {
                    float sum = 0.0f;
                    for (std::size_t k = 0; k < params.blackByPhase.size(); ++k)
                        sum += std::sqrt(std::max(0.0f, mergeResult->estimatedNoise.slopeBySite[k] * 0.18f +
                                                             mergeResult->estimatedNoise.offsetBySite[k]));
                    params.noiseSd = sum / float(params.blackByPhase.size());
                }
                LOGI("MULTIFRAME_HYBRID_DETAIL_LIMIT boundRel=%.3f noiseSd=%.5f", params.stepBoundRel, params.noiseSd);
                if (!mergeResult->tileSupport.empty()) {
                    params.support = mergeResult->tileSupport.data();
                    params.supportWidth = mergeResult->tileSupportWidth;
                    params.supportHeight = mergeResult->tileSupportHeight;
                    params.supportFull = mergeResult->tileSupportFull;
                    LOGI("MULTIFRAME_HYBRID_DETAIL_SUPPORT tiles=%ux%u full=%.0f", params.supportWidth,
                         params.supportHeight, params.supportFull);
                    float sMin = 1.0f, sMax = 0.0f;
                    double sSum = 0.0;
                    for (float s : mergeResult->tileSupport) {
                        const float share = params.supportFull > 0.0f ? s / params.supportFull : 1.0f;
                        sMin = std::min(sMin, share);
                        sMax = std::max(sMax, share);
                        sSum += double(share);
                    }
                    const double sMean = mergeResult->tileSupport.empty() ? 1.0
                                                                         : sSum / double(mergeResult->tileSupport.size());
                    LOGI("MULTIFRAME_HYBRID_DETAIL_SUPPORT_STATS share mean=%.3f min=%.3f max=%.3f", sMean, sMin, sMax);
                }
                rawrcam::capture::multiframe::hybrid_detail::Result result;
                const auto detailBegin = std::chrono::steady_clock::now();
                // Every full-size frame of the burst contributes its high-pass; the base comes first so layer 0 is the
                // merge reference. The frames are streamed from the journal one at a time (see readHybridFrame), so no
                // pass needs the whole burst resident.
                std::uint32_t baseLayer = 0;
                if (hybridFullCount > 0) baseLayer = std::min<std::uint32_t>(job->hybridBaseIndex, hybridFullCount - 1u);
                rawrcam::capture::multiframe::hybrid_detail::FrameSource source;
                source.count = hybridFullCount;
                source.read = [&, baseLayer](std::uint32_t layer, std::uint8_t* destination) {
                    // Layer 0 is the base; the rest are the burst's other frames in order, the base skipped.
                    const std::uint32_t index =
                        layer == 0 ? baseLayer : (layer <= baseLayer ? layer - 1u : layer);
                    readHybridFrame(index, destination);
                };
                const bool ok = detail.run(source, params, mergeResult->output, mergeResult->outputView, &result);
                detail.reset();
                if (!ok) throw std::runtime_error("hybrid_detail_failed");
                // The base's own frame metadata, on the full grid. The injection output is already in widened
                // codes (Params::codeScale), so black/white are widened with it for the DNG.
                detailFrame = std::make_shared<rawrcam::imaging::RawSnapshot>();
                detailFrame->requestId = requestId;
                detailFrame->timestampNs = hybridBaseMeta->timestampNs;
                detailFrame->width = result.width;
                detailFrame->height = result.height;
                detailFrame->packedRowStrideBytes = result.width * sizeof(std::uint16_t);
                detailFrame->sourceRowStrideBytes = static_cast<int32_t>(detailFrame->packedRowStrideBytes);
                detailFrame->sourcePixelStrideBytes = static_cast<int32_t>(sizeof(std::uint16_t));
                detailFrame->metadata = *hybridBaseMeta;
                detailFrame->colorState = job->referenceColor;
                detailFrame->raw16 = std::move(result.packed16);
                // Padded raw edges, exactly as the base DNG was cropped: the injection ran on the uncropped grid.
                rawrcam::capture::keepCroppedEdges(*detailFrame);
                for (auto& black : detailFrame->metadata.blackLevelPhysicalRggb) black *= params.codeScale;
                detailFrame->metadata.effectiveWhiteLevel *= params.codeScale;
                LOGI("MULTIFRAME_HYBRID_DETAIL lambda=%.2f frames=%u raw=%ux%u merged=%ux%u ms=%.1f",
                     params.fitLambda, hybridFullCount, detailFrame->width, detailFrame->height,
                     params.mergedWidth, params.mergedHeight, wallMs(detailBegin));
            } catch (const std::exception& e) {
                LOGE("MULTIFRAME_HYBRID_DETAIL_FAIL %s", e.what());
                detailFrame.reset();
            }
        }
        // 1A: the reference RAW stays pinned until prepareRgb consumes it for
        // the sensor-clip OR below. Non-reference frames were released by the
        // run callback; the reference release happens after prepareRgb (or
        // here on early exit paths that skip prepareRgb).
        bool referenceReleased = false;
        auto releaseReference = [&]() {
            if (!dumpRzslRequested && !referenceReleased && job->snapshot &&
                (!job->pinsMayRelease || job->pinsMayRelease())) {
                job->snapshot->release(job->frames[job->referenceIndex].raw.ref.frameId);
                referenceReleased = true;
            }
        };
        auto& workerTrace = rawrcam::diagnostics::RuntimeTraceRecorder::instance();
        workerTrace.record(rawrcam::diagnostics::RuntimeTraceStage::MultiframeComplete,
                           job->referenceMetadata.timestampNs, job->refs[job->referenceIndex].frameId, -1, 0, 0,
                           mergeResult->frameCount,
                           static_cast<int64_t>((mergeResult->physicalImageBytes * 1000ull) / (1024ull * 1024ull)));

        if (!stripMode && !detailFrame) try {
            // Projection reads merge-arena output: keep it on the merge queue
            // so no cross-queue handoff is needed (host fence covers readback).
            // The hybrid path replaces this projection with the 50 MP injection.
            outputAdapter.initialize(ctx.vulkan.physicalDevice(), ctx.vulkan.device(), ctx.vulkan.queueFamily(),
                                     mergeSubmit, mergeResult->outputExtent.width, mergeResult->outputExtent.height);
            outputAdapterReady = true;
        } catch (const std::exception& e) {
            LOGE("MULTIFRAME_OUTPUT_INIT_FAIL %s", e.what());
        }

        if (mergedRequested && (outputAdapterReady || detailFrame)) {
            try {
                const auto projection = projectionFor(*mergeResult);
                const auto projectBegin = std::chrono::steady_clock::now();
                if (detailFrame) {
                    mergedFrame = detailFrame;
                    mergedDng.reconstructedGeometry = false;
                    // The merged DNG's NoiseProfile is measured from its own mosaic (every algorithm: the reference
                    // frame's sensor profile describes one frame, and on some devices not even that). Where the mosaic
                    // cannot be measured, the detail output keeps the base's single-frame high frequencies, but its
                    // colour and low-frequency noise come from the merge: scale the base profile by the burst averaging.
                    mergedDng.measureNoiseProfile = true;
                    if (tuning.mergeAlgorithm != kMergeAlgorithmRexture && job->metadata.size() == job->frames.size())
                        mergedDng.noiseVarianceScale = mergedNoiseVarianceScale(job->metadata, job->referenceIndex);
                    LOGI("MULTIFRAME_DNG_16BIT scale=%.3f white=%.0f source=hybrid detail=1",
                         rawr::raw_multiframe_output::sixteenBitCodeScale(hybridBaseMeta->effectiveWhiteLevel),
                         mergedFrame->metadata.effectiveWhiteLevel);
                } else {
                    auto mergedPacked = stitched ? std::move(*stitched) : projectMerged(*mergeResult);
                    if (!stitched) projectMs = wallMs(projectBegin);
                    mergedFrame = makeCaptured(std::move(mergedPacked));
                    // DNG BlackLevel/WhiteLevel follow the widened code range.
                    for (auto& black : mergedFrame->metadata.blackLevelPhysicalRggb) black *= projection.codeScale;
                    mergedFrame->metadata.effectiveWhiteLevel *= projection.codeScale;
                    mergedDng.reconstructedGeometry = false;
                    // The merged DNG's NoiseProfile is measured from its own mosaic (every algorithm: the reference
                    // frame's sensor profile describes one frame, and on some devices not even that). Where the mosaic
                    // cannot be measured, HDR+ Quality (an exposure-weighted mean on the raw grid) falls back to the
                    // reference profile scaled by its closed-form noise; Rexture (per-pixel weights) has none and keeps
                    // the reference profile.
                    mergedDng.measureNoiseProfile = true;
                    if (tuning.mergeAlgorithm != kMergeAlgorithmRexture && job->metadata.size() == job->frames.size()) {
                        mergedDng.noiseVarianceScale = mergedNoiseVarianceScale(job->metadata, job->referenceIndex);
                        LOGI("MULTIFRAME_DNG_NOISE shot=%.4f read=%.4f", (*mergedDng.noiseVarianceScale)[0],
                             (*mergedDng.noiseVarianceScale)[1]);
                    }
                    LOGI("MULTIFRAME_DNG_16BIT scale=%.3f white=%.0f source=%s detail=0", projection.codeScale,
                         mergedFrame->metadata.effectiveWhiteLevel,
                         projection.sourceIsCfaR32f ? "r32f" : "rgba16f");
                }
                {
                    // Core merge/alignment stages were populated right after
                    // coordinator.run() (shared by both horizons); only the
                    // DNG-horizon projection time attaches here.
                    mfStages.baseReadMs = baseReadMs;
                    mfStages.projectMs = projectMs;
                    const std::string filmBlock = (work->filmEnabled && !mergedJpeg.output.filmDescription.empty())
                                                      ? mergedJpeg.output.filmDescription
                                                      : "";
                    const std::uint32_t outWidth =
                        detailFrame ? mergedFrame->width : mergeResult->outputExtent.width;
                    const std::uint32_t outHeight =
                        detailFrame ? mergedFrame->height : mergeResult->outputExtent.height;
                    mergedDng.imageDescription =
                        buildExifHeader() +
                        buildParametersBlock(tuningView, outputInfo, toneUi, filmBlock, work->filmEnabled,
                                             mergeResult->frameCount, outWidth, outHeight, hybridFullRes) +
                        buildSharpnessSection(baseFrameMode, job->pressWindowBase ? job->pressWindowScores : sharpnessScores, job->referenceIndex,
                                              static_cast<std::uint32_t>(job->frames.size()),
                                              tuning.mergeAlgorithm == kMergeAlgorithmRexture, job->pressWindowBase) +
                        "\nTIMINGS (through CFA projection): " +
                        rawrcam::encoding::jpeg::formatMs1(
                            dngSubtotalMs(baseReadMs, mfStages.multiframeTotalMs(), projectMs)) +
                        " ms\n" + formatMultiframeTimings(mfStages, baseFrameMode) +
                        formatOutputProjection(baseReadMs, projectMs) +
                        "\n(Processing subtotal excludes capture, queue, burst save/load and output encoding/write.)\n" +
                        (work->acceptedAt != std::chrono::steady_clock::time_point{}
                             ? "Elapsed since capture accepted (before DNG encoding/write): " +
                                   rawrcam::encoding::jpeg::formatMs1(wallMs(work->acceptedAt)) + " ms\n"
                             : "");
                }
                auto context = std::move(mergedDng);
                rawrcam::capture::persistence::attachFrameRecipes(context, *mergedFrame);
                mergedStarted = mergedWriter.start(mergedFrame, std::move(context));
                if (!mergedStarted) {
                    failDng(mergedDisplayName, "merged_dng_start_rejected");
                    mergedPublished = true;
                }
            } catch (const std::exception& e) {
                mergedDng.outputFd.reset();
                failDng(mergedDisplayName, std::string("merged_projection_failed: ") + e.what());
                mergedPublished = true;
            }
        } else if (mergedRequested) {
            mergedDng.outputFd.reset();
            failDng(mergedDisplayName, "merged_projection_unavailable");
            mergedPublished = true;
        }
        // The hybrid JPEG renders from the 50 MP hybrid RGB directly when prepareRgb succeeded; otherwise (or when the
        // direct RGB path is unavailable) it falls back to developing the 50 MP detail-injected CFA.
        if (detailFrame && jpegRequested && !hybridRgbReady) hybridJpegFrame = detailFrame;

        // Keep only the packed merged CFA + clip mask for multiframe JPEG, so merge
        // scratch can be released before the demosaic/render allocations. The
        // JPEG path demosaics the merged mosaic with the still Dual demosaicer:
        // the merge's own per-channel reconstruction is softer on fine texture.
        // DNG stays CFA (host copy in mergedFrame already done by
        // projectMerged/copyMapped). A prepare failure must only fail JPEG: the
        // DNG writer already holds a valid host copy, so never let it reach the
        // outer catch (which would mark the DNG as merge_failed).
        bool rgbPrepareFailed = false;
        bool sensorClipOrApplied = false;
        if (hybridRgbReady) {
            sensorClipOrApplied = outputAdapter.sensorClipOrApplied();
            releaseReference();
        } else if (jpegRequested && outputAdapterReady && !hybridJpegFrame) {
            try {
                const auto lsc = rawrcam::develop::highlight::LensShadingMapSnapshot::fromMetadata(
                    job->referenceMetadata, mergedJpeg.develop.lensShadingCorrectionEnabled);
                {
                    const auto& g = job->referenceMetadata.lensShadingMap;
                    float lo = 0.0f, hi = 0.0f;
                    std::size_t bad = 0, finite = 0;
                    for (const float v : g) {
                        if (!std::isfinite(v)) {
                            ++bad;
                            continue;
                        }
                        lo = (finite == 0 || v < lo) ? v : lo;
                        hi = (finite == 0 || v > hi) ? v : hi;
                        ++finite;
                    }
                    LOGI("MULTIFRAME_LSC_MAP enabled=%d map=%ux%u values=%zu min=%.3f max=%.3f nonfinite=%zu used=%d",
                         mergedJpeg.develop.lensShadingCorrectionEnabled ? 1 : 0, job->referenceMetadata.lensShadingMapWidth,
                         job->referenceMetadata.lensShadingMapHeight, g.size(), lo, hi, bad, lsc.valid() ? 1 : 0);
                }
                outputAdapter.releaseDngResources();
                // 1A sensor OR: reference RAW (R16U, pre-LSC/WB) supplies
                // per-phase truth that merge dilution can hide. Applied only
                // when reference geometry matches the merged grid (scale 1x);
                // otherwise the adapter keeps derived-only behavior.
                rawr::raw_multiframe_output::SensorClipParams sensorClip{};
                if (job->referenceIndex < job->frames.size() &&
                    job->frames[job->referenceIndex].raw.view != VK_NULL_HANDLE) {
                    sensorClip.refRawView = job->frames[job->referenceIndex].raw.view;
                    sensorClip.refWidth = ctx.rawWidth;
                    sensorClip.refHeight = ctx.rawHeight;
                    sensorClip.cfa = ctx.cfa;
                    sensorClip.blackByPhase = job->referenceMetadata.blackLevelPhysicalRggb;
                    sensorClip.whiteLevel = job->referenceMetadata.effectiveWhiteLevel;
                    sensorClip.clipThreshold = 0.995f;
                }
                const auto rgbPrepBegin = std::chrono::steady_clock::now();
                if (nativeRgb) {
                    // Rexture's red / blue between their own CFA sites alias into broad false-colour bands on fine
                    // texture; prepareRgb takes their smooth colour from the sites (see SiteChromaParams).
                    const auto wb = rawrcam::color::collapseRggbToRgb(job->referenceColor.baselineWbRggb);
                    rawr::raw_multiframe_output::SiteChromaParams siteChroma{};
                    siteChroma.enabled = wb[1] > 0.0f;
                    siteChroma.cfa = ctx.cfa;
                    siteChroma.whiteBalanceR = siteChroma.enabled ? wb[0] / wb[1] : 1.0f;
                    siteChroma.whiteBalanceB = siteChroma.enabled ? wb[2] / wb[1] : 1.0f;
                    if (mergeResult->noiseEstimated) {   // merged noise: burst fit / frames, as the multiframe chroma denoise
                        const float frames = mergeResult->effectiveFrames > 0.0f
                                                 ? std::max(mergeResult->effectiveFrames, 1.0f)
                                                 : float(std::max<std::uint32_t>(mergeResult->frameCount, 1u));
                        const auto& n = mergeResult->estimatedNoise;
                        siteChroma.noiseSlope =
                            .25f * (n.slopeBySite[0] + n.slopeBySite[1] + n.slopeBySite[2] + n.slopeBySite[3]) / frames;
                        siteChroma.noiseOffset =
                            .25f * (n.offsetBySite[0] + n.offsetBySite[1] + n.offsetBySite[2] + n.offsetBySite[3]) / frames;
                    }
                    outputAdapter.prepareRgb(mergeResult->outputView, lsc.width, lsc.height, lsc.gains, sensorClip,
                                             siteChroma);
                } else
                    outputAdapter.preparePackedCfa(mergeResult->outputView, lsc.width, lsc.height, lsc.gains, sensorClip);
                rgbPrepMs = wallMs(rgbPrepBegin);
                sensorClipOrApplied = outputAdapter.sensorClipOrApplied();
                LOGI("MULTIFRAME_SENSOR_CLIP applied=%d ref=%ux%u out=%ux%u", sensorClipOrApplied ? 1 : 0,
                     sensorClip.refWidth, sensorClip.refHeight, mergeResult->outputExtent.width,
                     mergeResult->outputExtent.height);
            } catch (const std::exception& e) {
                LOGE("MULTIFRAME_RGB_PREPARE_FAIL %s (DNG unaffected)", e.what());
                rgbPrepareFailed = true;
            }
            // Reference pin held for the sensor OR above; release now that
            // prepareRgb has fence-waited the merged+raw reads.
            releaseReference();
        } else {
            outputAdapter.reset();
            outputAdapterReady = false;
            releaseReference();
        }
        {
            // ORDERING: prepareRgb above synchronously copies linear_output
            // (fence-waited inside prepareRgb) before releaseScratch below
            // destroys the merge arena. Do not swap: the merge output view
            // must be consumed before the arena is released (UAF otherwise).
            const long pages = sysconf(_SC_PHYS_PAGES);
            const long pageSize = sysconf(_SC_PAGESIZE);
            const unsigned long long totalRam =
                (pages > 0 && pageSize > 0)
                    ? static_cast<unsigned long long>(pages) * static_cast<unsigned long long>(pageSize)
                    : 0ull;
            // Retain only what the next burst can use without starving the
            // still render that follows this one. The old freeram test ignores
            // reclaimable cache and would keep a multi-GiB 50 MP arena next to
            // the JPEG render. Arena bytes are the merge run's own report.
            constexpr std::uint64_t kMaxRetainedArenaBytes = 1536ull * 1024u * 1024u;
            constexpr std::uint64_t kRetainHeadroomBytes = 4ull * 1024u * 1024u * 1024u;
            const std::uint64_t arenaBytes = mergeResult->physicalImageBytes + mergeResult->physicalBufferBytes;
            const std::uint64_t availRam = readMemAvailableBytes();
            const bool retainArena = totalRam >= 12ull * 1024ull * 1024ull * 1024ull &&
                                     arenaBytes <= kMaxRetainedArenaBytes &&
                                     availRam >= arenaBytes + kRetainHeadroomBytes;
            LOGI("MULTIFRAME_ARENA retain=%d totalRamGB=%.1f availMB=%.0f arenaMB=%.0f", retainArena ? 1 : 0,
                 double(totalRam) / (1024.0 * 1024.0 * 1024.0), double(availRam) / (1024.0 * 1024.0),
                 double(arenaBytes) / (1024.0 * 1024.0));
            if (!retainArena || stripJpeg) coordinator.releaseScratch();
        }

        // A hybrid burst renders its JPEG from the 50 MP CFA later; running the
        // 12.5 MP merge-RGB path here would consume the JPEG output fd.
        if (jpegRequested && !hybridJpegFrame) {
            // Declared outside try so the catch below can release mapped
            // pixels after a worker exception (persistent-engine poison).
            develop::rendered::StillImageRenderer localRendered(ctx.filesDir);
            // Per capture, like the single-frame still demosaicers. VNG4 alone
            // has no merged-CFA entry point and falls back to RCD+VNG4.
            develop::demosaic::amaze::AmazeStillProcessor mergedAmaze;
            develop::demosaic::dual::DualStillProcessor mergedDual;
            develop::demosaic::rcd::RcdStillProcessor mergedRcd;
            develop::rendered::StillImageRenderer& rendered =
                ctx.persistentEngine ? ctx.renderedStill : localRendered;
            try {
                if (!job->referenceMetadata.cameraContext) {
                    throw std::runtime_error("missing_camera_context");
                }
                const auto& camera = *job->referenceMetadata.cameraContext;
                const uint32_t turns = rawrcam::geometry::presentationQuarterTurns(
                    camera.geometry.sensorOrientationDegrees, mergedJpeg.output.deviceRotationDegrees);
                mergedJpeg.output.exifOrientation = turns == 1u ? 6u : (turns == 2u ? 3u : (turns == 3u ? 8u : 1u));
                const auto& exifSource = hybridRgbReady ? job->hybridBaseMetadata : job->referenceMetadata;
                mergedJpeg.output.exposureTimeNs = exifSource.exposureTimeNs;
                mergedJpeg.output.sensitivity = exifSource.sensitivity;
                mergedJpeg.output.aperture = job->referenceMetadata.aperture;
                mergedJpeg.output.focalLengthMm = job->referenceMetadata.focalLengthMm;
                mergedJpeg.output.digitalZoomRatio = rawrcam::encoding::jpeg::captureDigitalZoomRatio(
                    camera.geometry.activeArray, job->referenceMetadata.scalerCropRegion);
                mergedJpeg.output.captureSensorSizeMm = camera.sensorPhysicalSizeMm;
                mergedJpeg.output.captureLensFacing = camera.lensFacing;
                const auto widestAperture = rawrcam::encoding::widestLensAperture(camera.availableApertures);
                mergedJpeg.output.captureLensOptics =
                    rawrcam::encoding::lensIdentityOptics(camera.availableFocalLengthsMm, widestAperture);
                mergedJpeg.output.lensSpecification =
                    rawrcam::encoding::lensSpecification(camera.availableFocalLengthsMm, widestAperture);
                mergedJpeg.output.maxApertureValue = rawrcam::encoding::lensApertureValue(widestAperture);
                if (rgbPrepareFailed) {
                    throw std::runtime_error("merged_rgb_prepare_failed");
                }
                if (outputAdapter.rgbImage() == VK_NULL_HANDLE || outputAdapter.clipView() == VK_NULL_HANDLE) {
                    throw std::runtime_error("merged_cfa_unavailable");
                }
                const bool directRgb = nativeRgb || hybridRgbReady;
                const std::uint32_t mergedW = hybridRgbReady ? hybridRgbWidth : mergeResult->outputExtent.width;
                const std::uint32_t mergedH = hybridRgbReady ? hybridRgbHeight : mergeResult->outputExtent.height;
                const auto demosaicBegin = std::chrono::steady_clock::now();
                const auto geometry = develop::StillDemosaicGeometry::SensorNative;
                VkQueue demosaicQueue = useMfQueue ? mfQueue : VK_NULL_HANDLE;
                std::mutex* demosaicMutex = useMfQueue ? &ctx.vulkan.mfSubmitMutex() : nullptr;
                std::optional<develop::demosaic::StillCompletion> demosaicDone;
                VkImage demosaicedImage = VK_NULL_HANDLE;
                VkImageView demosaicedView = VK_NULL_HANDLE;
                auto runDemosaic = [&](auto& processor, auto&& start) {
                    if (!start()) throw std::runtime_error("merged_demosaic_start_rejected");
                    while (!(demosaicDone = processor.pollCompletion())) {
                        std::this_thread::sleep_for(std::chrono::milliseconds(2));
                    }
                    if (!demosaicDone->success)
                        throw std::runtime_error("merged_demosaic_failed: " + demosaicDone->error);
                    processor.releaseWorkspaceKeepOutput();
                    demosaicedImage = processor.outputImage();
                    demosaicedView = processor.outputView();
                };
                const auto algorithm = mergedJpeg.develop.demosaicAlgorithm;
                if (directRgb) {
                    // The merged/hybrid RGB (LSC applied, clamped) is already the render input.
                    demosaicDone.emplace();
                    demosaicDone->success = true;
                    demosaicedImage = outputAdapter.rgbImage();
                    demosaicedView = outputAdapter.rgbView();
                    if (hybridRgbReady) {
                        outputInfo.demosaicLabel = hybridDemosaicApplied
                                                       ? "luma demosaic (" + hybridDemosaicLabel + "), hybrid chroma"
                                                       : "none (hybrid RGB native)";
                        outputInfo.jpegInput = hybridDemosaicApplied
                                                   ? "50 MP hybrid RGB + luma demosaic"
                                                   : "50 MP hybrid RGB (direct, no re-demosaic)";
                    } else {
                        outputInfo.demosaicLabel = "none (Rexture merged RGB)";
                    }
                    outputInfo.dualLabel = "n/a";
                } else if (algorithm == develop::DemosaicAlgorithm::Amaze) {
                    mergedAmaze.configure(ctx.vulkan, ctx.queue0Mutex, camera.cameraContextGeneration,
                                          camera.cameraId, mergedW, mergedH, ctx.cfa, geometry, demosaicQueue,
                                          demosaicMutex, /*externalPackedInput=*/true);
                    runDemosaic(mergedAmaze, [&] {
                        return mergedAmaze.startExternalPacked(outputAdapter.rgbImage(), outputAdapter.rgbView(),
                                                         job->referenceColor.baselineWbRggb, requestId,
                                                         job->referenceMetadata.timestampNs);
                    });
                    outputInfo.demosaicLabel = "AMaZE (merged CFA)";
                    outputInfo.dualLabel = "n/a";
                } else if (algorithm == develop::DemosaicAlgorithm::Rcd) {
                    mergedRcd.configure(ctx.vulkan, ctx.queue0Mutex, camera.cameraContextGeneration, camera.cameraId,
                                        mergedW, mergedH, ctx.cfa,
                                        develop::demosaic::rcd::RcdStillInputMode::SharedHighlightPacked, geometry,
                                        demosaicQueue, demosaicMutex, /*externalPackedInput=*/true);
                    runDemosaic(mergedRcd, [&] {
                        return mergedRcd.startExternalPacked(outputAdapter.rgbImage(), outputAdapter.rgbView(),
                                                             requestId, job->referenceMetadata.timestampNs);
                    });
                    outputInfo.demosaicLabel = "RCD (merged CFA)";
                    outputInfo.dualLabel = "n/a";
                } else {
                    const bool amazePrimary = algorithm == develop::DemosaicAlgorithm::DualAmazeVng4;
                    mergedDual.configure(ctx.vulkan, ctx.queue0Mutex, camera.cameraContextGeneration, camera.cameraId,
                                         mergedW, mergedH, ctx.cfa, mergedJpeg.develop.dualAutoContrast,
                                         mergedJpeg.develop.dualContrastPercent,
                                         mergedJpeg.develop.pipelineDiagnosticsEnabled, geometry, demosaicQueue,
                                         demosaicMutex, /*externalPackedInput=*/true,
                                         amazePrimary ? ::dual::Primary::Amaze : ::dual::Primary::Rcd);
                    runDemosaic(mergedDual, [&] {
                        return mergedDual.startExternalPacked(outputAdapter.rgbImage(), outputAdapter.rgbView(),
                                                              requestId, job->referenceMetadata.timestampNs,
                                                              job->referenceColor.baselineWbRggb);
                    });
                    outputInfo.demosaicLabel = std::string(mergedDual.algorithmName()) + " (merged CFA)";
                    outputInfo.dualLabel =
                        mergedJpeg.develop.dualAutoContrast
                            ? std::string("auto")
                            : rawrcam::encoding::jpeg::formatMs1(mergedJpeg.develop.dualContrastPercent) + "%";
                }
                const double demosaicMs = wallMs(demosaicBegin);
                VkImage clipStateImage = outputAdapter.clipImage();
                VkImageView clipStateView = outputAdapter.clipView();
                if (demosaicedImage == VK_NULL_HANDLE || demosaicedView == VK_NULL_HANDLE ||
                    clipStateView == VK_NULL_HANDLE) {
                    throw std::runtime_error("merged_demosaic_output_unavailable");
                }
                LOGI("MULTIFRAME_JPEG_INPUT mode=merged_cfa demosaic=%s requestId=%llu raw=%ux%u setupMs=%.1f demosaicMs=%.1f",
                     outputInfo.demosaicLabel.c_str(), static_cast<unsigned long long>(requestId), mergedW, mergedH,
                     demosaicDone->setupMs, demosaicMs);

                const rawrcam::color::math::Vec3 whiteBalanceRgb =
                    rawrcam::color::collapseRggbToRgb(job->referenceColor.baselineWbRggb);
                RenderedStillContext renderedContext{};
                if (job->referenceMetadata.cameraContext)
                    renderedContext.dcpProfile = job->referenceMetadata.cameraContext->dcpProfile;
                renderedContext.dcpWeight1 = job->referenceColor.calibrationWeight1;
                renderedContext.requestId = requestId;
                renderedContext.timestampNs = job->referenceMetadata.timestampNs;
                renderedContext.width = mergedW;
                renderedContext.height = mergedH;
                renderedContext.presentationQuarterTurns = turns;
                renderedContext.whiteBalanceRgb = whiteBalanceRgb;
                renderedContext.cameraToWorkingColumnMajor =
                    rawrcam::color::math::cameraToWorkingColumnMajor(job->referenceColor.cameraToLinearSrgbRowMajor);
                renderedContext.tonemapParams = frozenTonemap;
                // Film state rides the merge job (same shutter-time snapshot
                // semantics as single-frame): full look + sensor matrix.
                renderedContext.filmEnabled = work->filmEnabled;
                renderedContext.filmTiled = uint64_t(renderedContext.width) * renderedContext.height >= 12000000u &&
                                            (!work->filmLook.grainEnabled || work->filmLook.grainModel != 2);
                renderedContext.filmLook = work->filmLook;
                renderedContext.sensorToLinearSrgb = job->referenceColor.cameraToLinearSrgbRowMajor;
                develop::applyDevelopSettings(renderedContext, mergedJpeg.develop);
                // The single-frame denoisers (Image > Denoise: wavelet) never
                // runs here; Kotlin resolves them off and native
                // enforces it. The multiframe Chroma Denoise toggle instead runs
                // the profiled wavelet chroma-only (forceY 0: luma untouched) on
                // the merged image, with the burst-fitted green noise divided by
                // the merged frame count (the merged noise level). A larger
                // assumed noise makes the wavelet's per-band thresholds erase
                // texture, so the single-frame profile is never used.
                renderedContext.denoiseStrength = 0.0f;
                outputInfo.chromaDenoiseLabel = "off";
                if (mergedJpeg.develop.multiframeChromaDenoise) {
                    const auto& n = mergeResult->estimatedNoise;
                    // HDR+ Quality reports the frames' worth of averaging the merged image got: frames gated out of moving
                    // tiles do not lower the noise there. Rexture divides by the burst, but at most by
                    // kRextureChromaModelFrames: its grain evening (rx_even) already holds the merged colour noise at one
                    // level from about 4 frames on (a 12-frame burst left as much as a 4-frame one), so dividing by the
                    // whole burst weakened this denoise 3x from 4 to 12 frames and 12-frame shots kept 2.6x the colour
                    // noise of 4-frame ones. Capped, 8 and 12 frames come out as clean as 4 and keep more colour detail;
                    // 2 and 4 frames are unchanged.
                    constexpr std::uint32_t kRextureChromaModelFrames = 4u;
                    const float frames =
                        mergeResult->effectiveFrames > 0.0f
                            ? std::max(mergeResult->effectiveFrames, 1.0f)
                            : float(std::clamp<std::uint32_t>(mergeResult->frameCount, 1u, kRextureChromaModelFrames));
                    const float a = .5f * (n.slopeBySite[1] + n.slopeBySite[2]) / frames;
                    const float b = .5f * (n.offsetBySite[1] + n.offsetBySite[2]) / frames;
                    if (mergeResult->noiseEstimated && std::isfinite(a) && a > 0.0f && std::isfinite(b) && b >= 0.0f) {
                        renderedContext.denoiseStrength = 1.0f;
                        renderedContext.denoiseDetail = 1.0f;
                        renderedContext.denoiseForceY = 0.0f;
                        // 5 wavelet scales (about 1 to 32 px), not 7: the 64 and 128 px scales cost about half the denoise
                        // (12 MP on the Mac: 142 -> 69 ms) and change nothing visible on 2-4 frame ISO 700-1300 bursts (large
                        // flat areas 2-5 % more colour variation, chart noise within 3 %, colour kept and edges slightly better).
                        renderedContext.denoiseMaxScale = 5;
                        // Colour axes of the white-balanced image on an exact VST: darktable's rows (built for
                        // white-balanced input) on this pre-WB image left pre-WB grey alone, magenta / green after
                        // white balance, so with luma untouched that noise survived at every scale as blotches.
                        renderedContext.denoiseWbColourAxes = true;
                        // Colour thresholds from the noise (k x band noise) with the garrote shrink, not darktable's
                        // BayesShrink: that takes the signal from the whole tile, ~0 in a mostly neutral tile, so every
                        // colour detail went (small coloured objects kept 7-45% of their colour) whatever the force.
                        // k 0.75 on synthetic 7-frame Rexture noise, deep / dark / mid grey (tmp/crush/tradeoff.py):
                        // colour noise left 7 / 6 / 5% (shipping 13 / 11 / 9%), at the 32 px blotch scale 4 / 3 / 3%
                        // (36 / 11 / 6%); object colour kept 29-64 / 39-83 / 43-92% (17-30 / 8-33 / 7-45%); edge bleed
                        // as without denoise.
                        renderedContext.denoiseNoiseThresholdUv = 0.75f;
                        renderedContext.denoiseGarrote = true;
                        // The merged image reaching the render carries lens shading (prepareRgb / preparePackedCfa apply
                        // renderedContext.lensShading): a corner with gain g holds g to g^2 times the noise variance the
                        // burst model gives, and was left blotchy. Scale the model by the gain.
                        renderedContext.denoiseShadingAware = true;
                        renderedContext.denoiseEdgeK = 0.2f;
                        renderedContext.denoiseNoiseA = a;
                        renderedContext.denoiseNoiseB = b;
                        outputInfo.chromaDenoiseLabel =
                            "wavelet chroma (burst noise / " + std::to_string(frames) + ")";
                    } else {
                        outputInfo.chromaDenoiseLabel = "skipped (no burst noise fit)";
                    }
                }
                renderedContext.multiframeSensorClipOrApplied = sensorClipOrApplied;
                renderedContext.clipFromMultiframe = true;
                renderedContext.diagnosticsEnabled = mergedJpeg.develop.pipelineDiagnosticsEnabled;
                renderedContext.cfaPattern = camera.rawPreviewCfa;
                // Direct-RGB (native RGB / hybrid Rexture): the render input is
                // full-colour RGB, not a mosaiced CFA grid. Capture sharpening
                // and coloropp must not select a channel by CFA site parity.
                renderedContext.renderInputFullRgb = directRgb;
                renderedContext.lensShading = develop::highlight::LensShadingMapSnapshot::fromMetadata(
                    job->referenceMetadata, mergedJpeg.develop.lensShadingCorrectionEnabled);
                // Lens profile calibration scaled to the merge output (Camera2's
                // pixel-array model doesn't fit merged or super-resolved grids).
                if (capture::applyProfileLensDistortion(renderedContext, *job->referenceMetadata.cameraContext,
                                                        renderedContext.width, renderedContext.height,
                                                        mergedJpeg.develop.distortionCorrectionEnabled) &&
                    renderedContext.distortionCorrectionEnabled)
                    LOGI("DISTORTION_CORRECTION_APPLY model=rational source=profile merged=%ux%u",
                         renderedContext.width, renderedContext.height);
                renderedContext.ultraHdrEnabled = mergedJpeg.output.ultraHdr.enabled;
                const auto& uh = mergedJpeg.output.ultraHdr;
                renderedContext.gainmapParams = uh.toGainmapParams();
                const auto& crop = job->referenceMetadata.cameraContext;
                // Fit the same pixels the JPEG writer will encode. Diagnostics sample the original wide map.
                const bool cropEdges = crop && (crop->cropLeft || crop->cropRight || crop->cropTop || crop->cropBottom);
                const uint64_t pixels = uint64_t(renderedContext.width) * renderedContext.height;
                if (tuning.mergeAlgorithm == kMergeAlgorithmRexture && uh.enabled && uh.fullResMap &&
                    uh.gamma == 1.f && uh.gainMapMinLog2 == 0.f && uh.gainMapMaxLog2 > 0.f &&
                    uh.offsetSdr > 0.f && uh.offsetHdr > 0.f &&
                    !cropEdges && !renderedContext.diagnosticsEnabled && pixels <= 13'000'000)
                    renderedContext.gainMapFitParams = uh;
                // HDR gainmap input is camera RGB: same calibrated matrix the
                // tonemap/film path uses (never the AP1->sRGB default).
                renderedContext.gainmapCstRowMajor = job->referenceColor.cameraToLinearSrgbRowMajor;
                renderedContext.hasGainmapCst = true;
                // Scene-exposure match (see SingleFrameCoordinator): the SDR
                // base contains the capture exposure gain, the HDR tap does
                // not. frozenTonemap carries aePostGain + exposureEV for the
                // tonemap path; the film path mirrors its folded EV.
                if (renderedContext.filmEnabled) {
                    renderedContext.gainmapParams.hdrExposure =
                        std::exp2(rawrcam::color::filmExposureEv(renderedContext.filmLook, frozenTonemap.aePostGain));
                } else {
                    renderedContext.gainmapParams.hdrExposure =
                        std::max(frozenTonemap.aePostGain, 1.0e-6f) * std::exp2(frozenTonemap.exposureEV);
                }
                // Persistent-engine toggle (Settings > Experimental > Persistent
                // Engine): member reuse across captures vs. a function-local
                // with today's per-capture lifecycle, bit-for-bit. On the
                // persistent path release pixels only so cached engines
                // survive; reset() would recompile the gainmap compute
                // pipeline every shot. reset() still self-heals leaked
                // busy/completion state on the per-capture path.
                LOGI("MULTIFRAME_RENDER_ENGINE mode=%s", ctx.persistentEngine ? "persistent" : "per-capture");
                if (ctx.persistentEngine) {
                    rendered.releasePixels();
                } else {
                    rendered.reset();
                }
                rendered.setAssetManager(ctx.assetManager);
                // Still chain on the multiframe queue when present: the film
                // render alone holds the GPU ~500ms, which would stall every
                // preview submit behind it in queue0's FIFO. Same family, so
                // no ownership transfers; CPU fence-waits already order the
                // demosaic -> render handoff across queues.
                if (!rendered.start(ctx.vulkan, ctx.queue0Mutex, renderedContext, demosaicedImage, demosaicedView,
                                    clipStateImage, clipStateView, useMfQueue ? mfQueue : VK_NULL_HANDLE,
                                    useMfQueue ? &ctx.vulkan.mfSubmitMutex() : nullptr)) {
                    throw std::runtime_error("merged_render_start_rejected");
                }
                std::optional<RenderedStillCompletion> renderedDone;
                while (!renderedDone) {
                    renderedDone = rendered.pollCompletion();
                    if (!renderedDone) {
                        std::this_thread::sleep_for(std::chrono::milliseconds(5));
                    }
                }
                if (renderedDone->filmFallbackMemory) {
                    persistence::markFilmFallback(persistence::jobPath(ctx.filesDir, baseDisplayName));
                    mergedJpeg.output.outputFd.reset();
                    JpegWriteCompletion fallback{};
                    fallback.requestId = requestId;
                    fallback.displayName = jpegDisplayName;
                    fallback.error = "film_memory_saved_as_dng";
                    fallback.filmFallbackMemory = true;
                    publishJpeg(fallback);
                    jpegPublished = true;
                    rendered.releasePixels();
                } else {
                    if (!renderedDone->success) {
                        throw std::runtime_error(renderedDone->error);
                    }
                    mergedJpeg.output.colorProcessingMs = renderedDone->colorProcessingMs;
                    mergedJpeg.output.highlightReconstructionMs = renderedDone->highlightReconstructionMs;
                    mergedJpeg.output.refinementMs = renderedDone->refinementMs;
                    mergedJpeg.output.tonemapMs = renderedDone->tonemapMs;
                    mergedJpeg.output.denoiseMs = renderedDone->denoiseMs;
                    mergedJpeg.output.gainmapMs = renderedDone->gainmapMs;
                    mergedJpeg.output.postTailMs = renderedDone->postTailMs;
                    mergedJpeg.output.captureSharpenMs = renderedDone->captureSharpenMs;
                    mergedJpeg.output.highlightStage = renderedDone->highlightStage;
                    mergedJpeg.output.defringeEnabled = renderedDone->defringeEnabled;
                    mergedJpeg.output.renderSetupMs = renderedDone->renderSetupMs;
                    mergedJpeg.output.renderEngineBuildMs = renderedDone->engineBuildMs;
                    mergedJpeg.output.demosaicSetupMs = demosaicDone->setupMs;
                    mergedJpeg.output.queueGapsMs = renderedDone->queueGapsMs;
                    mergedJpeg.output.readbackMs = renderedDone->readbackMs;
                    mergedJpeg.output.filmRendered = renderedDone->filmRendered;
                    mergedJpeg.output.filmFallbackMemory = renderedDone->filmFallbackMemory;
                    // Demosaic covers the CFA packing and the merged-CFA demosaic.
                    mergedJpeg.output.demosaicMs = rgbPrepMs + demosaicMs;
                    mergedJpeg.output.renderTotalMs = mergedJpeg.output.demosaicMs + renderedDone->totalMs;
                    // The JPEG description is what gallery apps (e.g. Google Photos)
                    // show. Assembled here — after render — so the film block
                    // reflects what actually rendered rather than what was
                    // requested: film can fall back to tonemap (RAM gate, record
                    // fault) after the intent was frozen. The writer appends the
                    // unified TIMINGS section post-encode. (The merged DNG keeps
                    // the shutter-time intent: it is written before render runs.)
                    {
                        const bool filmActual =
                            mergedJpeg.output.filmRendered && !mergedJpeg.output.filmDescription.empty();
                        const std::string filmBlock = filmActual ? mergedJpeg.output.filmDescription : "";
                        mergedJpeg.output.imageDescription =
                            buildExifHeader() +
                            buildParametersBlock(tuningView, outputInfo, toneUi, filmBlock, filmActual,
                                                 mergeResult->frameCount, mergedW, mergedH, hybridFullRes) +
                            buildSharpnessSection(baseFrameMode, job->pressWindowBase ? job->pressWindowScores : sharpnessScores, job->referenceIndex,
                                                  static_cast<std::uint32_t>(job->frames.size()),
                                                  tuning.mergeAlgorithm == kMergeAlgorithmRexture, job->pressWindowBase);
                        // mergeResult is engaged here (a run failure jumps to the
                        // outer catch); guard anyway so a future early-exit path
                        // can never emit an all-zero multiframe block.
                        mergedJpeg.output.hasMultiframeTimings = mergeResult.has_value();
                        mergedJpeg.output.multiframeTimingsBlock = formatMultiframeTimings(mfStages, baseFrameMode);
                        mergedJpeg.output.multiframeTotalMs = mfStages.multiframeTotalMs();
                        mergedJpeg.output.mfBaseReadMs = baseReadMs;
                        mergedJpeg.output.mfProjectMs = projectMs;
                        mergedJpeg.output.mfRgbPrepMs = rgbPrepMs;
                        mergedJpeg.output.mfDirectRgb = directRgb;
                        mergedJpeg.output.acceptedAt = work->acceptedAt;
                    }
                    JpegCaptureWriter jpegWriter;
                    auto jpegContext = std::move(mergedJpeg);
                    jpegContext.output.appliedLensShadingCorrection = jpegContext.develop.lensShadingCorrectionEnabled;
                    jpegContext.output.appliedFccSteps = jpegContext.develop.fccSteps;
                    const bool mfUltraHdr = jpegContext.output.ultraHdr.enabled && rendered.gainmapPixelData() &&
                                            rendered.gainmapPixelBytes() > 0;
                    bool mfWriterAccepted = false;
                    // Padded raw edges: the merge and render ran on the whole
                    // frame; drop them from the JPEG like a single still does.
                    std::uint32_t cropL = 0, cropT = 0, cropR = 0, cropB = 0;
                    if (const auto& cc = job->referenceMetadata.cameraContext) {
                        cropL = cc->cropLeft;
                        cropT = cc->cropTop;
                        cropR = cc->cropRight;
                        cropB = cc->cropBottom;
                    }
                    const auto keptMain = keepRgba8Edges(rendered.pixelData(), rendered.pixelBytes(),
                                                         renderedDone->width, renderedDone->height, ctx.rawWidth,
                                                         ctx.rawHeight, cropL, cropT, cropR, cropB);
                    if (keptMain.cropped)
                        LOGI("MULTIFRAME_EDGE_CROP requestId=%llu jpeg=%ux%u kept=%ux%u left=%u top=%u right=%u bottom=%u",
                             static_cast<unsigned long long>(requestId), renderedDone->width, renderedDone->height,
                             keptMain.width, keptMain.height, cropL, cropT, cropR, cropB);
                    // Declared here, not in the branch: the writer encodes
                    // after start() returns, so kept storage must outlive it.
                    const auto keptMap = mfUltraHdr ? keepRgba8Edges(rendered.gainmapPixelData(),
                                                                     rendered.gainmapPixelBytes(), rendered.gainmapWidth(),
                                                                     rendered.gainmapHeight(), ctx.rawWidth,
                                                                     ctx.rawHeight, cropL, cropT, cropR, cropB)
                                                    : KeptRgba8{};
                    if (mfUltraHdr) {
                        jpegContext.output.fittedGainMap = renderedDone->fittedGainMap;
                        mfWriterAccepted = jpegWriter.startUltraHdr(
                            requestId, keptMain.data, keptMain.bytes, keptMain.width, keptMain.height, keptMap.data,
                            keptMap.bytes, keptMap.width, keptMap.height, std::move(jpegContext.output));
                    } else {
                        if (jpegContext.output.ultraHdr.enabled)
                            LOGI("ULTRAHDR_MAP_MISSING requestId=%llu fallback=legacy_jpeg",
                                 static_cast<unsigned long long>(requestId));
                        mfWriterAccepted = jpegWriter.start(requestId, keptMain.data, keptMain.bytes, keptMain.width,
                                                            keptMain.height, std::move(jpegContext.output));
                    }
                    if (!mfWriterAccepted) {
                        throw std::runtime_error("merged_jpeg_writer_start_rejected");
                    }
                    std::optional<JpegWriteCompletion> jpegDone;
                    while (!jpegDone) {
                        jpegDone = jpegWriter.pollCompletion();
                        if (!jpegDone) {
                            std::this_thread::sleep_for(std::chrono::milliseconds(5));
                        }
                    }
                    publishJpeg(*jpegDone);
                    jpegPublished = true;
                    rendered.releasePixels();
                }
            } catch (const std::exception& e) {
                mergedJpeg.output.outputFd.reset();
                // Release mapped pixels so a worker exception cannot poison
                // the persistent engine: start() rejects while mapped_ is set.
                rendered.releasePixels();
                failJpeg(std::string("merged_jpeg_failed: ") + e.what());
                jpegPublished = true;
            }
        }
        dumpRzsl();
    } catch (const std::exception& e) {
        mergedDng.outputFd.reset();
        if (!mergedPublished) {
            failDng(mergedDisplayName, std::string("merge_failed: ") + e.what());
            mergedPublished = true;
        }
        mergedJpeg.output.outputFd.reset();
        if (!jpegPublished) {
            failJpeg(std::string("merge_failed: ") + e.what());
            jpegPublished = true;
        }
        rawrcam::diagnostics::RuntimeTraceRecorder::instance().record(
            rawrcam::diagnostics::RuntimeTraceStage::MultiframeFail, 0, 0, -1, 0, 0, 1u, 0);
        LOGE("MULTIFRAME_GPU_FAIL %s", e.what());
    }
    dumpRzsl();

    auto awaitDng = [&](DngCaptureWriter& writer, bool started, bool& published) {
        if (!started || published) return;
        std::optional<DngWriteCompletion> done;
        while (!done) {
            done = writer.pollCompletion();
            if (!done) {
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
        }
        publishDng(*done);
        published = true;
    };
    // The strip JPEG develops while the merged DNG writes (the writer keeps its own reference to the frame).
    if (stripJpegFrame) {
        mergedFrame.reset();
        stitched.reset();
        runStripJpeg();
    }
    // Hybrid burst: the JPEG develops from the 50 MP detail-injected CFA, after the merge arena is released.
    if (hybridJpegFrame) {
        try {
            const std::uint32_t hybridW = hybridJpegFrame->width;
            const std::uint32_t hybridH = hybridJpegFrame->height;
            mergedFrame.reset();
            renderCfaJpeg(std::move(hybridJpegFrame),
                          CfaJpegSpec{"hybrid_jpeg", "single-frame demosaic on the 50 MP detail merge",
                                      "50 MP hybrid CFA (12.5 MP merge + base detail)", hybridW, hybridH});
        } catch (const std::exception& e) {
            mergedJpeg.output.outputFd.reset();
            failJpeg(std::string("hybrid_jpeg_failed: ") + e.what());
            LOGE("MULTIFRAME_HYBRID_JPEG_FAIL %s", e.what());
        }
        hybridJpegFrame.reset();
        jpegPublished = true;
    }
    if (startBaseDng) std::exchange(startBaseDng, {})();  // the merge failed before it: the base frame still goes out
    awaitDng(baseWriter, baseStarted, basePublished);
    awaitDng(mergedWriter, mergedStarted, mergedPublished);
    if (!basePublished) failDng(baseDisplayName, "base_dng_not_started");
    if (!mergedPublished) {
        mergedDng.outputFd.reset();
        failDng(mergedDisplayName, "merged_dng_not_started");
    }
    if (!jpegPublished && jpegRequested) {
        mergedJpeg.output.outputFd.reset();
        failJpeg("merged_jpeg_not_started");
    }
    if (!stripJpegPublished) {
        mergedJpeg.output.outputFd.reset();
        failJpeg("strip_jpeg_not_started");
    }
    job->snapshot.reset();
}

}  // namespace rawrcam::capture::multiframe
