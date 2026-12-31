#include "capture/multiframe/RzslCaptureWriter.h"

#include <android/log.h>
#include <sys/sysinfo.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <memory>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <thread>
#include <utility>

#include "capture/multiframe/MultiframeDescription.h"
#include "capture/multiframe/MultiframeQueueHelpers.h"
#include "capture/persistence/CaptureJob.h"
#include "color/ColorMath.h"
#include "color/FilmExposure.h"
#include "color/WhiteBalance.h"
#include "develop/DevelopContextBuilder.h"
#include "develop/demosaic/DualStillProcessor.h"
#include "develop/highlight/LensShadingMapSnapshot.h"
#include "develop/render/StillImageRenderer.h"
#include "diagnostics/logging/RuntimeTraceRecorder.h"
#include "encoding/dng/DngCaptureWriter.h"
#include "encoding/jpeg/JpegCaptureWriter.h"
#include "encoding/jpeg/JpegTimingsFormat.h"
#include "encoding/rzsl/RzslBundleSink.h"
#include "geometry/OrientationTransform.h"
#include "imaging/RawSnapshot.h"
#include "rawr/raw_gpu_pipeline/AndroidBurstCoordinator.h"
#include "rawr/raw_gpu_pipeline/ReplayMetadata.h"
#include "rawr/raw_multiframe_output/MultiframeOutputAdapter.h"
#include "rawr/zsl_codec/ZslCodec.h"
#include "rawr/zsl_ring/RawImageRing.h"
#include "rawr/zsl_ring/ZslRing.h"

