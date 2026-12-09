#pragma once
#include <rawr/raw_gpu_pipeline/AndroidBurstCoordinator.h>
#include <rawr/zsl_ring/RawImageRing.h>

#include <cstdint>
#include <functional>
#include <memory>
#include <vector>

#include "color/FrameColorTransform.h"
#include "metadata/FrameMetadataSnapshot.h"
namespace rawrcam::capture::persistence {
class AcquiredRawJournal;
}
namespace rawrcam::capture {
class RawUpload;
}
namespace rawrcam::capture::multiframe {
class BracketCollector;
// Which hybrid pipeline a hybrid burst runs. The DCG route merges the ring frames plus a binned full-size base as HDR+
// Quality and injects detail; the Rexture route merges the full-size frames with Rexture for detail and a DCG-only
// Rexture merge for chroma, then transfers the chroma across.
enum class HybridRoute : std::uint8_t { Dcg, Rexture };
struct FrozenBurst {
    std::shared_ptr<persistence::AcquiredRawJournal> acquiredJournal;
    std::shared_ptr<void> recoveryImages;  // Owns uploaded disk-backed inputs through the final GPU fence.
    std::unique_ptr<rawr::zsl_ring::RawImageRing::Snapshot> snapshot;
    // Pins of frames appended after the freeze (HDR+ bracket dark frames).
    std::vector<std::unique_ptr<rawr::zsl_ring::RawImageRing::Snapshot>> extraSnapshots;
    // Set while post-shutter bracket frames are still arriving; the spool
    // worker appends them before the burst becomes durable.
    std::shared_ptr<BracketCollector> pendingBracket;
    // Frames held outside the GPU (full-size bursts): fills the packed RAW16 of
    // frame i (buffer sized by the caller), once, when the burst is journaled;
    // frames[i].raw then carries only its ref. The source owns the camera
    // images until the burst is released.
    std::function<void(std::size_t, std::vector<std::uint8_t>&)> cpuFrame;
    // Journal-backed bursts (lazy load): makes frames[i].raw usable / drops it.
    // Unset: frames are resident.
    std::function<void(std::size_t)> loadFrame;
    std::function<void(std::size_t)> releaseFrame;
    // Journal-backed: later loads read only rows [y0, y0 + rows) of each
    // frame (strip merge); drops every loaded frame. rows 0 = whole frames.
    std::function<void(std::uint32_t y0, std::uint32_t rows)> setRowWindow;
    // Journal-backed: copies frame i's whole packed RAW16 (width * 2 bytes per row) straight from the journal,
    // without the GPU. Used for the 200 MP base DNG. Unset otherwise.
    std::function<void(std::size_t, std::vector<std::uint8_t>&)> readFrameHost;
    // Live bursts merged while their journal is still being written: the ring pins may only be released once this
    // says the journal no longer reads the frames. Unset: release freely.
    std::function<bool()> pinsMayRelease;
    std::vector<rawr::zsl_ring::RawImageRef> refs;
    std::vector<rawr::raw_gpu_pipeline::BurstFrame> frames;
    std::vector<rawrcam::metadata::FrameMetadataSnapshot> metadata;
    std::vector<rawrcam::color::FrameColorTransform> colors;
    std::uint32_t referenceIndex = 0;
    // Full-size bursts start after the shutter press (a separate photo session can take ~0.6 s to open), so the
    // base is the sharpest of their first frames (FullSizeBaseFrame.h): the closest to the press without trusting
    // the first one, which the press can shake. The middle one would land the moment about half a burst later.
    bool pressWindowBase = false;
    // A hybrid burst: DCG support frames from the ring plus a full-size base. Their exposures differ, so the merge
    // must be exposure-weighted (HDR+ Quality), never the equal-exposure Rexture.
    bool hybridSupport = false;
    // Hybrid Rexture only: the full-size frames uploaded to the GPU so they can be merged (the DCG route keeps them in
    // the journal and only reads them host-side for the injection). Unset on the DCG route.
    HybridRoute hybridRoute = HybridRoute::Dcg;
    std::shared_ptr<capture::RawUpload> hybridUpload;
    // Hybrid Rexture: the binned full-size base, used by the donor merge as an alignment anchor only (its pixels never
    // merge). Cleared from the coordinator after the donor run.
    struct AlignmentReference {
        VkImageView view = VK_NULL_HANDLE;
        rawr::raw_gpu_pipeline::MultiframeFrameParameters parameters{};
        float exposure = 0.0f;
    };
    AlignmentReference hybridAlignmentReference{};
    // Hybrid only: every full-size frame of the burst, packed RAW16, index-aligned; hybridBaseIndex names the base (the
    // merge reference). The injection accumulates the high-pass of all of them, so its noise falls as frames are added.
    // They live in a journal on disk (like the plain full-size burst), not in RAM: N x ~100 MB was too heavy. The
    // fallback vector is used only when the journal could not be created.
    std::shared_ptr<persistence::AcquiredRawJournal> hybridFullJournal;
    std::vector<std::shared_ptr<const std::vector<std::uint8_t>>> hybridFullFrames;
    std::uint32_t hybridFullCount = 0;
    std::uint32_t hybridBaseIndex = 0;
    // The base frame's own metadata: its geometry sizes the injected DNG and its black/white widen with it.
    rawrcam::metadata::FrameMetadataSnapshot hybridBaseMetadata{};
    // Gain that puts the full-res luma on the merged image's exposure for the detail residual. 1 when the merge base is
    // the full-res frame (same exposure); the DCG-base route sets the measured ratio.
    float hybridResidualGain = 1.0f;
    // Their per-frame Bayer sharpness (NaN: not measured), index-aligned with frames.
    std::vector<float> pressWindowScores;
    rawrcam::metadata::FrameMetadataSnapshot referenceMetadata{};
    rawrcam::color::FrameColorTransform referenceColor{};
};
}  // namespace rawrcam::capture::multiframe
