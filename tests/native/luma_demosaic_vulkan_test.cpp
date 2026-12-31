// Hybrid luma-from-demosaic swap (luma_demosaic_swap.comp, LumaDemosaicGpu::run):
//  - dst = src + (Y(dem) - Y(src)): the luma of the demosaiced image replaces the hybrid luma;
//  - the hybrid chroma (R - Y, B - Y) is unchanged: demosaic colour speckle never reaches the output;
//  - src alpha is preserved, and no channel goes below 0.
// Requires a Vulkan device (MoltenVK on macOS, lavapipe on Linux).
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <vector>

#include "capture/multiframe/luma_demosaic/LumaDemosaicGpu.h"
#include "vk_test_common.hpp"

namespace {

constexpr std::uint32_t kW = 256, kH = 192;

std::uint16_t toHalf(float f) {
    std::uint32_t x;
    std::memcpy(&x, &f, 4);
    const std::uint32_t sign = (x >> 16) & 0x8000u;
    const int exp = int((x >> 23) & 0xffu) - 127 + 15;
    std::uint32_t mant = x & 0x7fffffu;
    if (exp <= 0) return std::uint16_t(sign);
    if (exp >= 31) return std::uint16_t(sign | 0x7c00u);
    const std::uint32_t round = mant & 0x1fffu;
    mant >>= 13;
    std::uint32_t h = sign | (std::uint32_t(exp) << 10) | mant;
    if (round > 0x1000u || (round == 0x1000u && (mant & 1u))) ++h;
    return std::uint16_t(h);
}

float fromHalf(std::uint16_t h) {
    const std::uint32_t sign = (h >> 15) & 1u;
    const std::uint32_t exp = (h >> 10) & 0x1fu;
    const std::uint32_t mant = h & 0x3ffu;
    float v;
    if (exp == 0) v = std::ldexp(float(mant), -24);
    else if (exp == 31) v = mant ? NAN : INFINITY;
    else v = std::ldexp(float(mant) + 1024.0f, int(exp) - 25);
    return sign ? -v : v;
}

struct Gpu {
    vktest::Ctx c = vktest::ctx();
    VkCommandPool pool{};
    VkCommandBuffer cmd{};
    VkFence fence{};
    Gpu() {
        VkCommandPoolCreateInfo pi{};
        pi.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
        pi.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        pi.queueFamilyIndex = c.qf;
        vktest::ck(vkCreateCommandPool(c.dev, &pi, nullptr, &pool), "pool");
        VkCommandBufferAllocateInfo ai{};
        ai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        ai.commandPool = pool;
        ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        ai.commandBufferCount = 1;
        vktest::ck(vkAllocateCommandBuffers(c.dev, &ai, &cmd), "cmd");
        VkFenceCreateInfo fi{};
        fi.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
        vktest::ck(vkCreateFence(c.dev, &fi, nullptr, &fence), "fence");
    }
    ~Gpu() {
        vkDeviceWaitIdle(c.dev);
        vkDestroyFence(c.dev, fence, nullptr);
        vkDestroyCommandPool(c.dev, pool, nullptr);
        vktest::delCtx(c);
    }
    template <typename F>
    void oneShot(F&& record) {
        vktest::ck(vkResetCommandBuffer(cmd, 0), "reset");
        VkCommandBufferBeginInfo bi{};
        bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        vktest::ck(vkBeginCommandBuffer(cmd, &bi), "begin");
        record(cmd);
        vktest::ck(vkEndCommandBuffer(cmd), "end");
        VkSubmitInfo si{};
        si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        si.commandBufferCount = 1;
        si.pCommandBuffers = &cmd;
        vktest::ck(vkResetFences(c.dev, 1, &fence), "reset fence");
        vktest::ck(vkQueueSubmit(c.q, 1, &si, fence), "submit");
        vktest::ck(vkWaitForFences(c.dev, 1, &fence, VK_TRUE, UINT64_MAX), "wait");
    }
};

void upload(Gpu& g, vktest::Img& img, const std::vector<std::uint16_t>& pixels) {
    const VkDeviceSize bytes = VkDeviceSize(kW) * kH * 8u;
    auto buf = vktest::mkBuf(g.c.pd, g.c.dev, bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                             VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    void* mapped = nullptr;
    vktest::ck(vkMapMemory(g.c.dev, buf.m, 0, bytes, 0, &mapped), "map");
    std::memcpy(mapped, pixels.data(), std::size_t(bytes));
    vkUnmapMemory(g.c.dev, buf.m);
    g.oneShot([&](VkCommandBuffer cmd) {
        VkImageMemoryBarrier init{};
        init.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        init.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        init.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        init.srcQueueFamilyIndex = init.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        init.image = img.i;
        init.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        init.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0,
                             nullptr, 1, &init);
        VkBufferImageCopy region{};
        region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        region.imageExtent = {kW, kH, 1};
        vkCmdCopyBufferToImage(cmd, buf.b, img.i, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
        VkImageMemoryBarrier ready{};
        ready.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        ready.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        ready.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        ready.srcQueueFamilyIndex = ready.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        ready.image = img.i;
        ready.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        ready.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        ready.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr,
                             0, nullptr, 1, &ready);
    });
    vktest::delBuf(g.c.dev, buf);
}

std::vector<std::uint16_t> readback(Gpu& g, const vktest::Img& img) {
    const VkDeviceSize bytes = VkDeviceSize(kW) * kH * 8u;
    auto buf = vktest::mkBuf(g.c.pd, g.c.dev, bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                             VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    g.oneShot([&](VkCommandBuffer cmd) {
        VkImageMemoryBarrier toSrc{};
        toSrc.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        toSrc.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
        toSrc.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        toSrc.srcQueueFamilyIndex = toSrc.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        toSrc.image = img.i;
        toSrc.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        toSrc.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        toSrc.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr,
                             0, nullptr, 1, &toSrc);
        VkBufferImageCopy region{};
        region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        region.imageExtent = {kW, kH, 1};
        vkCmdCopyImageToBuffer(cmd, img.i, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buf.b, 1, &region);
    });
    void* mapped = nullptr;
    vktest::ck(vkMapMemory(g.c.dev, buf.m, 0, bytes, 0, &mapped), "map readback");
    std::vector<std::uint16_t> out(std::size_t(kW) * kH * 4);
    std::memcpy(out.data(), mapped, std::size_t(bytes));
    vkUnmapMemory(g.c.dev, buf.m);
    vktest::delBuf(g.c.dev, buf);
    return out;
}

}  // namespace