namespace rawrcam::capture::multiframe {
namespace {
void vkCheck(VkResult r, const char* what) {
    if (r != VK_SUCCESS) throw std::runtime_error(std::string(what) + " VkResult=" + std::to_string(r));
}

// Frame ids of the full-size hybrid frames come after every ring frame id (ring ids are small counters).
constexpr std::uint64_t kHybridFullFrameIdBase = 1ull << 62;

std::uint32_t findMemoryType(VkPhysicalDevice physical, std::uint32_t bits, VkMemoryPropertyFlags wanted) {
    VkPhysicalDeviceMemoryProperties props{};
    vkGetPhysicalDeviceMemoryProperties(physical, &props);
    for (std::uint32_t i = 0; i < props.memoryTypeCount; ++i) {
        if ((bits & (1u << i)) && (props.memoryTypes[i].propertyFlags & wanted) == wanted) return i;
    }
    throw std::runtime_error("post-shutter RZSL: no matching memory type");
}

// Host-visible staging buffer used to upload one full-size hybrid frame into the codec image.
struct StagingBuffer {
    VkDevice device = VK_NULL_HANDLE;
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    void* mapped = nullptr;
    ~StagingBuffer() {
        if (device && mapped) vkUnmapMemory(device, memory);
        if (device && buffer) vkDestroyBuffer(device, buffer, nullptr);
        if (device && memory) vkFreeMemory(device, memory, nullptr);
    }
    void create(VkPhysicalDevice physical, VkDevice dev, VkDeviceSize size) {
        device = dev;
        VkBufferCreateInfo ci{};
        ci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        ci.size = size;
        ci.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
        ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        vkCheck(vkCreateBuffer(device, &ci, nullptr, &buffer), "post-shutter RZSL staging buffer");
        VkMemoryRequirements req{};
        vkGetBufferMemoryRequirements(device, buffer, &req);
        VkMemoryAllocateInfo ai{};
        ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        ai.allocationSize = req.size;
        ai.memoryTypeIndex = findMemoryType(
            physical, req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        vkCheck(vkAllocateMemory(device, &ai, nullptr, &memory), "post-shutter RZSL staging memory");
        vkCheck(vkBindBufferMemory(device, buffer, memory, 0), "post-shutter RZSL staging bind");
        vkCheck(vkMapMemory(device, memory, 0, size, 0, &mapped), "post-shutter RZSL staging map");
    }
};

// Storage image holding one full-size hybrid frame (R16_UINT, read by the codec as a storage image).
struct CodecImage {
    VkDevice device = VK_NULL_HANDLE;
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    ~CodecImage() {
        if (device && view) vkDestroyImageView(device, view, nullptr);
        if (device && image) vkDestroyImage(device, image, nullptr);
        if (device && memory) vkFreeMemory(device, memory, nullptr);
    }
    void create(VkPhysicalDevice physical, VkDevice dev, std::uint32_t width, std::uint32_t height) {
        device = dev;
        VkImageCreateInfo ci{};
        ci.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        ci.imageType = VK_IMAGE_TYPE_2D;
        ci.format = VK_FORMAT_R16_UINT;
        ci.extent = {width, height, 1};
        ci.mipLevels = 1;
        ci.arrayLayers = 1;
        ci.samples = VK_SAMPLE_COUNT_1_BIT;
        ci.tiling = VK_IMAGE_TILING_OPTIMAL;
        ci.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        vkCheck(vkCreateImage(device, &ci, nullptr, &image), "post-shutter RZSL hybrid image");
        VkMemoryRequirements req{};
        vkGetImageMemoryRequirements(device, image, &req);
        VkMemoryAllocateInfo ai{};
        ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        ai.allocationSize = req.size;
        ai.memoryTypeIndex = findMemoryType(physical, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        vkCheck(vkAllocateMemory(device, &ai, nullptr, &memory), "post-shutter RZSL hybrid image memory");
        vkCheck(vkBindImageMemory(device, image, memory, 0), "post-shutter RZSL hybrid image bind");
        VkImageViewCreateInfo vi{};
        vi.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        vi.image = image;
        vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vi.format = VK_FORMAT_R16_UINT;
        vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCheck(vkCreateImageView(device, &vi, nullptr, &view), "post-shutter RZSL hybrid image view");
    }
};
}  // namespace
void writePostShutterRzsl(rawrcam::vulkan::VulkanContext& context, std::mutex& /*queueSubmitMutex*/,
                          const std::string& filesDir, std::uint32_t cfa,
                          const std::vector<rawr::raw_gpu_pipeline::BurstFrame>& sourceFrames,
                          const std::vector<rawrcam::metadata::FrameMetadataSnapshot>& metadata,
                          const std::vector<float>& sharpnessScores, const std::string& replayMetadata,
                          const RzslHybridFullFrames* hybrid) {
    if (sourceFrames.empty() || sourceFrames.size() != metadata.size()) {
        throw std::invalid_argument("post-shutter RZSL source mismatch");
    }
    const bool wantHybrid = hybrid && hybrid->count > 0 && hybrid->width && hybrid->height && hybrid->readFrame;
    // Audit-only scores: all-or-nothing so replay never mixes stored and
    // recomputed rankings within one burst. A mismatch silently drops the
    // keys; the dump itself must not fail over audit data.
    bool emitScores = sharpnessScores.size() == sourceFrames.size();
    for (float score : sharpnessScores) {
        if (!std::isfinite(score)) {
            emitScores = false;
            break;
        }
    }
    std::vector<VkImageView> rawViews;
    rawViews.reserve(sourceFrames.size());
    for (const auto& frame : sourceFrames) rawViews.push_back(frame.raw.view);

    rawr::zsl_codec::VulkanCodec codec;
    codec.initialize(context.physicalDevice(), context.device(), context.timestampPeriod(),
                     sourceFrames.front().raw.ref.width, sourceFrames.front().raw.ref.height, rawViews, false);
    auto submit = [&](const VkSubmitInfo& info, VkFence fence) {
        vkCheck(context.primaryQueue().submit(info, fence), "post-shutter RZSL queue submit");
    };
    rawr::zsl_ring::ZslRing packetRing(context.physicalDevice(), context.device(), context.queueFamily(), submit,
                                       sourceFrames.size());

    struct Commands {
        VkDevice device = VK_NULL_HANDLE;
        VkCommandPool pool = VK_NULL_HANDLE;
        VkCommandBuffer command = VK_NULL_HANDLE;
        VkFence fence = VK_NULL_HANDLE;
        ~Commands() {
            if (device && fence) vkDestroyFence(device, fence, nullptr);
            if (device && pool) vkDestroyCommandPool(device, pool, nullptr);
        }
    } commands;
    commands.device = context.device();
    VkCommandPoolCreateInfo poolInfo{};
    poolInfo.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    poolInfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    poolInfo.queueFamilyIndex = context.queueFamily();
    vkCheck(vkCreateCommandPool(commands.device, &poolInfo, nullptr, &commands.pool), "post-shutter RZSL command pool");
    VkCommandBufferAllocateInfo commandInfo{};
    commandInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    commandInfo.commandPool = commands.pool;
    commandInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    commandInfo.commandBufferCount = 1;
    vkCheck(vkAllocateCommandBuffers(commands.device, &commandInfo, &commands.command),
            "post-shutter RZSL command buffer");
    VkFenceCreateInfo fenceInfo{};
    fenceInfo.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    fenceInfo.flags = VK_FENCE_CREATE_SIGNALED_BIT;
    vkCheck(vkCreateFence(commands.device, &fenceInfo, nullptr, &commands.fence), "post-shutter RZSL fence");

    for (std::size_t i = 0; i < sourceFrames.size(); ++i) {
        vkCheck(vkWaitForFences(commands.device, 1, &commands.fence, VK_TRUE, UINT64_MAX),
                "post-shutter RZSL prior fence");
        vkCheck(vkResetFences(commands.device, 1, &commands.fence), "post-shutter RZSL reset fence");
        vkCheck(vkResetCommandBuffer(commands.command, 0), "post-shutter RZSL reset command");
        VkCommandBufferBeginInfo begin{};
        begin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        vkCheck(vkBeginCommandBuffer(commands.command, &begin), "post-shutter RZSL begin");
        (void)codec.record(commands.command, static_cast<std::uint32_t>(i), sourceFrames[i].raw.ref.timestampNs);
        vkCheck(vkEndCommandBuffer(commands.command), "post-shutter RZSL end");
        VkSubmitInfo submitInfo{};
        submitInfo.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        submitInfo.commandBufferCount = 1;
        submitInfo.pCommandBuffers = &commands.command;
        submit(submitInfo, commands.fence);
        vkCheck(vkWaitForFences(commands.device, 1, &commands.fence, VK_TRUE, UINT64_MAX),
                "post-shutter RZSL encode fence");
        const auto encoded = codec.poll(static_cast<std::uint32_t>(i));
        if (!encoded || !encoded->validPackedFrame()) {
            throw std::runtime_error("post-shutter RZSL encoder rejected frame");
        }
        const auto& gpu = encoded->gpuPacket;
        const rawr::zsl_ring::PacketSource packet{gpu.meta,
                                                  gpu.sizes,
                                                  gpu.offsets,
                                                  gpu.payload,
                                                  gpu.streams,
                                                  encoded->width,
                                                  encoded->height,
                                                  encoded->tilesX,
                                                  encoded->tilesY,
                                                  gpu.tableBytes,
                                                  encoded->payloadUsedBytes};
        if (!packetRing.push(sourceFrames[i].raw.ref.frameId, sourceFrames[i].raw.ref.timestampNs, packet)) {
            throw std::runtime_error("post-shutter RZSL packet ring rejected frame");
        }
    }

    // Hybrid Rexture: the full-size (detail) frames live outside the ring. Encode them into a second ring at their
    // own geometry, then append them to the same bundle. A failure here keeps the donor bundle usable and marks it
    // incomplete in the replay metadata so the host replay stays on the non-hybrid path.
    bool hybridWritten = false;
    std::unique_ptr<rawr::zsl_codec::VulkanCodec> fullCodec;
    std::unique_ptr<rawr::zsl_ring::ZslRing> fullRing;
    std::unique_ptr<StagingBuffer> fullStaging;
    std::unique_ptr<CodecImage> fullImage;
    if (wantHybrid) try {
        const VkDeviceSize frameBytes = VkDeviceSize(hybrid->width) * hybrid->height * sizeof(std::uint16_t);
        fullStaging = std::make_unique<StagingBuffer>();
        fullStaging->create(context.physicalDevice(), context.device(), frameBytes);
        fullImage = std::make_unique<CodecImage>();
        fullImage->create(context.physicalDevice(), context.device(), hybrid->width, hybrid->height);
        fullCodec = std::make_unique<rawr::zsl_codec::VulkanCodec>();
        const std::vector<VkImageView> fullViews{fullImage->view};
        fullCodec->initialize(context.physicalDevice(), context.device(), context.timestampPeriod(), hybrid->width,
                              hybrid->height, fullViews, false);
        fullRing = std::make_unique<rawr::zsl_ring::ZslRing>(context.physicalDevice(), context.device(),
                                                             context.queueFamily(), submit, hybrid->count);
        std::vector<std::uint8_t> frameBuffer;
        for (std::uint32_t i = 0; i < hybrid->count; ++i) {
            hybrid->readFrame(i, frameBuffer);
            if (frameBuffer.size() != static_cast<std::size_t>(frameBytes)) {
                throw std::runtime_error("post-shutter RZSL hybrid frame size mismatch");
            }
            std::memcpy(fullStaging->mapped, frameBuffer.data(), static_cast<std::size_t>(frameBytes));
            vkCheck(vkWaitForFences(commands.device, 1, &commands.fence, VK_TRUE, UINT64_MAX),
                    "post-shutter RZSL hybrid prior fence");
            vkCheck(vkResetFences(commands.device, 1, &commands.fence), "post-shutter RZSL hybrid reset fence");
            vkCheck(vkResetCommandBuffer(commands.command, 0), "post-shutter RZSL hybrid reset command");
            VkCommandBufferBeginInfo begin{};
            begin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
            begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
            vkCheck(vkBeginCommandBuffer(commands.command, &begin), "post-shutter RZSL hybrid begin");
            VkImageMemoryBarrier toTransfer{};
            toTransfer.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            toTransfer.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            toTransfer.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            toTransfer.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            toTransfer.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            toTransfer.image = fullImage->image;
            toTransfer.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            toTransfer.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            vkCmdPipelineBarrier(commands.command, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
                                 0, nullptr, 0, nullptr, 1, &toTransfer);
            VkBufferImageCopy copy{};
            copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            copy.imageExtent = {hybrid->width, hybrid->height, 1};
            vkCmdCopyBufferToImage(commands.command, fullStaging->buffer, fullImage->image,
                                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
            VkImageMemoryBarrier toGeneral = toTransfer;
            toGeneral.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            toGeneral.newLayout = VK_IMAGE_LAYOUT_GENERAL;
            toGeneral.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            toGeneral.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
            vkCmdPipelineBarrier(commands.command, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                 VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 0, nullptr, 1, &toGeneral);
            (void)fullCodec->record(commands.command, 0, hybrid->baseMetadata.timestampNs);
            vkCheck(vkEndCommandBuffer(commands.command), "post-shutter RZSL hybrid end");
            VkSubmitInfo submitInfo{};
            submitInfo.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
            submitInfo.commandBufferCount = 1;
            submitInfo.pCommandBuffers = &commands.command;
            submit(submitInfo, commands.fence);
            vkCheck(vkWaitForFences(commands.device, 1, &commands.fence, VK_TRUE, UINT64_MAX),
                    "post-shutter RZSL hybrid encode fence");
            const auto encoded = fullCodec->poll(0);
            if (!encoded || !encoded->validPackedFrame()) {
                throw std::runtime_error("post-shutter RZSL hybrid encoder rejected frame");
            }
            const auto& gpu = encoded->gpuPacket;
            const rawr::zsl_ring::PacketSource packet{gpu.meta,
                                                      gpu.sizes,
                                                      gpu.offsets,
                                                      gpu.payload,
                                                      gpu.streams,
                                                      encoded->width,
                                                      encoded->height,
                                                      encoded->tilesX,
                                                      encoded->tilesY,
                                                      gpu.tableBytes,
                                                      encoded->payloadUsedBytes};
            if (!fullRing->push(kHybridFullFrameIdBase + i, hybrid->baseMetadata.timestampNs, packet)) {
                throw std::runtime_error("post-shutter RZSL hybrid packet ring rejected frame");
            }
        }
        hybridWritten = true;
    } catch (const std::exception& e) {
        __android_log_print(ANDROID_LOG_ERROR, "RawrCamNative", "POST_SHUTTER_RZSL_HYBRID_FAIL %s", e.what());
        hybridWritten = false;
        fullRing.reset();
    }

    // Fence a no-op submission behind the last packet copy. Waiting happens
    // without holding the app queue mutex, so preview remains free to submit.
    vkCheck(vkResetFences(commands.device, 1, &commands.fence), "post-shutter RZSL final reset fence");
    vkCheck(vkResetCommandBuffer(commands.command, 0), "post-shutter RZSL final reset command");
    VkCommandBufferBeginInfo begin{};
    begin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkCheck(vkBeginCommandBuffer(commands.command, &begin), "post-shutter RZSL final begin");
    vkCheck(vkEndCommandBuffer(commands.command), "post-shutter RZSL final end");
    VkSubmitInfo finalSubmit{};
    finalSubmit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    finalSubmit.commandBufferCount = 1;
    finalSubmit.pCommandBuffers = &commands.command;
    submit(finalSubmit, commands.fence);
    vkCheck(vkWaitForFences(commands.device, 1, &commands.fence, VK_TRUE, UINT64_MAX), "post-shutter RZSL final fence");

    auto refs = packetRing.snapshot();
    if (refs.size() != sourceFrames.size()) {
        packetRing.releaseSnapshot(refs);
        if (fullRing) fullRing->clear();
        throw std::runtime_error("post-shutter RZSL packet count mismatch");
    }
    std::vector<rawr::zsl_ring::PacketRef> fullRefs;
    if (hybridWritten) {
        fullRefs = fullRing->snapshot();
        if (fullRefs.size() != hybrid->count) {
            packetRing.releaseSnapshot(refs);
            fullRing->releaseSnapshot(fullRefs);
            throw std::runtime_error("post-shutter RZSL hybrid packet count mismatch");
        }
    }
    std::string hybridRoleDonor;
    if (wantHybrid && hybridWritten) hybridRoleDonor = "rawrHybridRole\tdonor\n";
    if (wantHybrid && !hybridWritten) hybridRoleDonor = "rawrHybridIncomplete\t1\n";
    std::vector<rawrcam::encoding::rzsl::RzslBundleSink::Frame> frames;
    std::vector<std::string> serializedMetadata;
    frames.reserve(refs.size() + fullRefs.size());
    serializedMetadata.reserve(refs.size() + fullRefs.size());
    for (std::size_t i = 0; i < refs.size(); ++i) {
        frames.push_back(rawrcam::encoding::rzsl::RzslBundleSink::Frame{
            refs[i].frameId, refs[i].timestampNs, refs[i].width, refs[i].height, refs[i].tilesX, refs[i].tilesY,
            refs[i].streams, static_cast<std::uint32_t>(refs[i].tableBytes),
            static_cast<std::uint32_t>(refs[i].payloadBytes)});
        std::string frameMetadata =
            rawrcam::encoding::rzsl::RzslBundleSink::serializeMetadata(refs[i].frameId, metadata[i]) + replayMetadata +
            hybridRoleDonor;
        if (emitScores) {
            std::ostringstream scoreLine;
            scoreLine << std::setprecision(9) << "sharpnessScore\t" << sharpnessScores[i] << '\n';
            frameMetadata += scoreLine.str();
        }
        serializedMetadata.push_back(std::move(frameMetadata));
    }
    for (std::size_t i = 0; i < fullRefs.size(); ++i) {
        frames.push_back(rawrcam::encoding::rzsl::RzslBundleSink::Frame{
            fullRefs[i].frameId, fullRefs[i].timestampNs, fullRefs[i].width, fullRefs[i].height, fullRefs[i].tilesX,
            fullRefs[i].tilesY, fullRefs[i].streams, static_cast<std::uint32_t>(fullRefs[i].tableBytes),
            static_cast<std::uint32_t>(fullRefs[i].payloadBytes)});
        std::string frameMetadata =
            rawrcam::encoding::rzsl::RzslBundleSink::serializeMetadata(fullRefs[i].frameId, hybrid->baseMetadata) +
            replayMetadata + "rawrHybridRole\tfull\nrawrHybridFullIndex\t" + std::to_string(i) + '\n';
        serializedMetadata.push_back(std::move(frameMetadata));
    }
    auto reader = packetRing.makePacketReaderSession(refs);
    if (!reader) {
        packetRing.releaseSnapshot(refs);
        if (fullRing) fullRing->clear();
        throw std::runtime_error("post-shutter RZSL packet reader unavailable");
    }
    std::unique_ptr<rawr::zsl_ring::ZslRing::PacketReaderSession> fullReader;
    if (hybridWritten) {
        fullReader = fullRing->makePacketReaderSession(fullRefs);
        if (!fullReader) {
            packetRing.releaseSnapshot(refs);
            fullRing->releaseSnapshot(fullRefs);
            throw std::runtime_error("post-shutter RZSL hybrid packet reader unavailable");
        }
    }
    rawrcam::encoding::rzsl::RzslBundleSink::writeBundle(
        filesDir, cfa, frames, serializedMetadata,
        [&reader, &fullReader](std::uint64_t frameId, std::vector<std::uint8_t>& out) {
            if (frameId >= kHybridFullFrameIdBase) return fullReader ? fullReader->read(frameId, out) : false;
            return reader->read(frameId, out);
        });
    packetRing.releaseSnapshot(refs);
    if (hybridWritten) fullRing->releaseSnapshot(fullRefs);
}
}  // namespace rawrcam::capture::multiframe
