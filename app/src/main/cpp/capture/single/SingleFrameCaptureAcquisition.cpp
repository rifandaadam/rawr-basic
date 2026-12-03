#include "capture/single/SingleFrameCaptureAcquisition.h"

#include <android/log.h>
#include <sys/system_properties.h>
#include <unistd.h>

#include <chrono>
#include <stdexcept>

#include "capture/ReducedRawMetadata.h"
#include "capture/single/StillBinnedCorner.h"
#include "capture/single/StillEdgeCrop.h"
#include "capture/single/StillCfaRemosaic.h"
#include "imaging/Raw16CpuSnapshot.h"
#include "imaging/RawFrameLease.h"
#include "sys/resource.h"

namespace rawrcam::capture {
namespace {
// Stage 1 of the DCG support merge: bin a copy of the full-size frame on the GPU and report it. The frame itself is
// untouched; the binned copy is what the merge at 12.5 MP will consume.
bool binCopyEnabled() {
    char value[PROP_VALUE_MAX] = {};
    return __system_property_get("debug.rawr.bin_copy", value) > 0 && value[0] == '1';
}

void logBinnedCopy(const char* stage, uint32_t width, uint32_t height, const std::vector<uint8_t>& bytes, double ms) {
    const auto* samples = reinterpret_cast<const uint16_t*>(bytes.data());
    const size_t count = bytes.size() / sizeof(uint16_t);
    uint16_t lo = 65535, hi = 0;
    double sum = 0.0;
    size_t seen = 0;
    for (size_t i = 0; i < count; i += 97) {
        const uint16_t v = samples[i];
        lo = std::min(lo, v);
        hi = std::max(hi, v);
        sum += v;
        ++seen;
    }
    __android_log_print(ANDROID_LOG_INFO, "RawrCamNative",
                        "BIN_COPY %s out=%ux%u samples=%zu mean=%.1f min=%u max=%u ms=%.1f", stage, width, height,
                        count, seen ? sum / double(seen) : 0.0, unsigned(lo), unsigned(hi), ms);
}
}  // namespace
void SingleFrameCaptureAcquisition::remosaicBlockCfaStillGpu(imaging::RawSnapshot& frame) {
    const auto& context = frame.metadata.cameraContext;
    std::unique_ptr<BlockRemosaicGpu> gpu;
    if (context && context->cfaBlock > 1u && BlockRemosaicGpu::supports(context->cfaBlock, photoRemosaicQuality(*context))) {
        try {
            gpu = std::make_unique<BlockRemosaicGpu>(vk_, frame.width, frame.height);
        } catch (const std::exception& e) {
            emit("STILL_REMOSAIC_GPU_UNAVAILABLE requestId=" + std::to_string(frame.requestId) + " error=" + e.what());
        }
    }
    remosaicBlockCfaStill(frame, gpu.get());
}

void SingleFrameCaptureAcquisition::remosaic(imaging::RawSnapshot& frame) {
    // Stage 1: GPU bin a copy of the full-size frame (Bayer 2x) and report it; the still keeps its full size.
    const auto* context = frame.metadata.cameraContext.get();
    if (binCopyEnabled() && context && context->cfaBlock == 1 && context->binnedFallbackContext &&
        !reducedRawRequested(*context)) {
        const auto start = std::chrono::steady_clock::now();
        try {
            // The reducer validates its context as a reduced one; this is a copy, the still keeps photoReduced=false.
            auto binContext = std::make_shared<metadata::CameraContextMetadata>(*context);
            binContext->photoReduced = true;
            binContext->photoReduced25 = false;
            auto binMetadata = frame.metadata;
            binMetadata.cameraContext = binContext;
            ReducedRaw binned(vk_, *binContext, frame.width, frame.height, 1);
            binned.submit(0, frame.raw16, binMetadata);
            if (!binned.waitReady(0)) throw std::runtime_error("bin_copy_not_ready");
            auto image = binned.takeOutput(0);
            const auto size = reducedRawSize(*binContext, frame.width, frame.height);
            const double ms =
                std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
            __android_log_print(ANDROID_LOG_INFO, "RawrCamNative",
                                "BIN_COPY_GPU out=%ux%u image=%p view=%p ms=%.1f", size.width, size.height,
                                reinterpret_cast<void*>(image.image), reinterpret_cast<void*>(image.view), ms);
            rawr::vk::destroyOwnedImage(vk_.device(), image);
        } catch (const std::exception& e) {
            logBinnedCopy("fail", 0, 0, {}, 0.0);
            __android_log_print(ANDROID_LOG_WARN, "RawrCamNative",
                                "BIN_COPY error=%s frame=%ux%u raw=%zu expected=%zu", e.what(), frame.width, frame.height,
                                frame.raw16.size(), size_t(frame.width) * frame.height * 2);
        }
    }
    if (!frame.metadata.cameraContext || !reducedRawRequested(*frame.metadata.cameraContext)) {
        remosaicBlockCfaStillGpu(frame);
        return;
    }
    try {
        ReducedRaw reducer(vk_, *frame.metadata.cameraContext, frame.width, frame.height, 1);
        reducer.submit(0, frame.raw16, frame.metadata);
        reducer.collect(0, frame.raw16);
    } catch (const std::exception& e) {
        // The reducer leaves the frame untouched on failure: keep full size and remosaic it as before.
        emit("REDUCED_RAW_FALLBACK full_size requestId=" + std::to_string(frame.requestId) + " error=" + e.what());
        auto context = std::make_shared<metadata::CameraContextMetadata>(*frame.metadata.cameraContext);
        context->photoReduced = false;
        context->photoReduced25 = false;
        context->photoPhaseFit = false;
        frame.metadata.cameraContext = std::move(context);
        remosaicBlockCfaStill(frame);
        return;
    }
    applyReducedRawMetadata(frame.metadata);
    frame.width = frame.metadata.cameraContext->geometry.rawBufferWidth;
    frame.height = frame.metadata.cameraContext->geometry.rawBufferHeight;
    frame.packedRowStrideBytes = frame.width * 2;
    emit("STILL_REDUCED_GPU requestId=" + std::to_string(frame.requestId) + " raw=" +
         std::to_string(frame.width) + "x" + std::to_string(frame.height));
}

bool SingleFrameCaptureAcquisition::busy() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return pending_.has_value() || ready_.has_value() || failure_.has_value() || workerRunning_;
}
bool SingleFrameCaptureAcquisition::copyingCameraImage() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return workerRunning_;
}
bool SingleFrameCaptureAcquisition::deferSubmittedFrame(const metadata::FrameMetadataSnapshot& metadata,
                                                        const color::FrameColorTransform& colorState,
                                                        const tonemap::TonemapParams& tonemapParams, float aePostGain,
                                                        bool filmEnabled,
                                                        const spektrafilm_native::FilmLook& filmLook) {
    if (!slot_.captureRequested()) return false;
    const bool lensShadingExpected = metadata.cameraContext && metadata.cameraContext->lensShadingMapWidth >= 2 &&
                                     metadata.cameraContext->lensShadingMapHeight >= 2;
    if (lensShadingExpected && metadata.lensShadingMap.empty()) {
        ++waitFrames_;
        if (waitFrames_ >= 8) failLensShadingTimeout();
        return false;
    }
    auto frame = slot_.claimMatchedFrameForDeferredCopy(metadata, colorState);
    if (!frame) return false;
    SingleFrameSnapshot deferred{};
    deferred.frame = std::move(frame);
    deferred.tonemapParams = tonemapParams;
    deferred.aePostGain = aePostGain;
    deferred.filmEnabled = filmEnabled;
    deferred.filmLook = filmLook;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        pending_ = std::move(deferred);
    }
    return true;
}
bool SingleFrameCaptureAcquisition::beginDeferredSnapshot(AImage* imageLease, AHardwareBuffer* ahb,
                                                          uint64_t timestampNs, int acquireFenceFd) {
    if (!imageLease || !ahb) return false;
    std::optional<SingleFrameSnapshot> deferred;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!pending_ || pending_->frame->timestampNs != timestampNs || workerRunning_) return false;
        deferred = std::move(pending_);
        pending_.reset();
        workerRunning_ = true;
    }
    const int copyFence = acquireFenceFd >= 0 ? dup(acquireFenceFd) : -1;
    if (acquireFenceFd >= 0 && copyFence < 0) {
        AImage_delete(imageLease);
        std::lock_guard<std::mutex> lock(mutex_);
        failure_ = "acquire_fence_dup_failed";
        workerRunning_ = false;
        return true;
    }
    imaging::RawFrameLease lease({imageLease, ahb, copyFence, timestampNs, 0});
    try {
        worker_ = std::thread([this, lease = std::move(lease), deferred = std::move(*deferred)]() mutable {
            setpriority(PRIO_PROCESS, 0, 5);
            try {
                const auto& frame = lease.get();
                deferred.copyResult =
                    imaging::copyCompletedRaw16AhbToPacked(frame.ahb, deferred.frame->width, deferred.frame->height,
                                                           deferred.frame->raw16, frame.acquireFenceFd, frame.image);
                // Release the camera's image/fence as soon as CPU reading ends, before disk IO.
                lease = imaging::RawFrameLease({});
                if (deferred.copyResult.success) {
                    deferred.frame->sourceRowStrideBytes = deferred.copyResult.sourceRowStrideBytes;
                    deferred.frame->sourcePixelStrideBytes = deferred.copyResult.sourcePixelStrideBytes;
                    keepBinnedCorner(*deferred.frame);
                    keepCroppedEdges(*deferred.frame);
                    remosaic(*deferred.frame);
                    __android_log_print(ANDROID_LOG_INFO, "RawrCamNative", "%s",
                                        imaging::stillRawContentStatsLine(*deferred.frame).c_str());
                    journal_.commit(deferred);
                }
            } catch (const std::exception& e) {
                deferred.copyResult.success = false;
                deferred.copyResult.error = e.what();
            } catch (...) {
                deferred.copyResult.success = false;
                deferred.copyResult.error = "raw_snapshot_failed";
            }
            std::lock_guard<std::mutex> lock(mutex_);
            if (deferred.copyResult.success)
                ready_ = std::move(deferred);
            else
                failure_ = deferred.copyResult.error;
            workerRunning_ = false;
        });
    } catch (...) {
        std::lock_guard<std::mutex> lock(mutex_);
        failure_ = "raw_copy_thread_failed";
        workerRunning_ = false;
    }
    return true;
}
SingleMatchedFrameResult SingleFrameCaptureAcquisition::processMatchedFrame(
    AImage* image, AHardwareBuffer* ahb, int acquireFenceFd, const metadata::FrameMetadataSnapshot& metadata,
    const color::FrameColorTransform& colorState, const tonemap::TonemapParams& tonemapParams, float aePostGain) {
    SingleMatchedFrameResult result{};
    result.gpuAcquireFenceFd = acquireFenceFd;

    if (!slot_.captureRequested()) return result;

    const bool lensShadingExpected = metadata.cameraContext && metadata.cameraContext->lensShadingMapWidth >= 2 &&
                                     metadata.cameraContext->lensShadingMapHeight >= 2;
    if (lensShadingExpected && metadata.lensShadingMap.empty()) {
        ++waitFrames_;
        if (waitFrames_ >= 8) failLensShadingTimeout();
        return result;
    }

    int gpuAcquireFenceFd = acquireFenceFd;
    const bool copied = slot_.captureMatchedFrame(image, ahb, acquireFenceFd, metadata, colorState, &gpuAcquireFenceFd);
    result.gpuAcquireFenceFd = gpuAcquireFenceFd;
    result.cpuUnlockFailed = gpuAcquireFenceFd == -2;
    if (result.cpuUnlockFailed) return result;

    if (!copied) {
        emit("RAW_STILL_CAPTURE_FRAME_NOT_SNAPSHOTTED timestampNs=" + std::to_string(metadata.timestampNs));
        return result;
    }

    if (auto captured = slot_.completedCaptureHandle()) {
        SingleFrameSnapshot deferred;
        deferred.frame = std::const_pointer_cast<rawrcam::imaging::RawSnapshot>(captured);
        deferred.tonemapParams = tonemapParams;
        deferred.aePostGain = aePostGain;
        slot_.reset();
        std::lock_guard<std::mutex> lock(mutex_);
        workerRunning_ = true;
        try {
            worker_ = std::thread([this, deferred = std::move(deferred)]() mutable {
                setpriority(PRIO_PROCESS, 0, 5);
                std::string error;
                try {
                    keepCroppedEdges(*deferred.frame);
                    if (deferred.frame->metadata.cameraContext &&
                        reducedRawRequested(*deferred.frame->metadata.cameraContext)) remosaic(*deferred.frame);
                    journal_.commit(deferred);
                } catch (const std::exception& e) {
                    error = e.what();
                } catch (...) {
                    error = "raw_journal_failed";
                }
                std::lock_guard<std::mutex> guard(mutex_);
                if (error.empty())
                    ready_ = std::move(deferred);
                else
                    failure_ = error;
                workerRunning_ = false;
            });
        } catch (...) {
            workerRunning_ = false;
            failure_ = "spool_thread_failed";
        }
    }
    return result;
}
bool SingleFrameCaptureAcquisition::expectsTimestamp(uint64_t timestamp) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return pending_ && pending_->frame->timestampNs == timestamp;
}
std::optional<SingleFrameSnapshot> SingleFrameCaptureAcquisition::takeReady() {
    std::optional<SingleFrameSnapshot> out;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        out = std::move(ready_);
        ready_.reset();
    }
    if (out && worker_.joinable()) worker_.join();
    return out;
}
std::optional<std::string> SingleFrameCaptureAcquisition::takeFailure() {
    std::optional<std::string> out;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        out = std::move(failure_);
        failure_.reset();
    }
    if (out && worker_.joinable()) worker_.join();
    return out;
}
void SingleFrameCaptureAcquisition::failLensShadingTimeout(const std::string& reason) {
    slot_.cancelPendingCapture(reason);
}
void SingleFrameCaptureAcquisition::cancel(const std::string& reason) {
    // Committed/worker-owned input survives camera reader destruction.
    slot_.cancelPendingCapture(reason);
    std::lock_guard<std::mutex> lock(mutex_);
    pending_.reset();
}
void SingleFrameCaptureAcquisition::shutdown() noexcept {
    if (worker_.joinable()) worker_.join();
    std::lock_guard<std::mutex> lock(mutex_);
    pending_.reset();
    ready_.reset();
    failure_.reset();
    workerRunning_ = false;
}

}  // namespace rawrcam::capture