int main() {
    Gpu g;

    // Hybrid RGB: smooth base + strong 2 px checkerboard luma + fixed chroma offsets (R - Y = +0.02, B - Y = -0.01).
    // Demosaic stand-in: the same image without the checkerboard (its luma is the smooth base) and with different
    // chroma (demosaic colour speckle).
    std::vector<std::uint16_t> hybrid(std::size_t(kW) * kH * 4), dem(std::size_t(kW) * kH * 4);
    std::vector<float> srcY(std::size_t(kW) * kH), demY(std::size_t(kW) * kH), chromaR(std::size_t(kW) * kH),
        chromaB(std::size_t(kW) * kH);
    for (std::uint32_t y = 0; y < kH; ++y) {
        for (std::uint32_t x = 0; x < kW; ++x) {
            const std::size_t i = std::size_t(y) * kW + x;
            const float base = 0.18f + 0.002f * float(x) + 0.001f * float(y);
            const float alt = ((x + y) & 1u) ? 0.01f : -0.01f;
            const float ys = base + alt;
            const float dr = 0.02f, db = -0.01f;
            const float ys_d = base;
            const float dcr = 0.06f * alt, dcb = -0.05f * alt;
            const float s[3] = {ys + dr, ys, ys + db};
            const float d[3] = {ys_d + dcr, ys_d, ys_d + dcb};
            for (int ch = 0; ch < 3; ++ch) {
                hybrid[i * 4 + ch] = toHalf(std::clamp(s[ch], 0.0f, 1.0f));
                dem[i * 4 + ch] = toHalf(std::clamp(d[ch], 0.0f, 1.0f));
            }
            hybrid[i * 4 + 3] = toHalf(0.5f + 0.001f * float(x & 7u));
            dem[i * 4 + 3] = toHalf(1.0f);
            const float ysW = 0.299f * s[0] + 0.587f * s[1] + 0.114f * s[2];
            srcY[i] = ysW;
            demY[i] = 0.299f * d[0] + 0.587f * d[1] + 0.114f * d[2];
            chromaR[i] = s[0] - ysW;
            chromaB[i] = s[2] - ysW;
        }
    }

    auto srcImg = vktest::mkImg(g.c.pd, g.c.dev, kW, kH, VK_FORMAT_R16G16B16A16_SFLOAT,
                                VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                                    VK_IMAGE_USAGE_TRANSFER_DST_BIT);
    auto demImg = vktest::mkImg(g.c.pd, g.c.dev, kW, kH, VK_FORMAT_R16G16B16A16_SFLOAT,
                                VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                                    VK_IMAGE_USAGE_TRANSFER_DST_BIT);
    upload(g, srcImg, hybrid);
    upload(g, demImg, dem);

    rawrcam::capture::multiframe::LumaDemosaicGpu swap;
    swap.initialize(g.c.pd, g.c.dev, g.c.qf, [&](const VkSubmitInfo& info, VkFence fence) {
        vktest::ck(vkQueueSubmit(g.c.q, 1, &info, fence), "swap submit");
    });
    if (!swap.run(srcImg.i, srcImg.v, demImg.v, kW, kH)) throw std::runtime_error("swap run failed");
    swap.reset();
    auto out = readback(g, srcImg);
    vktest::delImg(g.c.dev, srcImg);
    vktest::delImg(g.c.dev, demImg);

    double lumaErr = 0.0, chromaRDrift = 0.0, chromaBDrift = 0.0, alphaDrift = 0.0;
    float minValue = 1.0f;
    for (std::uint32_t y = 0; y < kH; ++y) {
        for (std::uint32_t x = 0; x < kW; ++x) {
            const std::size_t i = std::size_t(y) * kW + x;
            const float r = fromHalf(out[i * 4]), gg = fromHalf(out[i * 4 + 1]), b = fromHalf(out[i * 4 + 2]);
            const float a = fromHalf(out[i * 4 + 3]);
            minValue = std::min({minValue, r, gg, b});
            const float yo = 0.299f * r + 0.587f * gg + 0.114f * b;
            lumaErr += std::abs(yo - demY[i]);
            chromaRDrift += std::abs((r - yo) - chromaR[i]);
            chromaBDrift += std::abs((b - yo) - chromaB[i]);
            alphaDrift += std::abs(a - fromHalf(hybrid[i * 4 + 3]));
        }
    }
    const double n = double(kW) * kH;
    lumaErr /= n, chromaRDrift /= n, chromaBDrift /= n, alphaDrift /= n;
    std::printf("luma_err=%.6f chroma_r_drift=%.6f chroma_b_drift=%.6f alpha_drift=%.6f min=%.5f\n", lumaErr,
                chromaRDrift, chromaBDrift, alphaDrift, minValue);
    // Half-float round trip: src (hybrid) and the demosaic luma are stored as f16, so the luma/chroma terms carry
    // ~1e-3 rounding; the swap itself introduces only that plus fp16 of the output.
    if (lumaErr > 2.0e-3 || chromaRDrift > 2.0e-3 || chromaBDrift > 2.0e-3 || alphaDrift > 1.0e-4 || minValue < 0.0f) {
        std::fprintf(stderr, "luma_demosaic_vulkan_test FAILED\n");
        return 1;
    }

    // Dark pixels with a negative luma move: the whole chroma vector must be scaled by one fit
    // (direction preserved), not clipped per channel into a green dot.
    {
        const float base[3] = {0.0001f, 0.0005f, 0.0002f};
        std::vector<std::uint16_t> hD(std::size_t(kW) * kH * 4), dD(std::size_t(kW) * kH * 4);
        std::vector<float> ysD(std::size_t(kW) * kH), ydD(std::size_t(kW) * kH), crD(std::size_t(kW) * kH),
            cbD(std::size_t(kW) * kH);
        for (std::uint32_t y = 0; y < kH; ++y) {
            for (std::uint32_t x = 0; x < kW; ++x) {
                const std::size_t i = std::size_t(y) * kW + x;
                const float alt = ((x + y) & 1u) ? 1.0f : 0.97f;
                const float s[3] = {base[0] * alt, base[1] * alt, base[2] * alt};
                const float ys = 0.299f * s[0] + 0.587f * s[1] + 0.114f * s[2];
                const float yd = ys * 0.5f;   // negative luma delta
                const float d[3] = {yd, yd, yd};   // neutral demosaic: only its luma is used
                for (int ch = 0; ch < 3; ++ch) {
                    hD[i * 4 + ch] = toHalf(s[ch]);
                    dD[i * 4 + ch] = toHalf(d[ch]);
                }
                hD[i * 4 + 3] = toHalf(1.0f);
                dD[i * 4 + 3] = toHalf(1.0f);
                ysD[i] = ys;
                ydD[i] = yd;
                crD[i] = s[0] - ys;
                cbD[i] = s[2] - ys;
            }
        }
        auto srcD = vktest::mkImg(g.c.pd, g.c.dev, kW, kH, VK_FORMAT_R16G16B16A16_SFLOAT,
                                  VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                                      VK_IMAGE_USAGE_TRANSFER_DST_BIT);
        auto demD = vktest::mkImg(g.c.pd, g.c.dev, kW, kH, VK_FORMAT_R16G16B16A16_SFLOAT,
                                  VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                                      VK_IMAGE_USAGE_TRANSFER_DST_BIT);
        upload(g, srcD, hD);
        upload(g, demD, dD);
        rawrcam::capture::multiframe::LumaDemosaicGpu swapD;
        swapD.initialize(g.c.pd, g.c.dev, g.c.qf, [&](const VkSubmitInfo& info, VkFence fence) {
            vktest::ck(vkQueueSubmit(g.c.q, 1, &info, fence), "swapD submit");
        });
        if (!swapD.run(srcD.i, srcD.v, demD.v, kW, kH)) throw std::runtime_error("swapD run failed");
        swapD.reset();
        auto outD = readback(g, srcD);
        vktest::delImg(g.c.dev, srcD);
        vktest::delImg(g.c.dev, demD);
        double lumaErrD = 0.0, chromaDirErr = 0.0;
        std::size_t clippedByChannel = 0;
        for (std::uint32_t y = 0; y < kH; ++y) {
            for (std::uint32_t x = 0; x < kW; ++x) {
                const std::size_t i = std::size_t(y) * kW + x;
                const float r = fromHalf(outD[i * 4]), gg = fromHalf(outD[i * 4 + 1]),
                            b = fromHalf(outD[i * 4 + 2]);
                if (r < 0.0f || gg < 0.0f || b < 0.0f) {
                    std::fprintf(stderr, "luma_demosaic_vulkan_test FAILED (negative dark channel)\n");
                    return 1;
                }
                const float yo = 0.299f * r + 0.587f * gg + 0.114f * b;
                lumaErrD += std::abs(yo - ydD[i]);
                // Chroma direction: (r - yo) / (b - yo) equals the source (r - ys) / (b - ys).
                const float cr = r - yo, cb = b - yo;
                if (std::fabs(cbD[i]) > 1e-5f) {
                    const double dirErr = std::abs(cr / cb - crD[i] / cbD[i]);
                    if (dirErr > chromaDirErr) chromaDirErr = dirErr;
                }
                // A per-channel clamp would zero R here while B stays positive.
                if (crD[i] + (ydD[i] - ysD[i]) < 0.0f && cr > 1e-7f && std::fabs(cr / cb - crD[i] / cbD[i]) > 1e-3f)
                    ++clippedByChannel;
            }
        }
        lumaErrD /= n;
        std::printf("dark luma_err=%.6f chroma_dir_err=%.6f per_channel_clip=%zu\n", lumaErrD, chromaDirErr,
                    clippedByChannel);
        if (lumaErrD > 2.0e-3 || chromaDirErr > 1e-2 || clippedByChannel != 0) {
            std::fprintf(stderr, "luma_demosaic_vulkan_test FAILED (dark chroma)\n");
            return 1;
        }
    }

    std::printf("luma_demosaic_vulkan_test ok\n");
    return 0;
}
