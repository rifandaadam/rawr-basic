#pragma once

#include <cstdint>
#include <mutex>
#include <vector>

#include "vulkan/ImageResources.h"
#include "vulkan/VulkanContext.h"

namespace rawrcam::capture {

// Uploads journaled RAW16 frames (tight rows, width * 2 bytes) into one device-local R16_UINT image per frame, so the
// Hybrid Rexture route can merge the full-size frames that otherwise only live on disk. The images match what
// ReducedRaw produces for the binned base (VK_FORMAT_R16_UINT, GENERAL layout), so the merge reads them unchanged.
//
// One host-visible staging buffer is reused for every frame; each upload is fenced before it returns, so peak host
// memory is a single frame and the caller never has to keep N frames resident.
class RawUpload final {
   public:
    RawUpload(vulkan::VulkanContext& context, std::uint32_t width, std::uint32_t height, std::uint32_t count);
    ~RawUpload();
    RawUpload(const RawUpload&) = delete;
    RawUpload& operator=(const RawUpload&) = delete;

    [[nodiscard]] std::uint32_t count() const noexcept { return static_cast<std::uint32_t>(images_.size()); }
    [[nodiscard]] std::uint32_t width() const noexcept { return width_; }
    [[nodiscard]] std::uint32_t height() const noexcept { return height_; }
    [[nodiscard]] VkFormat format() const noexcept { return VK_FORMAT_R16_UINT; }
    [[nodiscard]] VkImage image(std::uint32_t index) const { return images_.at(index).image; }
    [[nodiscard]] VkImageView view(std::uint32_t index) const { return images_.at(index).view; }

    // Fills frame `index` from `packed` and blocks until the copy has completed.
    void upload(std::uint32_t index, const std::uint8_t* packed);

   private:
    void destroy() noexcept;

    VkPhysicalDevice physical_ = VK_NULL_HANDLE;
    VkDevice device_ = VK_NULL_HANDLE;
    VkQueue queue_ = VK_NULL_HANDLE;
    std::mutex* submitMutex_ = nullptr;
    std::uint32_t queueFamily_ = 0;
    std::uint32_t width_ = 0;
    std::uint32_t height_ = 0;
    std::vector<rawr::vk::OwnedImage> images_;

    VkBuffer staging_ = VK_NULL_HANDLE;
    VkDeviceMemory stagingMemory_ = VK_NULL_HANDLE;
    void* stagingMapped_ = nullptr;
    VkDeviceSize stagingBytes_ = 0;

    VkCommandPool commandPool_ = VK_NULL_HANDLE;
    VkCommandBuffer command_ = VK_NULL_HANDLE;
    VkFence fence_ = VK_NULL_HANDLE;
};

}  // namespace rawrcam::capture
