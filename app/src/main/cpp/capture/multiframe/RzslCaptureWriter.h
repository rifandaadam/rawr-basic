#pragma once
#include <rawr/raw_gpu_pipeline/AndroidBurstCoordinator.h>

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "metadata/FrameMetadataSnapshot.h"
#include "vulkan/VulkanContext.h"
namespace rawrcam::capture::multiframe {
// Hybrid Rexture only: the full-size frames of the burst (the detail merge, Merge A), which live outside the ring.
// Written into the same bundle as the ring (donor) frames, one extra packet per frame at hybrid->width x hybrid->height.
struct RzslHybridFullFrames {
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint32_t count = 0;
    std::uint32_t baseIndex = 0;
    rawrcam::metadata::FrameMetadataSnapshot baseMetadata{};
    // Packed RAW16 (width * height * 2 bytes) of full frame i, from the hybrid journal or its RAM fallback.
    std::function<void(std::uint32_t index, std::vector<std::uint8_t>& out)> readFrame;
};

void writePostShutterRzsl(rawrcam::vulkan::VulkanContext& context, std::mutex& queueSubmitMutex,
                          const std::string& filesDir, std::uint32_t cfa,
                          const std::vector<rawr::raw_gpu_pipeline::BurstFrame>& sourceFrames,
                          const std::vector<rawrcam::metadata::FrameMetadataSnapshot>& metadata,
                          const std::vector<float>& sharpnessScores, const std::string& replayMetadata,
                          const RzslHybridFullFrames* hybrid = nullptr);
}  // namespace rawrcam::capture::multiframe
