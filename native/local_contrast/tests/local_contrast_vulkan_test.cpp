// Host Vulkan validation for local_contrast: the guided-filter clarity against
// a CPU mirror of the same algorithm on synthetic edges/texture.
#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>

#include "local_contrast/LocalContrast.h"
#include "vk_test_common.hpp"

namespace {
using namespace rawr::local_contrast;

std::uint16_t toHalf(float f) {
    std::uint32_t x;
    std::memcpy(&x, &f, 4);
    const std::uint32_t sign = (x >> 16) & 0x8000u;
    int e = int((x >> 23) & 0xffu) - 127 + 15;
    std::uint32_t m = x & 0x7fffffu;
    if (e <= 0) return std::uint16_t(sign);
    if (e >= 31) return std::uint16_t(sign | 0x7c00u);
    return std::uint16_t(sign | (std::uint32_t(e) << 10) | ((m + 0x1000u) >> 13));
}

float luma(const float* rgb) { return 0.2126f * rgb[0] + 0.7152f * rgb[1] + 0.0722f * rgb[2]; }

// CPU mirror of lc_*.comp: self-guided filter at 1/4 res then detail combine.
std::vector<float> reference(const std::vector<float>& rgba, int w, int h, const Params& p) {
    const int f = 4;
    const int bw = std::max(1, (w + f - 1) / f), bh = std::max(1, (h + f - 1) / f);
    // base luma (I, I^2)
    std::vector<float> base(static_cast<std::size_t>(bw) * bh * 2, 0.0f);
    for (int by = 0; by < bh; ++by)
        for (int bx = 0; bx < bw; ++bx) {
            double s = 0, s2 = 0;
            int n = 0;
            for (int y = by * f; y < std::min(h, (by + 1) * f); ++y)
                for (int x = bx * f; x < std::min(w, (bx + 1) * f); ++x, ++n) {
                    const float I = std::max(luma(&rgba[(std::size_t(y) * w + x) * 4]), 0.0f);
                    s += I;
                    s2 += I * I;
                }
            n = std::max(n, 1);
            base[(std::size_t(by) * bw + bx) * 2] = float(s / n);
            base[(std::size_t(by) * bw + bx) * 2 + 1] = float(s2 / n);
        }
    const int blurR = std::clamp(int(std::lround(p.radius * bw)), 1, 128);
    const auto blur2 = [&](std::vector<float>& img, int radius, bool horiz, bool vert) {
        std::vector<float> out(img.size(), 0.0f);
        for (int y = 0; y < bh; ++y)
            for (int x = 0; x < bw; ++x) {
                double a = 0, b = 0;
                int n = 0;
                for (int i = -radius; i <= radius; ++i) {
                    const int sx = std::clamp(x + (horiz ? i : 0), 0, bw - 1);
                    const int sy = std::clamp(y + (vert ? i : 0), 0, bh - 1);
                    a += img[(std::size_t(sy) * bw + sx) * 2];
                    b += img[(std::size_t(sy) * bw + sx) * 2 + 1];
                    ++n;
                }
                out[(std::size_t(y) * bw + x) * 2] = float(a / n);
                out[(std::size_t(y) * bw + x) * 2 + 1] = float(b / n);
            }
        img = std::move(out);
    };
    blur2(base, blurR, true, false);
    blur2(base, blurR, false, true);
    // WGIF weight normalization C = mean(1/(var+e)) over the blurred base grid,
    // then gamma = (var+e)*C and the spatially varying eps^2/gamma.
    constexpr float kE = 1e-6f;
    double sumInv = 0.0;
    for (std::size_t i = 0; i < base.size(); i += 2) {
        const float meanI = base[i];
        const float var = std::max(base[i + 1] - meanI * meanI, 0.0f);
        sumInv += 1.0 / double(var + kE);
    }
    const float C = float(sumInv / double(base.size() / 2));
    // ab
    std::vector<float> coef(base.size());
    for (std::size_t i = 0; i < base.size(); i += 2) {
        const float meanI = base[i];
        const float var = std::max(base[i + 1] - meanI * meanI, 0.0f);
        const float gamma = std::max((var + kE) * C, 1e-6f);
        const float a = std::clamp(var / (var + 1e-8f + p.edges * p.edges / gamma), -5.0f, 5.0f);
        coef[i] = a;
        coef[i + 1] = meanI - a * meanI;
    }
    blur2(coef, blurR, true, false);
    blur2(coef, blurR, false, true);
    const auto sampleAB = [&](float u, float v, int c) {
        const float fx = u * bw - 0.5f, fy = v * bh - 0.5f;
        const int x0 = int(std::floor(fx)), y0 = int(std::floor(fy));
        const float tx = fx - x0, ty = fy - y0;
        const auto get = [&](int x, int y) {
            x = std::clamp(x, 0, bw - 1);
            y = std::clamp(y, 0, bh - 1);
            return coef[(std::size_t(y) * bw + x) * 2 + c];
        };
        return (get(x0, y0) * (1 - tx) + get(x0 + 1, y0) * tx) * (1 - ty) +
               (get(x0, y0 + 1) * (1 - tx) + get(x0 + 1, y0 + 1) * tx) * ty;
    };
    std::vector<float> out = rgba;
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            float* px = &out[(std::size_t(y) * w + x) * 4];
            const float l0 = luma(px);
            const float u = (x + 0.5f) / w, v = (y + 0.5f) / h;
            const float a = sampleAB(u, v, 0), b = sampleAB(u, v, 1);
            const float l1 = a * l0 + b;
            const float d = l0 - l1;
            const float lum = l1 + std::copysign(1.0f, d) * p.detail * std::max(0.0f, std::abs(d) - p.thrs);
            const float gain = std::clamp(lum / std::max(l0, 0.01f), 0.0f, 4.0f);
            for (int c = 0; c < 3; ++c) px[c] *= gain;
        }
    return out;
}
}  // namespace

