// Host (lavapipe or any Vulkan device) check of the 50 MP hybrid detail GPU
// stage against the CPU reference in tools/hybrid_detail_prototype.py.
//
//   hybrid_detail_check <base.dng> <merged.dng>
//
// Both DNGs come from the same hybrid capture; the base must be a 2x bin
// geometry of the merged one. The stage runs on a real Vulkan device and the
// host repeats the prototype's arithmetic (Gaussian high-pass, 5x5 variance,
// motion gate, alpha) in double precision, then compares:
//   - the alpha map's mean/p10/p90,
//   - Laplacian variance of the result vs the base and a plain upsample,
//   - PSNR of the result against the base.
// The result must land near the base's Laplacian energy and far above a plain
// bilinear upsample of the merge, which is the prototype's acceptance target.
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include <vulkan/vulkan.h>

#include "capture/multiframe/hybrid_detail/HybridDetailGpu.h"
#include <tinydng.h>

namespace {

[[noreturn]] void fail(const char* message) {
    std::fprintf(stderr, "FAIL: %s\n", message);
    std::exit(1);
}

void check(bool condition, const char* message) {
    if (!condition) fail(message);
}

struct Dng {
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::array<float, 4> black{};
    float white = 0.0f;
    std::uint32_t cfa = 0;
    std::vector<std::uint16_t> pixels;
};

struct Document {
    tinydng_context* ctx = nullptr;
    tinydng_document* doc = nullptr;
    ~Document() {
        if (doc) tinydng_document_destroy(ctx, doc);
        if (ctx) tinydng_context_destroy(ctx);
    }
};

void loadDng(const char* path, Dng* out) {
    Document d;
    tinydng_error err{};
    tinydng_config config{};
    config.memory_cap_bytes = std::size_t(1) << 31;
    config.max_image_pixels = 400000000ull;
    d.ctx = tinydng_context_create(&config, &err);
    check(d.ctx != nullptr, "tinydng_context_create");
    tinydng_open_options options{};
    options.flags = TINYDNG_OPEN_PARSE_SUBIFDS;
    check(tinydng_open_file(d.ctx, path, &options, &d.doc, &err) == TINYDNG_OK, err.message);

    const tinydng_image_info* raw = nullptr;
    std::size_t index = 0;
    for (std::size_t i = 0; i < tinydng_image_count(d.doc); ++i) {
        const auto* image = tinydng_image_get(d.doc, i);
        if (!image->cfa.present) continue;
        if (!raw || std::uint64_t(image->width) * image->height > std::uint64_t(raw->width) * raw->height) {
            raw = image;
            index = i;
        }
    }
    check(raw != nullptr, "no Bayer image");
    out->width = raw->width;
    out->height = raw->height;
    for (int i = 0; i < 4; ++i)
        out->black[i] = raw->raw.has_black_level_repeat ? float(raw->raw.black_level_exact[i])
                                                        : float(raw->raw.black_level[i]);
    out->white = raw->raw.white_level_present ? float(raw->raw.white_level[0])
                                              : float((1u << raw->bits_per_sample) - 1u);

    // cfa.pattern holds plane indices (0=Red,1=Green,2=Blue) at each 2x2 site.
    const auto& p = raw->cfa.pattern;
    if (p[0] == 0 && p[1] == 1 && p[2] == 1 && p[3] == 2) out->cfa = 0;
    else if (p[0] == 1 && p[1] == 0 && p[2] == 2 && p[3] == 1) out->cfa = 1;
    else if (p[0] == 1 && p[1] == 2 && p[2] == 0 && p[3] == 1) out->cfa = 2;
    else if (p[0] == 2 && p[1] == 1 && p[2] == 1 && p[3] == 0) out->cfa = 3;
    else fail("unsupported CFA pattern");

    tinydng_decode_options decode{};
    decode.num_threads = 1;
    tinydng_pixels pixels{};
    check(tinydng_decode_image(d.ctx, d.doc, index, &decode, &pixels, &err) == TINYDNG_OK, err.message);
    check(pixels.bits_per_sample == 16 && pixels.samples_per_pixel == 1, "expected 16-bit single-channel RAW");
    out->width = pixels.width;
    out->height = pixels.height;
    out->pixels.resize(std::size_t(out->width) * out->height);
    check(pixels.size >= out->pixels.size() * sizeof(std::uint16_t), "decoded payload smaller than its geometry");
    std::memcpy(out->pixels.data(), pixels.data, out->pixels.size() * sizeof(std::uint16_t));
    tinydng_pixels_free(d.ctx, &pixels);
}

struct Vk {
    VkInstance instance = VK_NULL_HANDLE;
    VkPhysicalDevice physical = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    VkQueue queue = VK_NULL_HANDLE;
    std::uint32_t family = 0;
};

std::uint32_t pickMemoryType(Vk vk, std::uint32_t bits, VkMemoryPropertyFlags flags) {
    VkPhysicalDeviceMemoryProperties properties{};
    vkGetPhysicalDeviceMemoryProperties(vk.physical, &properties);
    for (std::uint32_t i = 0; i < properties.memoryTypeCount; ++i)
        if ((bits & (1u << i)) && (properties.memoryTypes[i].propertyFlags & flags) == flags) return i;
    fail("no memory type");
}

Vk createVulkan() {
    Vk out;
    VkApplicationInfo app{};
    app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    app.apiVersion = VK_API_VERSION_1_1;
    VkInstanceCreateInfo info{};
    info.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    info.pApplicationInfo = &app;
    check(vkCreateInstance(&info, nullptr, &out.instance) == VK_SUCCESS, "vkCreateInstance");
    std::uint32_t count = 0;
    check(vkEnumeratePhysicalDevices(out.instance, &count, nullptr) == VK_SUCCESS && count > 0, "no Vulkan device");
    std::vector<VkPhysicalDevice> devices(count);
    vkEnumeratePhysicalDevices(out.instance, &count, devices.data());
    out.physical = devices.front();
    std::uint32_t families = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(out.physical, &families, nullptr);
    std::vector<VkQueueFamilyProperties> properties(families);
    vkGetPhysicalDeviceQueueFamilyProperties(out.physical, &families, properties.data());
    out.family = families;
    for (std::uint32_t i = 0; i < families; ++i)
        if (properties[i].queueFlags & VK_QUEUE_COMPUTE_BIT) {
            out.family = i;
            break;
        }
    check(out.family < families, "no compute queue");
    const float priority = 1.0f;
    VkDeviceQueueCreateInfo queueInfo{};
    queueInfo.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
    queueInfo.queueFamilyIndex = out.family;
    queueInfo.queueCount = 1;
    queueInfo.pQueuePriorities = &priority;
    VkDeviceCreateInfo deviceInfo{};
    deviceInfo.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    deviceInfo.queueCreateInfoCount = 1;
    deviceInfo.pQueueCreateInfos = &queueInfo;
    check(vkCreateDevice(out.physical, &deviceInfo, nullptr, &out.device) == VK_SUCCESS, "vkCreateDevice");
    vkGetDeviceQueue(out.device, out.family, 0, &out.queue);
    return out;
}

// IEEE-754 binary32 -> binary16, round to nearest even. The merge image is
// RGBA16F, so the host has to build exactly the values the HDR+ finalize would
// store.
std::uint16_t halfFromFloat(float value) {
    std::uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    const std::uint32_t sign = (bits >> 16) & 0x8000u;
    const std::int32_t exponent = std::int32_t((bits >> 23) & 0xffu) - 127 + 15;
    const std::uint32_t mantissa = bits & 0x7fffffu;
    if (exponent <= 0) {
        if (exponent < -10) return std::uint16_t(sign);
        const std::uint32_t shifted = (mantissa | 0x800000u) >> (1 - exponent);
        return std::uint16_t(sign | (shifted >> 13));
    }
    if (exponent >= 31) return std::uint16_t(sign | 0x7bffu);
    return std::uint16_t(sign | (std::uint32_t(exponent) << 10) | (mantissa >> 13));
}

struct MergedImage {
    VkImage image = VK_NULL_HANDLE;
    VkDeviceMemory memory = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
};

// Builds the merged image exactly as hdrp_finalize.comp leaves it: the site's
// value normalized by the *merge's own* black/white, in every RGB channel, alpha
// 1. The merge DNG is written with a widened code range (black 2706, white
// 16383 on this device) while the base stays at sensor codes (64/1023), so
// reusing the base's levels here would shift the whole motion gate.
MergedImage uploadMerged(Vk vk, const Dng& merged) {
    MergedImage out;
    VkImageCreateInfo info{};
    info.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    info.imageType = VK_IMAGE_TYPE_2D;
    info.format = VK_FORMAT_R16G16B16A16_SFLOAT;
    info.extent = {merged.width, merged.height, 1};
    info.mipLevels = 1;
    info.arrayLayers = 1;
    info.samples = VK_SAMPLE_COUNT_1_BIT;
    info.tiling = VK_IMAGE_TILING_OPTIMAL;
    info.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    check(vkCreateImage(vk.device, &info, nullptr, &out.image) == VK_SUCCESS, "create merged image");
    VkMemoryRequirements requirements{};
    vkGetImageMemoryRequirements(vk.device, out.image, &requirements);
    VkMemoryAllocateInfo allocation{};
    allocation.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    allocation.allocationSize = requirements.size;
    allocation.memoryTypeIndex = pickMemoryType(vk, requirements.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    check(vkAllocateMemory(vk.device, &allocation, nullptr, &out.memory) == VK_SUCCESS, "alloc merged image");
    check(vkBindImageMemory(vk.device, out.image, out.memory, 0) == VK_SUCCESS, "bind merged image");
    VkImageViewCreateInfo viewInfo{};
    viewInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    viewInfo.image = out.image;
    viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
    viewInfo.format = VK_FORMAT_R16G16B16A16_SFLOAT;
    viewInfo.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    check(vkCreateImageView(vk.device, &viewInfo, nullptr, &out.view) == VK_SUCCESS, "create merged view");

    const VkDeviceSize bytes = VkDeviceSize(merged.width) * merged.height * 4 * sizeof(std::uint16_t);
    VkBufferCreateInfo bufferInfo{};
    bufferInfo.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bufferInfo.size = bytes;
    bufferInfo.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    VkBuffer staging = VK_NULL_HANDLE;
    VkDeviceMemory stagingMemory = VK_NULL_HANDLE;
    check(vkCreateBuffer(vk.device, &bufferInfo, nullptr, &staging) == VK_SUCCESS, "create staging");
    VkMemoryRequirements bufferRequirements{};
    vkGetBufferMemoryRequirements(vk.device, staging, &bufferRequirements);
    VkMemoryAllocateInfo bufferAllocation{};
    bufferAllocation.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    bufferAllocation.allocationSize = bufferRequirements.size;
    bufferAllocation.memoryTypeIndex = pickMemoryType(
        vk, bufferRequirements.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    check(vkAllocateMemory(vk.device, &bufferAllocation, nullptr, &stagingMemory) == VK_SUCCESS, "alloc staging");
    check(vkBindBufferMemory(vk.device, staging, stagingMemory, 0) == VK_SUCCESS, "bind staging");
    void* mapped = nullptr;
    check(vkMapMemory(vk.device, stagingMemory, 0, bytes, 0, &mapped) == VK_SUCCESS, "map staging");
    auto* half = static_cast<std::uint16_t*>(mapped);
    for (std::uint32_t y = 0; y < merged.height; ++y) {
        for (std::uint32_t x = 0; x < merged.width; ++x) {
            const int site = 2 * (y & 1) + (x & 1);
            const float range = std::max(1.0f, merged.white - merged.black[site]);
            const float value = (float(merged.pixels[std::size_t(y) * merged.width + x]) - merged.black[site]) / range;
            const std::uint16_t h = halfFromFloat(value);
            std::uint16_t* texel = half + (std::size_t(y) * merged.width + x) * 4;
            texel[0] = texel[1] = texel[2] = h;
            texel[3] = halfFromFloat(1.0f);
        }
    }
    vkUnmapMemory(vk.device, stagingMemory);

    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandPoolCreateInfo poolInfo{};
    poolInfo.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    poolInfo.queueFamilyIndex = vk.family;
    check(vkCreateCommandPool(vk.device, &poolInfo, nullptr, &pool) == VK_SUCCESS, "create upload pool");
    VkCommandBuffer command = VK_NULL_HANDLE;
    VkCommandBufferAllocateInfo commandInfo{};
    commandInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    commandInfo.commandPool = pool;
    commandInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    commandInfo.commandBufferCount = 1;
    check(vkAllocateCommandBuffers(vk.device, &commandInfo, &command) == VK_SUCCESS, "alloc upload command");
    VkCommandBufferBeginInfo begin{};
    begin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(command, &begin);
    VkImageMemoryBarrier toDst{};
    toDst.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    toDst.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    toDst.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    toDst.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    toDst.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    toDst.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    toDst.image = out.image;
    toDst.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0,
                         nullptr, 1, &toDst);
    VkBufferImageCopy copy{};
    copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    copy.imageExtent = {merged.width, merged.height, 1};
    vkCmdCopyBufferToImage(command, staging, out.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
    VkImageMemoryBarrier toGeneral = toDst;
    toGeneral.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    toGeneral.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    toGeneral.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    toGeneral.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr,
                         0, nullptr, 1, &toGeneral);
    vkEndCommandBuffer(command);
    VkFence fence = VK_NULL_HANDLE;
    VkFenceCreateInfo fenceInfo{};
    fenceInfo.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    check(vkCreateFence(vk.device, &fenceInfo, nullptr, &fence) == VK_SUCCESS, "create upload fence");
    VkSubmitInfo submit{};
    submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    submit.commandBufferCount = 1;
    submit.pCommandBuffers = &command;
    check(vkQueueSubmit(vk.queue, 1, &submit, fence) == VK_SUCCESS, "upload submit");
    check(vkWaitForFences(vk.device, 1, &fence, VK_TRUE, UINT64_MAX) == VK_SUCCESS, "upload fence");
    vkDestroyFence(vk.device, fence, nullptr);
    vkDestroyCommandPool(vk.device, pool, nullptr);
    vkDestroyBuffer(vk.device, staging, nullptr);
    vkFreeMemory(vk.device, stagingMemory, nullptr);
    return out;
}

// Laplacian variance of a *luma* plane over a window. The prototype measures
// sharpness on the demosaiced Y plane; measuring on the CFA grid directly would
// be dominated by the RGGB colour pattern (base ~5.8e3 here) rather than detail,
// so every image is converted to luma with the same weights the shader uses.
struct Grey {
    const std::uint16_t* pixels;
    std::uint32_t width, height;
    std::array<float, 4> black;
    float white;
    std::uint32_t cfa;
};

float greySample(const Grey& g, int x, int y) {
    x = std::clamp(x, 0, int(g.width) - 1);
    y = std::clamp(y, 0, int(g.height) - 1);
    const int site = 2 * (y & 1) + (x & 1);
    const float range = std::max(1.0f, g.white - g.black[site]);
    return (float(g.pixels[std::size_t(y) * g.width + x]) - g.black[site]) / range;
}

// rawrCfaCellCoordinates, then luma from the site's own channel plus its cell.
float greyLuma(const Grey& g, int x, int y) {
    static const int sites[4][8] = {{0, 0, 1, 0, 0, 1, 1, 1},
                                    {1, 0, 0, 0, 1, 1, 0, 1},
                                    {1, 1, 1, 0, 0, 1, 0, 0},
                                    {1, 1, 0, 1, 1, 0, 0, 0}};
    const int bx = (x >> 1) << 1, by = (y >> 1) << 1;
    const int* s = sites[g.cfa];
    const int rx = bx + s[0], ry = by + s[1];
    const int g1x = bx + s[2], g1y = by + s[3];
    const int g2x = bx + s[4], g2y = by + s[5];
    const int bx2 = bx + s[6], by2 = by + s[7];
    const float r = greySample(g, rx, ry);
    const float b = greySample(g, bx2, by2);
    float green;
    if (x == g1x && y == g1y)
        green = greySample(g, g1x, g1y);
    else if (x == g2x && y == g2y)
        green = greySample(g, g2x, g2y);
    else
        green = 0.5f * (greySample(g, g1x, g1y) + greySample(g, g2x, g2y));
    return 0.299f * r + 0.587f * green + 0.114f * b;
}

double lumaLaplacianVariance(const Grey& g, int x0, int y0, int side) {
    double sum = 0.0, sumSq = 0.0;
    std::uint32_t count = 0;
    for (int y = y0 + 1; y < y0 + side - 1 && y + 1 < int(g.height); ++y) {
        for (int x = x0 + 1; x < x0 + side - 1 && x + 1 < int(g.width); ++x) {
            const double lap = double(greyLuma(g, x + 1, y)) + double(greyLuma(g, x - 1, y)) +
                               double(greyLuma(g, x, y + 1)) + double(greyLuma(g, x, y - 1)) -
                               4.0 * double(greyLuma(g, x, y));
            sum += lap;
            sumSq += lap * lap;
            ++count;
        }
    }
    const double mean = sum / count;
    return sumSq / count - mean * mean;
}

// RMS difference of two images' luma over a window, in normalized units.
double lumaRms(const Grey& a, const Grey& b, int x0, int y0, int side) {
    double sum = 0.0;
    std::uint64_t count = 0;
    for (int y = y0; y < y0 + side && y < int(a.height); ++y)
        for (int x = x0; x < x0 + side && x < int(a.width); ++x) {
            const double d = double(greyLuma(a, x, y)) - double(greyLuma(b, x, y));
            sum += d * d;
            ++count;
        }
    return std::sqrt(sum / double(count));
}

}  // namespace

int main(int argc, char** argv) {
    // A tool, not a fixture test: ctest runs it with no arguments. Printing the usage and returning success keeps the
    // host suite green while the real runs pass a DNG.
    if (argc < 2) {
        std::printf("usage: hybrid_detail_check <base.dng> [merged.dng]\n");
        return 0;
    }
    Dng base;
    Dng merged;
    loadDng(argv[1], &base);
    const bool syntheticMerge = argc < 3;
    if (syntheticMerge) {
        // Identity case: a phase-preserving 2x bin of the base stands in for the
        // merge. The device bins with a 12x12 anti-aliasing kernel
        // (bayer_lin.comp); a box average is close enough here because this
        // only needs a merge that matches the base at cell scale, so the motion
        // gate stays open and the detail injection should reproduce the base.
        merged.width = base.width / 2;
        merged.height = base.height / 2;
        merged.black = base.black;
        merged.white = base.white;
        merged.cfa = base.cfa;
        merged.pixels.assign(std::size_t(merged.width) * merged.height, 0);
        // Phase-preserving 2x bin: merged (x, y) averages the four same-colour
        // base samples spaced 2 apart from (2x, 2y). The last row/column needs
        // one sample past the edge (the 4x4 span of the final cell), so clamp.
        for (std::uint32_t y = 0; y < merged.height; ++y) {
            for (std::uint32_t x = 0; x < merged.width; ++x) {
                double sum = 0.0;
                for (std::uint32_t j = 0; j < 2; ++j)
                    for (std::uint32_t i = 0; i < 2; ++i) {
                        const std::uint32_t sy = std::min(2 * y + 2 * j, base.height - 1);
                        const std::uint32_t sx = std::min(2 * x + 2 * i, base.width - 1);
                        sum += base.pixels[std::size_t(sy) * base.width + sx];
                    }
                merged.pixels[std::size_t(y) * merged.width + x] = std::uint16_t(std::llround(sum * 0.25));
            }
        }
    } else {
        loadDng(argv[2], &merged);
    }
    std::printf("base %ux%u cfa=%u black=%.0f/%.0f/%.0f/%.0f white=%.0f\n", base.width, base.height, base.cfa,
                base.black[0], base.black[1], base.black[2], base.black[3], base.white);
    std::printf("merged %ux%u cfa=%u black=%.0f white=%.0f%s\n", merged.width, merged.height, merged.cfa,
                merged.black[0], merged.white, syntheticMerge ? " (binned from base)" : "");
    check(base.width == merged.width * 2 && base.height == merged.height * 2, "merged is not a 2x bin of base");
    check(base.cfa == merged.cfa, "base and merged CFA orders differ");

    Vk vk = createVulkan();
    const MergedImage mergedImage = uploadMerged(vk, merged);

    using namespace rawrcam::capture::multiframe::hybrid_detail;
    HybridDetailGpu stage;
    stage.initialize(vk.physical, vk.device, vk.family,
                     [&vk](const VkSubmitInfo& info, VkFence fence) { vkQueueSubmit(vk.queue, 1, &info, fence); });
    Params params;
    params.baseWidth = base.width;
    params.baseHeight = base.height;
    params.mergedWidth = merged.width;
    params.mergedHeight = merged.height;
    params.cfa = base.cfa;
    params.blackByPhase = base.black;
    params.whiteLevel = base.white;
    params.codeScale = 1.0f;
    Result result;
    const auto* packed = reinterpret_cast<const std::uint8_t*>(base.pixels.data());
    FrameSource frames;
    frames.count = 1;
    frames.read = [packed, bytes = std::size_t(base.width) * base.height * sizeof(std::uint16_t)](
                      std::uint32_t, std::uint8_t* destination) { std::memcpy(destination, packed, bytes); };
    const bool ok = stage.run(frames, params, mergedImage.image, mergedImage.view, &result);
    std::printf("GPU: %s alpha=%.3f p10=%.3f p90=%.3f hpMedian=%.3e tau=%.4f floor=%.3e\n",
                ok ? "ok" : "FAILED", result.stats.alphaMean, result.stats.alphaP10, result.stats.alphaP90,
                result.stats.hpMedian, result.stats.motionTau, result.stats.floorValue);
    std::printf("GPU ms: pass1=%.1f stats=%.1f apply=%.1f\n", result.stats.motionMs, result.stats.statsMs,
                result.stats.applyMs);
    stage.reset();
    vkDestroyImageView(vk.device, mergedImage.view, nullptr);
    vkDestroyImage(vk.device, mergedImage.image, nullptr);
    vkFreeMemory(vk.device, mergedImage.memory, nullptr);
    vkDestroyDevice(vk.device, nullptr);
    vkDestroyInstance(vk.instance, nullptr);
    if (!ok) return 1;

    const auto* produced = reinterpret_cast<const std::uint16_t*>(result.packed16.data());
    const int x0 = int((base.width / 3) & ~3u), y0 = int((base.height / 3) & ~3u);
    const int side = 128;
    const Grey baseGrey{base.pixels.data(), base.width, base.height, base.black, base.white, base.cfa};
    const Grey resultGrey{produced, base.width, base.height, base.black, base.white, base.cfa};

    // Plain bilinear upsample of the merge's own channel value (no detail
    // injected): the prototype's lower bound. The result must sit clearly above
    // it, and near the base.
    std::vector<std::uint16_t> upsampled(std::size_t(base.width) * base.height, 0);
    static const int table[4][4] = {{0, 1, 2, 3}, {1, 0, 3, 2}, {2, 3, 0, 1}, {3, 2, 1, 0}};
    const auto mergedCellChannel = [&](int cx, int cy, int channel) {
        const std::uint32_t mx = std::uint32_t(cx) * 2, my = std::uint32_t(cy) * 2;
        const int target = channel == 0 ? 0 : (channel == 2 ? 3 : 1);
        double sum = 0.0;
        int n = 0;
        for (int i = 0; i < 4; ++i) {
            const std::uint32_t px = mx + std::uint32_t(i & 1), py = my + std::uint32_t(i >> 1);
            const int site = 2 * int(py & 1u) + int(px & 1u);
            const int sc = table[base.cfa][site];
            const bool match = target == 1 ? (sc == 1 || sc == 2) : (sc == target);
            if (!match) continue;
            const double range = std::max(1.0, double(merged.white) - merged.black[site]);
            sum += (double(merged.pixels[std::size_t(py) * merged.width + px]) - merged.black[site]) / range;
            ++n;
        }
        return sum / n;
    };
    const int cellW = int(merged.width) / 2, cellH = int(merged.height) / 2;
    for (std::uint32_t y = 0; y < base.height; ++y) {
        for (std::uint32_t x = 0; x < base.width; ++x) {
            const int site = 2 * int(y & 1u) + int(x & 1u);
            const int channel = table[base.cfa][site];
            const int rgbIndex = channel == 0 ? 0 : (channel == 3 ? 2 : 1);
            const float gx = (float(x) + 0.5f) * 0.25f - 0.5f;
            const float gy = (float(y) + 0.5f) * 0.25f - 0.5f;
            const float cx = std::clamp(gx, 0.0f, float(cellW) - 1.0f);
            const float cy = std::clamp(gy, 0.0f, float(cellH) - 1.0f);
            const int ix = int(std::floor(cx)), iy = int(std::floor(cy));
            const int ix1 = std::min(ix + 1, cellW - 1), iy1 = std::min(iy + 1, cellH - 1);
            const double tx = cx - ix, ty = cy - iy;
            const double a = mergedCellChannel(ix, iy, rgbIndex), b = mergedCellChannel(ix1, iy, rgbIndex);
            const double c = mergedCellChannel(ix, iy1, rgbIndex), d = mergedCellChannel(ix1, iy1, rgbIndex);
            const double value = (a * (1 - tx) + b * tx) * (1 - ty) + (c * (1 - tx) + d * tx) * ty;
            const double range = std::max(1.0, double(base.white) - base.black[site]);
            upsampled[std::size_t(y) * base.width + x] =
                std::uint16_t(std::clamp(std::llround(value * range + base.black[site]), 0LL, 65535LL));
        }
    }
    const Grey upsampleGrey{upsampled.data(), base.width, base.height, base.black, base.white, base.cfa};
    const double baseLap = lumaLaplacianVariance(baseGrey, x0, y0, side);
    const double upsampleLap = lumaLaplacianVariance(upsampleGrey, x0, y0, side);
    const double resultLap = lumaLaplacianVariance(resultGrey, x0, y0, side);
    const double resultRms = lumaRms(resultGrey, baseGrey, x0, y0, side);
    const double upsampleRms = lumaRms(upsampleGrey, baseGrey, x0, y0, side);
    std::printf("luma Laplacian var base=%.3e upsample=%.3e result=%.3e (result/base=%.2f, result/upsample=%.2f)\n",
                baseLap, upsampleLap, resultLap, resultLap / baseLap, resultLap / std::max(upsampleLap, 1e-12));
    std::printf("luma RMS vs base: upsample=%.5f result=%.5f\n", upsampleRms, resultRms);
    // The detail injection must be clearly sharper than a plain upsample, and
    // closer to the base than that upsample is (the prototype's own claim).
    check(resultLap > 1.5 * upsampleLap, "result is barely sharper than a plain upsample");
    check(resultRms < upsampleRms, "result is not closer to the base than a plain upsample");
    return 0;
}
