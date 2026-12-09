#include "capture/multiframe/MultiframeCaptureCoordinator.h"

#include <android/log.h>
#include <unistd.h>

#include <algorithm>
#include <cmath>
#include <cstdint>

#include "capture/CaptureRequest.h"
#include "capture/multiframe/MergeExposure.h"
#include "diagnostics/logging/RuntimeTraceRecorder.h"
#include "imaging/FrameLimits.h"
#include "vulkan/VulkanContext.h"
namespace rawrcam::capture::multiframe {
namespace {
constexpr const char* kTag = "RawrCamNative";
constexpr std::size_t kMultiframeCaptureFrames = 30u;
// A copied RAW slot becomes snapshot-ready only when its preview fence retires.
// Keep one slot of headroom per in-flight preview frame so shutter capture can
// obtain 30 ready frames without waiting on or starving the realtime pipeline.
constexpr std::size_t kMultiframeRingFrames = kMultiframeCaptureFrames + rawrcam::imaging::kRealtimeFramesInFlight;
// The ring is uncompressed RAW16 on the GPU. Its byte budget is the footprint
// tuned on a 12.5 MP sensor; larger sensors get fewer frames, never more memory.
constexpr std::uint64_t kMultiframeRingByteBudget =
    static_cast<std::uint64_t>(kMultiframeRingFrames) * 4096u * 3072u * sizeof(uint16_t);
std::size_t multiframeRingFrames(uint32_t width, uint32_t height) {
    const std::uint64_t frameBytes = static_cast<std::uint64_t>(width) * height * sizeof(uint16_t);
    const std::size_t minimum = 2u + rawrcam::imaging::kRealtimeFramesInFlight;
    if (frameBytes == 0) return minimum;
    return std::clamp<std::size_t>(static_cast<std::size_t>(kMultiframeRingByteBudget / frameBytes), minimum,
                                   kMultiframeRingFrames);
}

#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, kTag, __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, kTag, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, kTag, __VA_ARGS__)
}  // namespace
MultiframeCaptureCoordinator::MultiframeCaptureCoordinator(vulkan::VulkanContext& context, std::mutex& queueMutex,
                                                           std::string filesDir, PostGain postGain)
    : vulkanContext_(context),
      postGainFor_(std::move(postGain)),
      mfsrService_(std::make_unique<MfsrCaptureService>(context, queueMutex, std::move(filesDir))) {}
MultiframeCaptureCoordinator::~MultiframeCaptureCoordinator() { shutdown(); }

void MultiframeCaptureCoordinator::recordFrame(VkCommandBuffer command, VkImage rawCopy, uint64_t timestampNs,
                                               const metadata::FrameMetadataSnapshot& metadata,
                                               const color::FrameColorTransform& color) {
    if (multiframeFrameRing_) multiframeFrameRing_->observeSubmit(command, rawCopy, timestampNs, metadata, color);
}

std::optional<FrozenBurst> MultiframeCaptureCoordinator::freezeSupportFrames(std::size_t maxFrames) noexcept {
    if (!multiframeFrameRing_) {
        LOGI("FULLSIZE_ZSL_RING_MISSING");
        return std::nullopt;
    }
    try {
        auto burst = multiframeFrameRing_->freeze(maxFrames);
        if (!burst) LOGI("FULLSIZE_ZSL_FREEZE_FAILED requested=%zu ready=%zu", maxFrames,
                         multiframeFrameRing_->frameCount());
        return burst;
    } catch (const std::exception& e) {
        LOGW("FULLSIZE_ZSL_FREEZE_ERROR %s", e.what());
        return std::nullopt;
    } catch (...) {
        LOGW("FULLSIZE_ZSL_FREEZE_ERROR unknown");
        return std::nullopt;
    }
}
void MultiframeCaptureCoordinator::configureFullSize(uint32_t width, uint32_t height, uint32_t cfa,
                                                     uint32_t zslWidth, uint32_t zslHeight) {
    config_ = {width, height, cfa};
    zslWidth_ = zslWidth;
    zslHeight_ = zslHeight;
    configured_ = true;
    fullSizeOnly_ = true;
    resetZsl();
    // The viewfinder ring is allocated here like on any other lens, at the binned preview geometry; the merge
    // service itself keeps the full-size geometry below.
    initializeZslIfNeeded();
    // The service skips the warm arena when its layout would be several GiB:
    // a 50 MP frame needs ~3.1 GiB (HDR+ Quality) to ~3.4 GiB (Rexture)
    // before any input frame, and the system kills the app shortly after the
    // camera opens. Small (12.5 MP) geometries still warm as before.
    mfsrService_->configure(config_, experimentalMultiframeEnabled_);
}
void MultiframeCaptureCoordinator::configure(uint32_t width, uint32_t height, uint32_t cfa) {
    config_ = {width, height, cfa};
    zslWidth_ = width;
    zslHeight_ = height;
    configured_ = true;
    fullSizeOnly_ = false;
    resetZsl();
    initializeZslIfNeeded();
    mfsrService_->configure(config_, experimentalMultiframeEnabled_);
}
void MultiframeCaptureCoordinator::reset() noexcept {
    abandonActiveBracket();
    if (mfsrService_) mfsrService_->reset();
    resetZsl();
    configured_ = false;
    fullSizeOnly_ = false;
    config_ = {};
}
void MultiframeCaptureCoordinator::shutdown() noexcept {
    reset();
    mfsrService_.reset();
}
void MultiframeCaptureCoordinator::setExperimentalMultiframeEnabled(bool enabled) noexcept {
    if (experimentalMultiframeEnabled_ == enabled) return;
    experimentalMultiframeEnabled_ = enabled;
    // Live multiframe owns an uncompressed RAW16 GPU ring. RZSL persistence is a
    // separate opt-in compressed path and does not keep the RAW ring alive.
    resetZsl();
    // The full-size support ring stays regardless of the live-multiframe toggle.
    initializeZslIfNeeded();
}

void MultiframeCaptureCoordinator::setPersistZslRingEnabled(bool enabled) noexcept {
    if (persistZslRingEnabled_ == enabled) return;
    persistZslRingEnabled_ = enabled;
    rawrcam::diagnostics::RuntimeTraceRecorder::instance().record(rawrcam::diagnostics::RuntimeTraceStage::ZslRingState,
                                                                  0, 0, -1, 0, 0, enabled ? 1u : 0u, 0);
}

void MultiframeCaptureCoordinator::initializeZslIfNeeded() noexcept {
    if (!configured_) return;
    try {
        if ((experimentalMultiframeEnabled_ || fullSizeOnly_) && !multiframeFrameRing_) {
            const uint32_t width = fullSizeOnly_ ? zslWidth_ : config_.rawWidth;
            const uint32_t height = fullSizeOnly_ ? zslHeight_ : config_.rawHeight;
            const std::size_t ringFrames = multiframeRingFrames(width, height);
            multiframeFrameRing_ = std::make_unique<rawrcam::capture::multiframe::MultiframeFrameRing>(
                vulkanContext_.physicalDevice(), vulkanContext_.device(), width, height, ringFrames);
            LOGI("ZSL_RING width=%u height=%u frames=%zu fullSizeSupport=%d", width, height, ringFrames,
                 fullSizeOnly_ ? 1 : 0);
            rawrcam::diagnostics::RuntimeTraceRecorder::instance().record(
                rawrcam::diagnostics::RuntimeTraceStage::ZslRingReady, 0, 0, -1, 0, 0,
                static_cast<uint32_t>(ringFrames), static_cast<int64_t>(multiframeFrameRing_->usedBytes()));
        }
    } catch (...) {
        multiframeFrameRing_.reset();
        rawrcam::diagnostics::RuntimeTraceRecorder::instance().record(
            rawrcam::diagnostics::RuntimeTraceStage::ZslRingRetireFail, 0, 0, -1, 0, 0, 1u, 0);
    }
}

void MultiframeCaptureCoordinator::retireFrame(uint64_t timestampNs) noexcept {
    if (!multiframeFrameRing_) return;
    const auto frameId = multiframeFrameRing_->markReadyForTimestamp(timestampNs);
    if (!frameId || !activeBracket_) return;
    const auto* metadata = multiframeFrameRing_->metadataFor(*frameId);
    if (!metadata || !metadata->optimizedStillRequestId ||
        *metadata->optimizedStillRequestId != activeBracket_->requestId())
        return;
    try {
        auto frame = multiframeFrameRing_->freezeFrame(*frameId);
        const bool accepted = frame && activeBracket_->offer(std::move(*frame));
        LOGI("MULTIFRAME_BRACKET_FRAME request=%llu accepted=%d exposureNs=%lld iso=%d",
             static_cast<unsigned long long>(activeBracket_->requestId()), accepted ? 1 : 0,
             static_cast<long long>(metadata->exposureTimeNs), metadata->sensitivity);
        // Full, or closed by the spool worker's deadline.
        if (!accepted || activeBracket_->full()) activeBracket_.reset();
    } catch (const std::exception& e) {
        LOGE("MULTIFRAME_BRACKET_FRAME_FAIL %s", e.what());
    }
}

void MultiframeCaptureCoordinator::abandonActiveBracket() noexcept {
    if (activeBracket_) activeBracket_->abandon();
    activeBracket_.reset();
}

void MultiframeCaptureCoordinator::abandonBracket(std::uint64_t bracketRequestId) noexcept {
    if (activeBracket_ && activeBracket_->requestId() == bracketRequestId) abandonActiveBracket();
}

std::shared_ptr<BracketCollector> MultiframeCaptureCoordinator::armLongExposureBurst(std::uint32_t maxFrames) noexcept {
    if (!experimentalMultiframeEnabled_ || !multiframeFrameRing_ || pendingMultiframeCapture_ || config_.cfa > 3u)
        return nullptr;
    // Pinned long frames share the ring with the preview frames in flight.
    const std::size_t capacity = multiframeRingFrames(config_.rawWidth, config_.rawHeight);
    const std::size_t free = capacity > rawrcam::imaging::kRealtimeFramesInFlight + 1u
                                 ? capacity - rawrcam::imaging::kRealtimeFramesInFlight - 1u
                                 : 0u;
    const auto frames = static_cast<std::uint32_t>(std::min<std::size_t>(maxFrames, free));
    if (frames < 2u) {
        LOGW("MULTIFRAME_LONG_BURST_SKIP freeSlots=%zu", free);
        return nullptr;
    }
    try {
        abandonActiveBracket();
        bracketHold_->opened.fetch_add(1, std::memory_order_acq_rel);
        activeBracket_ = std::make_shared<BracketCollector>(
            nextBracketRequestId_++, frames,
            [hold = bracketHold_] { hold->done.fetch_add(1, std::memory_order_acq_rel); });
        LOGI("MULTIFRAME_LONG_BURST_ARMED request=%llu frames=%u",
             static_cast<unsigned long long>(activeBracket_->requestId()), frames);
        return activeBracket_;
    } catch (...) {
        activeBracket_.reset();
        return nullptr;
    }
}

uint32_t MultiframeCaptureCoordinator::prepareExperimentalMultiframeOnShutter(uint32_t maxFrames) noexcept {
    auto& trace = rawrcam::diagnostics::RuntimeTraceRecorder::instance();
    if (!experimentalMultiframeEnabled_ || !multiframeFrameRing_ || pendingMultiframeCapture_) {
        trace.record(rawrcam::diagnostics::RuntimeTraceStage::MultiframeTrigger, 0, 0, -1, 0, 0, 1u, 0);
        return 0u;
    }
    // The merge handles every 2x2 Bayer arrangement (codes 0..3); anything else
    // (e.g. MONO) has no CFA phases to merge, so say why instead of going quiet.
    if (config_.cfa > 3u) {
        trace.record(rawrcam::diagnostics::RuntimeTraceStage::MultiframeFail, 0, 0, -1, 0, 0, 5u, config_.cfa);
        LOGW("MULTIFRAME_UNAVAILABLE reason=cfa code=%u", config_.cfa);
        return 0u;
    }
    try {
        auto frozen = multiframeFrameRing_->freeze(maxFrames);
        trace.record(rawrcam::diagnostics::RuntimeTraceStage::MultiframeSnapshot, 0, 0, -1, 0, 0,
                     static_cast<uint32_t>(frozen ? frozen->refs.size() : 0),
                     static_cast<int64_t>(multiframeFrameRing_->usedBytes()));
        if (!frozen) {
            trace.record(rawrcam::diagnostics::RuntimeTraceStage::MultiframeFail, 0, 0, -1, 0, 0, 4u, 0);
            return 0u;
        }
        auto pending = std::make_unique<rawrcam::capture::multiframe::PendingMultiframeCapture>();
        pending->snapshot = std::move(frozen->snapshot);
        pending->refs = std::move(frozen->refs);
        pending->frames = std::move(frozen->frames);
        pending->metadata = std::move(frozen->metadata);
        pending->colors = std::move(frozen->colors);
        pending->referenceIndex = frozen->referenceIndex;
        pending->referenceMetadata = frozen->referenceMetadata;
        pending->referenceColor = frozen->referenceColor;
        const uint32_t frameCount = static_cast<uint32_t>(pending->frames.size());
        const std::uint64_t referenceId = pending->refs[pending->referenceIndex].frameId;
        pendingMultiframeCapture_ = std::move(pending);
        trace.record(rawrcam::diagnostics::RuntimeTraceStage::MultiframeTrigger, 0, referenceId, -1, 0, 0, 0u,
                     frameCount);
        return frameCount;
    } catch (const std::exception& e) {
        pendingMultiframeCapture_.reset();
        LOGE("MULTIFRAME_GPU_PREPARE_FAIL %s", e.what());
        return 0u;
    } catch (...) {
        pendingMultiframeCapture_.reset();
        LOGE("MULTIFRAME_GPU_PREPARE_FAIL unknown exception");
        return 0u;
    }
}

void MultiframeCaptureCoordinator::cancelPreparedMultiframeCapture() noexcept { pendingMultiframeCapture_.reset(); }
bool MultiframeCaptureCoordinator::adoptPreparedCapture(std::unique_ptr<PendingMultiframeCapture> capture) noexcept {
    if (!capture || capture->frames.size() < 2 || pendingMultiframeCapture_) return false;
    pendingMultiframeCapture_ = std::move(capture);
    return true;
}

std::string MultiframeCaptureCoordinator::pollMultiframeDngCompletion() { return mfsrService_->pollDngCompletion(); }

std::string MultiframeCaptureCoordinator::pollMultiframeJpegCompletion() { return mfsrService_->pollJpegCompletion(); }

uint64_t MultiframeCaptureCoordinator::startPreparedMultiframeCapture(
    rawrcam::encoding::dng::DngCaptureContext baseDng, rawrcam::encoding::dng::DngCaptureContext mergedDng,
    rawrcam::capture::JpegCaptureRequest mergedJpeg, bool dumpRzslRequested,
    rawrcam::capture::multiframe::MultiframeTuning tuning,
    rawrcam::capture::multiframe::MultiframeBaseFrameMode baseFrameMode, const tonemap::TonemapParams& tone,
    bool filmEnabled, const spektrafilm_native::FilmLook& filmLook) noexcept {
    // A rejected request closes its destinations as the contexts go out of scope.
    const bool jpegRequested = mergedJpeg.output.outputFd.valid();
    if (!pendingMultiframeCapture_ || (!baseDng.outputFd.valid() && !mergedDng.outputFd.valid() && !jpegRequested) ||
        (jpegRequested && (mergedJpeg.output.quality < 95 || mergedJpeg.output.quality > 100))) {
        pendingMultiframeCapture_.reset();
        return 0u;
    }

    // A hybrid burst mixes DCG support frames with a full-size base: their exposures differ, so the merge must be
    // exposure-weighted (HDR+ Quality). The Rexture route instead merges the ring frames alone (rate matches on the DCG
    // side) and the full-size frames separately, both with Rexture.
    if (pendingMultiframeCapture_->hybridSupport) {
        tuning.mergeAlgorithm = pendingMultiframeCapture_->hybridRoute == HybridRoute::Rexture ? kMergeAlgorithmRexture
                                                                                             : kMergeAlgorithmHdrPlusQuality;
    }

    // Admission must never throw out of this noexcept entry point: a failure
    // rejects the capture, and the contexts close their outputs on unwinding.
    try {
        auto frozenTonemap = baseDng.captureTone ? *baseDng.captureTone : tone;
        frozenTonemap.aePostGain = postGainFor_(pendingMultiframeCapture_->referenceMetadata);
        // AE OFF bursts (rawr auto exposure; Manual's gain is 1x): the frozen
        // gain is the app's digital gain past analog ISO plus the smoothed
        // target residual. RAW samples stay unscaled; DNGs carry it.
        if (pendingMultiframeCapture_->referenceMetadata.aeMode == 0 && frozenTonemap.aePostGain > 0.0f) {
            const float gainEv = std::log2(frozenTonemap.aePostGain);
            if (std::abs(gainEv) > 1.0e-3f) {
                mergedDng.baselineExposureEV = mergedDng.baselineExposureEV.value_or(0.0f) + gainEv;
                baseDng.baselineExposureEV = baseDng.baselineExposureEV.value_or(0.0f) + gainEv;
            }
        }
        abandonActiveBracket();
        const bool captureFilmEnabled = baseDng.captureFilm ? baseDng.captureFilmEnabled : filmEnabled;
        const auto captureFilm = baseDng.captureFilm ? *baseDng.captureFilm : filmLook;
        auto capture = std::move(pendingMultiframeCapture_);
        const uint64_t requestId =
            mfsrService_->start(std::move(capture), std::move(baseDng), std::move(mergedDng), std::move(mergedJpeg),
                                dumpRzslRequested, frozenTonemap, tuning, baseFrameMode, captureFilmEnabled, captureFilm);
        if (requestId == 0u) {
            // The service owned and closed the outputs on rejection; nothing pending remains.
            return 0u;
        }
        return requestId;
    } catch (const std::exception& e) {
        LOGW("MULTIFRAME_START_REJECTED %s", e.what());
    } catch (...) {
        LOGW("MULTIFRAME_START_REJECTED unknown");
    }
    pendingMultiframeCapture_.reset();
    return 0u;
}

void MultiframeCaptureCoordinator::resetZsl() noexcept {
    cancelPreparedMultiframeCapture();
    // Ring destruction waits its GPU copy fences before codec source buffers disappear.
    multiframeFrameRing_.reset();
}

void MultiframeCaptureCoordinator::commitFrame(uint64_t timestampNs) noexcept {
    if (multiframeFrameRing_) multiframeFrameRing_->commitTimestamp(timestampNs);
}
void MultiframeCaptureCoordinator::discardFrame(uint64_t timestampNs) noexcept {
    if (multiframeFrameRing_) multiframeFrameRing_->discardTimestamp(timestampNs);
}
}  // namespace rawrcam::capture::multiframe
