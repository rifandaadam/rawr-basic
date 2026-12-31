// Rexture rx_even band-0 luma target (rx_even.comp, lumaBand0Target push constant), the steps as
// RextureRecorder::recordGrainPass runs them, on a synthetic 512 x 256 grey scene:
//  - x < 256: flat grey with white per-pixel noise at m = 0.09 (an 11-frame merge): rx_even's default luma target
//    (TARGET 0.25 > m) leaves the band alone, the band-0 target 0.03 evens it down by about sqrt(0.03 / 0.09) = 0.577;
//  - x >= 256: a 6 px sinusoid well above the noise: its amplitude must stay (S >> n);
// Expected also: the gain is a smoothed scalar per Laplacian coefficient, so no 2 x 2 block structure appears
// (within-2x2 vs across-2x2 neighbour difference ratio stays ~1), and the colour channels are untouched
// (the target only replaces the luma target; colour keeps TARGET_C, so the colour output must be bit-identical
// between target 0 and target 0.03).
#include <rawr/raw_gpu_pipeline/VulkanExecutor.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <vector>

#include "vk_test_common.hpp"
namespace {
struct Gpu {
    vktest::Ctx c = vktest::ctx();
    VkCommandPool pool{};
    VkCommandBuffer cmd{};
    VkFence fence{};
    Gpu() {
        VkCommandPoolCreateInfo pi{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        pi.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        pi.queueFamilyIndex = c.qf;
        vktest::ck(vkCreateCommandPool(c.dev, &pi, nullptr, &pool), "pool");
        VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        ai.commandPool = pool;
        ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        ai.commandBufferCount = 1;
        vktest::ck(vkAllocateCommandBuffers(c.dev, &ai, &cmd), "cmd");
        VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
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
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        vktest::ck(vkBeginCommandBuffer(cmd, &bi), "begin");
        record(cmd);
        vktest::ck(vkEndCommandBuffer(cmd), "end");
        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        si.commandBufferCount = 1;
        si.pCommandBuffers = &cmd;
        vktest::ck(vkResetFences(c.dev, 1, &fence), "reset fence");
        vktest::ck(vkQueueSubmit(c.q, 1, &si, fence), "submit");
        vktest::ck(vkWaitForFences(c.dev, 1, &fence, VK_TRUE, UINT64_MAX), "wait");
    }
};

void barrier(VkCommandBuffer cmd, VkImage image, VkImageLayout from, VkImageLayout to) {
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    b.oldLayout = from;
    b.newLayout = to;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = image;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0,
                         nullptr, 1, &b);
}

// IEEE half <-> float (round to nearest; finite inputs only).
uint16_t toHalf(float f) {
    uint32_t b;
    std::memcpy(&b, &f, 4);
    const uint32_t sign = (b >> 16) & 0x8000u;
    const int exp = int((b >> 23) & 0xffu) - 127 + 15;
    if (exp <= 0) return uint16_t(sign);
    if (exp >= 31) return uint16_t(sign | 0x7bffu);
    uint32_t h = sign | (uint32_t(exp) << 10) | ((b >> 13) & 0x3ffu);
    if (b & 0x1000u) ++h;
    return uint16_t(h);
}
float fromHalf(uint16_t h) {
    const uint32_t sign = uint32_t(h & 0x8000u) << 16;
    const int exp = (h >> 10) & 0x1f;
    const uint32_t man = h & 0x3ffu;
    uint32_t b = sign;
    if (exp == 31) b |= 0x7f800000u | man << 13;
    else if (exp != 0) b |= uint32_t(exp - 15 + 127) << 23 | man << 13;
    float f;
    std::memcpy(&f, &b, 4);
    return f;
}

constexpr uint32_t W = 512, H = 256;
constexpr float kAlpha = 1e-3f, kLevel = 0.2f, kMerged = 0.09f;
constexpr float kBand0 = 0.03f;
struct Pc {
    int32_t op, level, w, h;
    float alpha, beta;
    int32_t rrow;
    int32_t ox[7];
    float wbR, wbB;
    float lumaBand0Target;
};
static_assert(sizeof(Pc) == 68, "Pc must match rx_even's push block");
bool textured(uint32_t x) { return x >= 256; }
float truthAt(uint32_t x, uint32_t y) {
    return textured(x) ? kLevel + 0.05f * std::sin(6.2831853f * float(x) / 6.0f) * std::sin(6.2831853f * float(y) / 9.0f)
                       : kLevel;
}

// One run of the full rx_even step sequence; returns the linear_output RGBA16F after it.
std::vector<uint16_t> runEven(Gpu& gpu, float target, const std::vector<uint16_t>& img, const std::vector<float>& m,
                              float wbR, float wbB) {
    using namespace rawr::raw_gpu_pipeline;
    auto& c = gpu.c;
    const uint32_t mw = W / 4, mh = H / 4, rw = (W + 7) / 8, rh = (H + 7) / 8;
    const auto usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    auto outI = vktest::mkImg(c.pd, c.dev, W, H, VK_FORMAT_R16G16B16A16_SFLOAT, usage);
    auto atlas = vktest::mkImg(c.pd, c.dev, W, H, VK_FORMAT_R16G16B16A16_SFLOAT, usage);
    auto gain = vktest::mkImg(c.pd, c.dev, W, H, VK_FORMAT_R16G16B16A16_SFLOAT, usage);
    auto mI = vktest::mkImg(c.pd, c.dev, mw, mh, VK_FORMAT_R32_SFLOAT, usage);
    auto refA = vktest::mkImg(c.pd, c.dev, rw, rh, VK_FORMAT_R16_SFLOAT, usage);
    auto refB = vktest::mkImg(c.pd, c.dev, rw, rh, VK_FORMAT_R16_SFLOAT, usage);
    const VkDeviceSize imgB = VkDeviceSize(W) * H * 8, mB = VkDeviceSize(mw) * mh * 4;
    const auto host = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    auto up = vktest::mkBuf(c.pd, c.dev, imgB + mB, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, host);
    auto down = vktest::mkBuf(c.pd, c.dev, imgB, VK_BUFFER_USAGE_TRANSFER_DST_BIT, host);
    void* mapped = nullptr;
    vktest::ck(vkMapMemory(c.dev, up.m, 0, VK_WHOLE_SIZE, 0, &mapped), "map up");
    std::memcpy(mapped, img.data(), imgB);
    std::memcpy(static_cast<char*>(mapped) + imgB, m.data(), mB);
    vkUnmapMemory(c.dev, up.m);
    VulkanExecutor exec;
    exec.initialize(c.dev, false);
    exec.beginBatch();
    const auto all = {&outI, &atlas, &gain, &mI, &refA, &refB};
    const auto size = [](int32_t l) {
        return std::pair<uint32_t, uint32_t>{(W + (1u << l) - 1) >> l, (H + (1u << l) - 1) >> l};
    };
    gpu.oneShot([&](VkCommandBuffer cmd) {
        for (auto* im : all) barrier(cmd, im->i, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
        VkBufferImageCopy cp{};
        cp.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        cp.imageExtent = {W, H, 1};
        vkCmdCopyBufferToImage(cmd, up.b, outI.i, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &cp);
        cp.bufferOffset = imgB;
        cp.imageExtent = {mw, mh, 1};
        vkCmdCopyBufferToImage(cmd, up.b, mI.i, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &cp);
        for (auto* im : all) barrier(cmd, im->i, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL);
        const auto ib = [](uint32_t b, const vktest::Img& i) { return ImageBinding{b, i.v, VK_IMAGE_LAYOUT_GENERAL}; };
        const DispatchBindings bind{{ib(0, outI), ib(1, atlas), ib(2, gain), ib(3, mI), ib(4, refA), ib(5, refB)}, {}};
        Pc p{0, 0, int32_t(W), int32_t(H), kAlpha, 0.0f, int32_t(size(1).second), {}, wbR, wbB, target};
        for (int32_t l = 1, x = 0; l <= 6; ++l) {
            p.ox[l] = x;
            x += int32_t(size(l).first);
        }
        const auto run = [&](int32_t op, int32_t level, uint32_t gx, uint32_t gy) {
            p.op = op;
            p.level = level;
            exec.record(cmd, ShaderId::RxEven, bind, &p, sizeof(p), gx, gy);
            for (auto* im : all) barrier(cmd, im->i, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL);
        };
        const auto g16 = [](uint32_t v) { return (v + 15) / 16; };
        for (int32_t op = 0; op <= 4; ++op) run(op, 0, g16(rw), g16(rh));
        for (int32_t l = 1; l <= 6; ++l) run(5, l, g16(size(l).first), (size(l).second + 7) / 8);
        for (int32_t l = 0; l <= 5; ++l) run(6, l, g16(size(l + 1).first), g16(size(l + 1).second));
        for (int32_t l = 5; l >= 0; --l) run(7, l, g16(size(l).first), g16(size(l).second));
        barrier(cmd, outI.i, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        VkBufferImageCopy dp{};
        dp.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        dp.imageExtent = {W, H, 1};
        vkCmdCopyImageToBuffer(cmd, outI.i, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, down.b, 1, &dp);
    });
    std::vector<uint16_t> res(size_t(W) * H * 4);
    vktest::ck(vkMapMemory(c.dev, down.m, 0, VK_WHOLE_SIZE, 0, &mapped), "map down");
    std::memcpy(res.data(), mapped, imgB);
    vkUnmapMemory(c.dev, down.m);
    exec.reset();
    vktest::delBuf(c.dev, up);
    vktest::delBuf(c.dev, down);
    for (auto* im : all) vktest::delImg(c.dev, *im);
    return res;
}
}  // namespace

int main() {
    try {
        Gpu gpu;
        const float gk[3] = {1.13f, 1.0f, 2.78f};   // warm light: survives only if white-balanced luma/colour stay apart
        uint64_t rng = 0x2545f4914f6cdd1dull;
        const auto gauss = [&rng]() {
            const auto u = [&rng]() {
                rng = rng * 6364136223846793005ull + 1442695040888963407ull;
                return (float((rng >> 40) & 0xffffffull) + 0.5f) / 16777216.0f;
            };
            const float a = u(), b = u();
            return std::sqrt(-2.0f * std::log(a)) * std::cos(6.2831853f * b);
        };
        const uint32_t mw = W / 4, mh = H / 4;
        std::vector<uint16_t> img(size_t(W) * H * 4);
        std::vector<float> m(size_t(mw) * mh, kMerged);
        for (uint32_t y = 0; y < H; ++y)
            for (uint32_t x = 0; x < W; ++x) {
                const size_t i = size_t(y) * W + x;
                const float t = truthAt(x, y);
                for (int k = 0; k < 3; ++k) {
                    const float raw = t / gk[k];
                    img[i * 4 + size_t(k)] = toHalf(raw + std::sqrt(kAlpha * raw * kMerged) * gauss());
                }
                img[i * 4 + 3] = toHalf(1.0f);
            }
        const auto base = runEven(gpu, 0.0f, img, m, gk[0], gk[2]);   // target 0 = rx_even default (TARGET 0.25)
        const auto def = runEven(gpu, 0.25f, img, m, gk[0], gk[2]);
        const auto even = runEven(gpu, kBand0, img, m, gk[0], gk[2]);
        // target 0 vs the default 0.25: identical (off path).
        for (size_t i = 0; i < base.size(); ++i)
            if (base[i] != def[i]) throw std::runtime_error("target 0 differs from the default target");

        const auto wb = [&](const std::vector<uint16_t>& v, size_t i, int k) { return fromHalf(v[i * 4 + size_t(k)]) * gk[k]; };
        const auto luma = [&](const std::vector<uint16_t>& v, size_t i) {
            return 0.299f * wb(v, i, 0) + 0.587f * wb(v, i, 1) + 0.114f * wb(v, i, 2);
        };
        double lin = 0, lout = 0, texIn = 0, texOut = 0, nIn = 0, nTex = 0, nout = 0;
        double withinIn = 0, acrossIn = 0, withinOut = 0, acrossOut = 0;
        double colDiff = 0, colIn = 0, colOut = 0;
        for (uint32_t y = 2; y < H - 2; ++y)
            for (uint32_t x = 4; x < W - 4; ++x) {
                const size_t i = size_t(y) * W + x;
                if (x >= 8 && x < 248) {
                    lin += (luma(img, i) - kLevel) * (luma(img, i) - kLevel);
                    lout += (luma(base, i) - kLevel) * (luma(base, i) - kLevel);
                    nout += (luma(even, i) - kLevel) * (luma(even, i) - kLevel);
                    nIn += 1;
                    // block structure of the evened output: within a 2x2 block (x even -> x+1) vs across (x odd -> x+1)
                    const double d = luma(even, i) - kLevel, e = luma(base, i) - kLevel;
                    if ((x & 1u) == 0u) {
                        withinIn += std::fabs(luma(img, i) - luma(img, i + 1));
                        withinOut += std::fabs(luma(even, i) - luma(even, i + 1));
                    } else {
                        acrossIn += std::fabs(luma(img, i) - luma(img, i + 1));
                        acrossOut += std::fabs(luma(even, i) - luma(even, i + 1));
                    }
                    (void)d;
                    (void)e;
                    const double ci = 0.5 * (wb(img, i, 0) - wb(img, i, 1) + wb(img, i, 2) - wb(img, i, 1));
                    colIn += ci * ci;
                    const double co = 0.5 * (wb(even, i, 0) - wb(even, i, 1) + wb(even, i, 2) - wb(even, i, 1));
                    const double cb = 0.5 * (wb(base, i, 0) - wb(base, i, 1) + wb(base, i, 2) - wb(base, i, 1));
                    colOut += co * co;
                    colDiff = std::max(colDiff, std::fabs(co - cb));   // colour vs the target-0 output
                }
                if (x >= 300 && x < 468 && y >= 16 && y < H - 16) {
                    const float s = truthAt(x, y) - kLevel;
                    texIn += (luma(img, i) - kLevel) * s;
                    texOut += (luma(even, i) - kLevel) * s;
                    nTex += double(s) * s;
                }
            }
        const double lumaIn = std::sqrt(lin / nIn), lumaBase = std::sqrt(lout / nIn), lumaEven = std::sqrt(nout / nIn);
        const double ampIn = texIn / nTex, ampOut = texOut / nTex;
        const double ratioIn = (withinIn / nIn) / (acrossIn / nIn), ratioOut = (withinOut / nIn) / (acrossOut / nIn);
        std::printf("luma_band0: flat luma rms in %.5f, target 0 %.5f, target %.2f %.5f (ratio %.3f) | "
                    "texture amp %.4f -> %.4f | within/across diff ratio %.3f -> %.3f | max colour diff vs target 0 %.2e\n",
                    lumaIn, lumaBase, kBand0, lumaEven, lumaEven / lumaBase, ampIn, ampOut, ratioIn, ratioOut, colDiff);
        // noise-only band evened by about sqrt(T / m): the band 0 is the dominant part of the residual for white noise
        if (!(lumaEven < 0.85 * lumaBase)) throw std::runtime_error("band-0 luma grain is not lowered");
        if (!(lumaEven > 0.35 * lumaBase)) throw std::runtime_error("band-0 luma grain lowered too far");
        if (!(ampOut > 0.9 * ampIn)) throw std::runtime_error("texture amplitude lost");
        // no 2x2 block structure: the within/across ratio must stay as it was (a 2x2 box blend gave 0.68)
        if (!(ratioOut > 0.9 * ratioIn)) throw std::runtime_error("2x2 block structure introduced");
        // colour untouched by the luma target: the output store is fp16, so an unchanged R' - G' can move by a rounding
        // step (~2e-4 at 0.2) when G' itself changes; anything larger would mean the colour band followed the luma band.
        if (!(colOut > 0.0)) throw std::runtime_error("colour check degenerate");
        if (!(colDiff < 5e-4)) throw std::runtime_error("colour changed by the luma band-0 target (tint)");
        (void)colIn;
        std::puts("rexture_luma_band0_vulkan_test passed");
        return 0;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "FAIL: %s\n", e.what());
        return 1;
    }
}