int main() {
    // Parameter gating: detail 1 at thrs 0 is the identity (off).
    assert(!active(Params{0.02f, 0.03f, 1.0f, 0.0f}));
    assert(active(Params{0.02f, 0.03f, 2.0f, 0.0f}));
    assert(active(Params{0.02f, 0.03f, 0.5f, 0.0f}));
    assert(active(Params{0.02f, 0.03f, 1.0f, 0.001f}));   // thrs alone breaks identity
    assert(!validParams(Params{0.0f, 0.03f, 1.0f, 0.0f})); // radius out of range
    assert(!validParams(Params{0.02f, 0.03f, 99.0f, 0.0f}));

    auto c = vktest::ctx();
    const int w = 512, h = 384;
    // Left: smooth gradient; right: fine texture; an edge down the middle.
    std::vector<float> scene(std::size_t(w) * h * 4);
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            float v = 0.2f + 0.3f * x / w;
            if (x > w / 2) v = 0.55f;                       // step edge
            if (std::abs(x - w / 2) < 60)                    // fine texture band
                v *= 1.0f + 0.15f * std::sin(x * 0.8f) * std::sin(y * 0.6f);
            float* px = &scene[(std::size_t(y) * w + x) * 4];
            px[0] = v * 0.95f;
            px[1] = v;
            px[2] = v * 1.05f;
            px[3] = 1.0f;
        }
    std::vector<std::uint16_t> halfs(scene.size());
    std::vector<float> quantized(scene.size());
    for (std::size_t k = 0; k < scene.size(); ++k) {
        halfs[k] = toHalf(scene[k]);
        quantized[k] = vktest::halfToFloat(halfs[k]);
    }
    const VkDeviceSize bytes = halfs.size() * 2;
    auto staging = vktest::mkBuf(c.pd, c.dev, bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                 VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    void* mapped = nullptr;
    vktest::ck(vkMapMemory(c.dev, staging.m, 0, bytes, 0, &mapped), "map");
    std::memcpy(mapped, halfs.data(), bytes);
    auto image = vktest::mkImg(c.pd, c.dev, w, h, VK_FORMAT_R16G16B16A16_SFLOAT,
                               VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT);

    VkCommandPoolCreateInfo pi{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pi.queueFamilyIndex = c.qf;
    VkCommandPool pool;
    vktest::ck(vkCreateCommandPool(c.dev, &pi, nullptr, &pool), "pool");
    VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    ai.commandPool = pool;
    ai.commandBufferCount = 1;
    VkCommandBuffer cmd;
    vktest::ck(vkAllocateCommandBuffers(c.dev, &ai, &cmd), "cmd");

    Params params{};
    params.radius = 0.02f;
    params.edges = 0.03f;
    params.detail = 2.0f;  // vkdt detail: 1 = identity, 2 adds 100 % of the guided detail
    params.thrs = 0.0f;
    {
        LocalContrastProcessor processor({c.pd, c.dev, c.qf}, 1);
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        vkBeginCommandBuffer(cmd, &bi);
        VkImageMemoryBarrier toDst{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        toDst.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        toDst.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        toDst.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        toDst.srcQueueFamilyIndex = toDst.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        toDst.image = image.i;
        toDst.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0,
                             nullptr, 1, &toDst);
        VkBufferImageCopy copy{};
        copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        copy.imageExtent = {std::uint32_t(w), std::uint32_t(h), 1};
        vkCmdCopyBufferToImage(cmd, staging.b, image.i, VK_IMAGE_LAYOUT_GENERAL, 1, &copy);
        VkImageMemoryBarrier ready = toDst;
        ready.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        ready.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
        ready.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 0,
                             nullptr, 1, &ready);
        LocalContrastRecordInfo info{};
        info.commandBuffer = cmd;
        info.width = w;
        info.height = h;
        info.measure = {image.i, image.v};
        info.targets[0] = {image.i, image.v};
        info.targetCount = 1;
        info.params = params;
        LocalContrastRecordInfo bad = info;
        bad.params.detail = 1.0f;
        assert(!processor.record(bad));  // the identity records nothing
        bad = info;
        bad.params.radius = 0.0f;
        assert(!processor.record(bad));  // invalid
        assert(processor.record(info));
        vkCmdCopyImageToBuffer(cmd, image.i, VK_IMAGE_LAYOUT_GENERAL, staging.b, 1, &copy);
        vkEndCommandBuffer(cmd);
        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        si.commandBufferCount = 1;
        si.pCommandBuffers = &cmd;
        vktest::ck(vkQueueSubmit(c.q, 1, &si, VK_NULL_HANDLE), "submit");
        vktest::ck(vkQueueWaitIdle(c.q), "wait");
    }
    std::vector<std::uint16_t> outHalf(halfs.size());
    std::memcpy(outHalf.data(), mapped, bytes);
    const auto expected = reference(quantized, w, h, params);
    double maxErr = 0, sumErr = 0;
    double inLuma = 0, outLuma = 0, changed = 0, meanAbsDelta = 0;
    for (std::size_t k = 0; k < scene.size(); k += 4) {
        for (int ch = 0; ch < 3; ++ch) {
            const float gpu = vktest::halfToFloat(outHalf[k + ch]);
            const double err = std::abs(gpu - expected[k + ch]);
            maxErr = std::max(maxErr, err);
            sumErr += err;
        }
        const float o[3] = {vktest::halfToFloat(outHalf[k]), vktest::halfToFloat(outHalf[k + 1]),
                            vktest::halfToFloat(outHalf[k + 2])};
        inLuma += luma(&quantized[k]);
        outLuma += luma(o);
        const double d = std::abs(luma(o) - luma(&quantized[k]));
        meanAbsDelta += d;
        if (d > 1e-4) changed += 1.0;
    }
    const double pixels = double(w) * h;
    std::printf("local_contrast: max abs err vs CPU %.5f mean %.5f, luma in/out %.4f/%.4f, changed %.1f%% mean|d| %.5f\n",
                maxErr, sumErr / (double(scene.size()) / 4 * 3), inLuma / pixels, outLuma / pixels,
                100.0 * changed / pixels, meanAbsDelta / pixels);
    std::fflush(stdout);
    // fp16 storage of the intermediate guided-filter buffers + hardware
    // bilinear: the CPU mirror holds them in fp32, so allow a small tail.
    assert(maxErr < 0.05);
    assert(sumErr / (double(scene.size()) / 4 * 3) < 0.002);
    assert(changed > 0.05 * pixels);  // the detail combine actually moves pixels
    assert(meanAbsDelta / pixels > 1e-4);
    vkDestroyCommandPool(c.dev, pool, nullptr);
    vktest::delImg(c.dev, image);
    vktest::delBuf(c.dev, staging);
    vktest::delCtx(c);
    std::puts("local_contrast_vulkan_test OK");
    return 0;
}
