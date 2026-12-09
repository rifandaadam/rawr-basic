#include "capture/RawUpload.h"

#include <cstring>
#include <mutex>
#include <stdexcept>
#include <string>

namespace rawrcam::capture {
namespace {
void check(VkResult result, const char* operation) {
    if (result != VK_SUCCESS) throw std::runtime_error(std::string(operation) + " VkResult=" + std::to_string(result));
}

std::uint32_t memoryType(VkPhysicalDevice physical, std::uint32_t bits, VkMemoryPropertyFlags flags) {
    VkPhysicalDeviceMemoryProperties properties{};
    vkGetPhysicalDeviceMemoryProperties(physical, &properties);
    for (std::uint32_t i = 0; i < properties.memoryTypeCount; ++i)
        if ((bits & (1u << i)) && (properties.memoryTypes[i].propertyFlags & flags) == flags) return i;
    throw std::runtime_error("raw upload: no matching memory type");
}
}  // namespace

RawUpload::RawUpload(vulkan::VulkanContext& context, std::uint32_t width, std::uint32_t height, std::uint32_t count)
    : physical_(context.physicalDevice()), device_(context.device()), queue_(context.multiframeQueue()),
      submitMutex_(&context.mfSubmitMutex()), queueFamily_(context.queueFamily()), width_(width), height_(height) {
    if (!width_ || !height_ || !count) throw std::runtime_error("raw upload: empty geometry");
    stagingBytes_ = VkDeviceSize(width_) * height_ * sizeof(std::uint16_t);

    VkBufferCreateInfo bufferInfo{};
    bufferInfo.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bufferInfo.size = stagingBytes_;
    bufferInfo.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    bufferInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    check(vkCreateBuffer(device_, &bufferInfo, nullptr, &staging_), "raw upload staging buffer");
    VkMemoryRequirements requirements{};
    vkGetBufferMemoryRequirements(device_, staging_, &requirements);
    VkMemoryAllocateInfo allocation{};
    allocation.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    allocation.allocationSize = requirements.size;
    allocation.memoryTypeIndex =
        memoryType(physical_, requirements.memoryTypeBits,
                   VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    check(vkAllocateMemory(device_, &allocation, nullptr, &stagingMemory_), "raw upload staging memory");
    check(vkBindBufferMemory(device_, staging_, stagingMemory_, 0), "raw upload staging bind");
    check(vkMapMemory(device_, stagingMemory_, 0, stagingBytes_, 0, &stagingMapped_), "raw upload staging map");

    images_.reserve(count);
    for (std::uint32_t i = 0; i < count; ++i)
        images_.push_back(rawr::vk::createOwnedImage(physical_, device_, width_, height_, VK_FORMAT_R16_UINT,
                                                     VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT));

    VkCommandPoolCreateInfo poolInfo{};
    poolInfo.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    poolInfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    poolInfo.queueFamilyIndex = queueFamily_;
    check(vkCreateCommandPool(device_, &poolInfo, nullptr, &commandPool_), "raw upload command pool");
    VkCommandBufferAllocateInfo commandInfo{};
    commandInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    commandInfo.commandPool = commandPool_;
    commandInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    commandInfo.commandBufferCount = 1;
    check(vkAllocateCommandBuffers(device_, &commandInfo, &command_), "raw upload command buffer");
    VkFenceCreateInfo fenceInfo{};
    fenceInfo.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    fenceInfo.flags = VK_FENCE_CREATE_SIGNALED_BIT;
    check(vkCreateFence(device_, &fenceInfo, nullptr, &fence_), "raw upload fence");
}

RawUpload::~RawUpload() { destroy(); }

void RawUpload::upload(std::uint32_t index, const std::uint8_t* packed) {
    if (index >= images_.size()) throw std::runtime_error("raw upload: index out of range");
    if (!packed) throw std::runtime_error("raw upload: null frame");
    std::memcpy(stagingMapped_, packed, std::size_t(stagingBytes_));

    VkImage image = images_[index].image;
    check(vkResetCommandBuffer(command_, 0), "raw upload reset command");
    VkCommandBufferBeginInfo begin{};
    begin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    check(vkBeginCommandBuffer(command_, &begin), "raw upload begin");

    VkImageMemoryBarrier toDst{};
    toDst.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    toDst.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    toDst.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    toDst.srcQueueFamilyIndex = toDst.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    toDst.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    toDst.image = image;
    toDst.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdPipelineBarrier(command_, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0,
                         nullptr, 1, &toDst);

    VkBufferImageCopy region{};
    region.bufferOffset = 0;
    region.bufferRowLength = width_;
    region.bufferImageHeight = height_;
    region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.imageOffset = {0, 0, 0};
    region.imageExtent = {width_, height_, 1};
    vkCmdCopyBufferToImage(command_, staging_, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);

    VkImageMemoryBarrier toRead{};
    toRead.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    toRead.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    toRead.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    toRead.srcQueueFamilyIndex = toRead.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    toRead.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    toRead.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    toRead.image = image;
    toRead.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdPipelineBarrier(command_, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 0,
                         nullptr, 1, &toRead);
    check(vkEndCommandBuffer(command_), "raw upload end");

    VkSubmitInfo submit{};
    submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    submit.commandBufferCount = 1;
    submit.pCommandBuffers = &command_;
    check(vkResetFences(device_, 1, &fence_), "raw upload reset fence");
    {
        std::lock_guard<std::mutex> lock(*submitMutex_);
        check(vkQueueSubmit(queue_, 1, &submit, fence_), "raw upload submit");
    }
    check(vkWaitForFences(device_, 1, &fence_, VK_TRUE, UINT64_MAX), "raw upload wait");
}

void RawUpload::destroy() noexcept {
    if (!device_) return;
    for (auto& image : images_) rawr::vk::destroyOwnedImage(device_, image);
    images_.clear();
    if (commandPool_) vkDestroyCommandPool(device_, commandPool_, nullptr);
    if (fence_) vkDestroyFence(device_, fence_, nullptr);
    if (staging_) vkDestroyBuffer(device_, staging_, nullptr);
    if (stagingMemory_) vkFreeMemory(device_, stagingMemory_, nullptr);
    commandPool_ = VK_NULL_HANDLE;
    command_ = VK_NULL_HANDLE;
    fence_ = VK_NULL_HANDLE;
    staging_ = VK_NULL_HANDLE;
    stagingMemory_ = VK_NULL_HANDLE;
    stagingMapped_ = nullptr;
    device_ = VK_NULL_HANDLE;
}

}  // namespace rawrcam::capture
