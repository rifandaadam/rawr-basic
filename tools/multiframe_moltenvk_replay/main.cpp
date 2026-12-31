#include <rawr/raw_gpu_pipeline/AndroidBurstCoordinator.h>
#include <rawr/raw_gpu_pipeline/ReplayMetadata.h>
#include <rawr/raw_gpu_pipeline/RextureRecorder.h>
#include <rawr/raw_ingress/BayerBinner.h>
#include <rawr/raw_multiframe_output/MultiframeOutputAdapter.h>
#include <rawr/vk/OwnedImage.h>
#include <rawr/zsl_codec/ZslDecoder.h>
#include <rawr/zsl_container/ZslContainer.h>
#include <raw_hotpx/HotPixel.h>
#include <raw_sharpness/raw_sharpness_types.hpp>
#include <tinydng.h>

#include "capture/ReducedRawMetadata.h"
#include "capture/multiframe/MergeExposure.h"
#include "capture/multiframe/chroma_transfer/ChromaTransferGpu.h"
#include "capture/multiframe/luma_denoise/LumaDenoiseGpu.h"
#include "capture/multiframe/luma_demosaic/LumaDemosaicGpu.h"
#include "amaze/Amaze.hpp"
#include "raw_demosaic/EmbeddedShaders.hpp"
#include "color/ColorCalibration.h"
#include "color/ColorMath.h"
#include "color/WhiteBalance.h"
#include "geometry/CfaPattern.h"
#include "renderer/DngSource.h"
#include "vk_test_common.hpp"
#include "RextureStageObserver.h"
#include "StageDump.h"
#include "SyntheticBurst.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <map>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
using Clock = std::chrono::steady_clock;

struct Commands {
    VkDevice device{};
    VkCommandPool pool{};
    VkCommandBuffer command{};
    VkFence fence{};
    explicit Commands(const vktest::Ctx& c) : device(c.dev) {
        VkCommandPoolCreateInfo pi{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        pi.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        pi.queueFamilyIndex = c.qf;
        vktest::ck(vkCreateCommandPool(device, &pi, nullptr, &pool), "command pool");
        VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        ai.commandPool = pool;
        ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        ai.commandBufferCount = 1;
        vktest::ck(vkAllocateCommandBuffers(device, &ai, &command), "command buffer");
        VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        vktest::ck(vkCreateFence(device, &fi, nullptr, &fence), "fence");
    }
    ~Commands() {
        reset();
    }
    void reset() {
        if (fence) vkDestroyFence(device, fence, nullptr);
        if (pool) vkDestroyCommandPool(device, pool, nullptr);
        fence = VK_NULL_HANDLE;
        command = VK_NULL_HANDLE;
        pool = VK_NULL_HANDLE;
        device = VK_NULL_HANDLE;
    }
    template <typename F> void submit(VkQueue queue, F&& record) {
        vktest::ck(vkResetCommandBuffer(command, 0), "reset command");
        VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        vktest::ck(vkBeginCommandBuffer(command, &bi), "begin command");
        record(command);
        vktest::ck(vkEndCommandBuffer(command), "end command");
        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        si.commandBufferCount = 1;
        si.pCommandBuffers = &command;
        vktest::ck(vkResetFences(device, 1, &fence), "reset fence");
        vktest::ck(vkQueueSubmit(queue, 1, &si, fence), "queue submit");
        vktest::ck(vkWaitForFences(device, 1, &fence, VK_TRUE, UINT64_MAX), "fence wait");
    }
};

std::string tsv(const std::string& metadata, const std::string& key) {
    const std::string prefix = key + "\t";
    const auto at = metadata.find(prefix);
    if (at == std::string::npos || (at != 0 && metadata[at - 1] != '\n')) return {};
    const auto begin = at + prefix.size();
    const auto end = metadata.find('\n', begin);
    return metadata.substr(begin, end == std::string::npos ? end : end - begin);
}

std::array<float, 4> floats4(const std::string& text, std::array<float, 4> fallback) {
    std::istringstream in(text);
    char comma{};
    for (float& value : fallback) {
        if (!(in >> value)) return fallback;
        in >> comma;
    }
    return fallback;
}

rawrcam::metadata::Matrix3x3 matrix3(const std::string& text) {
    rawrcam::metadata::Matrix3x3 out{};
    std::istringstream in(text);
    int valid = 0;
    char comma{};
    if (!(in >> valid)) return out;
    in >> comma;
    for (float& value : out.rowMajor) {
        if (!(in >> value)) return {};
        in >> comma;
    }
    out.valid = valid != 0;
    return out;
}

rawrcam::metadata::FrameMetadataSnapshot frameMetadata(const std::string& metadata) {
    rawrcam::metadata::FrameMetadataSnapshot out{};
    out.blackLevelPhysicalRggb = floats4(tsv(metadata, "blackLevelPhysicalRggb"), {64, 64, 64, 64});
    out.colorCorrectionGainsRggb = floats4(tsv(metadata, "colorCorrectionGainsRggb"), {1, 1, 1, 1});
    const auto white = tsv(metadata, "effectiveWhiteLevel");
    out.effectiveWhiteLevel = white.empty() ? 1023.f : std::stof(white);
    // Per-frame exposure (every merge scales companions to the reference exposure).
    const auto exposureNs = tsv(metadata, "exposureTimeNs");
    if (!exposureNs.empty()) out.exposureTimeNs = std::stoll(exposureNs);
    const auto sensitivity = tsv(metadata, "sensitivity");
    if (!sensitivity.empty()) out.sensitivity = std::stoi(sensitivity);
    const auto neutral = tsv(metadata, "neutralColorPoint");
    if (!neutral.empty()) {
        std::istringstream in(neutral);
        int valid = 0;
        char comma{};
        in >> valid >> comma >> out.neutralColorPoint[0] >> comma >> out.neutralColorPoint[1] >> comma >>
            out.neutralColorPoint[2];
        out.hasNeutralColorPoint = valid != 0;
    }
    out.colorCorrectionTransform = matrix3(tsv(metadata, "colorCorrectionTransform"));
    {
        std::istringstream noise(tsv(metadata, "sensorNoiseProfile"));
        for (double v; noise >> v;) out.sensorNoiseProfile.push_back(v);
        std::istringstream hot(tsv(metadata, "hotPixelMap"));
        for (std::int32_t v; hot >> v;) out.hotPixelMap.push_back(v);
    }
    auto camera = std::make_shared<rawrcam::metadata::CameraContextMetadata>();
    const auto illuminant1 = tsv(metadata, "referenceIlluminant1");
    const auto illuminant2 = tsv(metadata, "referenceIlluminant2");
    camera->color.referenceIlluminant1 = illuminant1.empty() ? -1 : std::stoi(illuminant1);
    camera->color.referenceIlluminant2 = illuminant2.empty() ? -1 : std::stoi(illuminant2);
    camera->color.colorTransform1 = matrix3(tsv(metadata, "colorTransform1"));
    camera->color.colorTransform2 = matrix3(tsv(metadata, "colorTransform2"));
    camera->color.calibrationTransform1 = matrix3(tsv(metadata, "calibrationTransform1"));
    camera->color.calibrationTransform2 = matrix3(tsv(metadata, "calibrationTransform2"));
    camera->color.forwardMatrix1 = matrix3(tsv(metadata, "forwardMatrix1"));
    camera->color.forwardMatrix2 = matrix3(tsv(metadata, "forwardMatrix2"));
    out.cameraContext = std::move(camera);
    return out;
}

rawr::raw_gpu_pipeline::MultiframeFrameParameters parameters(
    const rawrcam::metadata::FrameMetadataSnapshot& metadata) {
    rawr::raw_gpu_pipeline::MultiframeFrameParameters out{};
    out.normalization.blackByPhase = metadata.blackLevelPhysicalRggb;
    out.normalization.whiteLevel = metadata.effectiveWhiteLevel;
    const auto& gains = metadata.colorCorrectionGainsRggb;
    out.whiteBalance = {gains[0], .5f * (gains[1] + gains[2]), gains[3]};
    return out;
}

std::uint16_t floatToHalf(float value) {
    std::uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    const std::uint32_t sign = (bits >> 16u) & 0x8000u;
    const int exponent = static_cast<int>((bits >> 23u) & 0xffu) - 112;
    const std::uint32_t mantissa = bits & 0x7fffffu;
    if (exponent <= 0) {
        if (exponent < -10) return static_cast<std::uint16_t>(sign);
        const std::uint32_t m = (mantissa | 0x800000u) >> static_cast<std::uint32_t>(1 - exponent);
        return static_cast<std::uint16_t>(sign | (m >> 13u));
    }
    if (exponent >= 31) return static_cast<std::uint16_t>(sign | 0x7bffu);
    return static_cast<std::uint16_t>(sign | (static_cast<std::uint32_t>(exponent) << 10u) | (mantissa >> 13u));
}

void writeOfflineInput(const std::filesystem::path& outputDir, const std::string& inputPath,
                       std::uint32_t cfa, std::uint32_t width, std::uint32_t height,
                       const rawrcam::metadata::FrameMetadataSnapshot& metadata, const void* rgba16f,
                       const std::string& suffix) {
    std::filesystem::create_directories(outputDir);
    std::string stem = std::filesystem::path(inputPath).stem().string();
    if (!suffix.empty()) stem += "." + suffix;
    const auto taggedPath = outputDir / (stem + ".tagged.rgba16f");
    const auto configPath = outputDir / (stem + ".txt");
    const auto* pixels = static_cast<const std::uint16_t*>(rgba16f);
    std::ofstream tagged(taggedPath, std::ios::binary | std::ios::trunc);
    if (!tagged) throw std::runtime_error("cannot write " + taggedPath.string());
    const auto sample = [&](std::uint32_t x, std::uint32_t y, std::uint32_t channel) {
        const std::uint16_t bits = pixels[(static_cast<std::size_t>(y) * width + x) * 4u + channel];
        const float value = vktest::halfToFloat(bits);
        std::uint16_t magnitude = bits & 0x7fffu;
        if (!std::isfinite(value) || value <= 0.f) magnitude = 0u;
        else if (value >= 1.f) magnitude = 0x3c00u;
        if (value >= .995f) magnitude |= 0x8000u;
        return magnitude;
    };
    for (std::uint32_t y = 0; y < height; y += 2u) {
        for (std::uint32_t x = 0; x < width; x += 2u) {
            std::array<std::array<std::uint32_t, 2>, 4> q{};
            if (cfa == 0u) q = {{{x, y}, {x + 1u, y}, {x, y + 1u}, {x + 1u, y + 1u}}};
            else if (cfa == 1u) q = {{{x + 1u, y}, {x, y}, {x + 1u, y + 1u}, {x, y + 1u}}};
            else if (cfa == 2u) q = {{{x, y + 1u}, {x + 1u, y + 1u}, {x, y}, {x + 1u, y}}};
            else q = {{{x + 1u, y + 1u}, {x, y + 1u}, {x + 1u, y}, {x, y}}};
            const std::array<std::uint16_t, 4> cell{{sample(q[0][0], q[0][1], 0u),
                                                      sample(q[1][0], q[1][1], 1u),
                                                      sample(q[2][0], q[2][1], 1u),
                                                      sample(q[3][0], q[3][1], 2u)}};
            tagged.write(reinterpret_cast<const char*>(cell.data()), sizeof(cell));
        }
    }
    tagged.close();
    const auto color = rawrcam::color::deriveFrameColorTransform(metadata, rawrcam::color::PreviewColorMode::Auto);
    const auto working = rawrcam::color::math::multiply(rawrcam::color::math::kLinearSrgbToAcesAp1,
                                                        color.cameraToLinearSrgbRowMajor);
    const auto columnMajor = rawrcam::color::math::toColumnMajor(working);
    const auto& gains = color.baselineWbRggb;
    std::ofstream config(configPath, std::ios::trunc);
    if (!config) throw std::runtime_error("cannot write " + configPath.string());
    config << "source=" << inputPath << '\n'
           << "width=" << width << "\nheight=" << height << "\ncfa=" << cfa << '\n'
           << "fccSteps=2\ndualAutoContrast=1\ndualContrastPercent=20\nexposureEV=0\n"
           << "wbRgb=" << gains[0] << ',' << .5f * (gains[1] + gains[2]) << ',' << gains[3] << '\n'
           << "cameraToWorkingColumnMajor=";
    for (std::size_t i = 0; i < columnMajor.size(); ++i) config << (i ? "," : "") << columnMajor[i];
    config << '\n';
    std::cout << "OFFLINE_INPUT tagged=" << taggedPath << " config=" << configPath
              << " color_source=" << color.source << '\n';
}

// Packs a decoded base RAW16 mosaic (full-res R16_UINT) into the same tagged
// half-res RGBA16F + txt layout as merged output, so the offline demosaic +
// tonemap renders base and merged through the identical path. Normalization
// mirrors raw_normalize.comp: (raw - blackByPhase) / max(1, white - black).
void writeBaseOfflineInput(const std::filesystem::path& outputDir, const std::string& inputPath,
                           std::uint32_t cfa, std::uint32_t width, std::uint32_t height,
                           const rawrcam::metadata::FrameMetadataSnapshot& metadata,
                           const std::uint16_t* raw16, const std::string& stemSuffix = "base",
                           const std::string& sourceTag = ":base") {
    std::filesystem::create_directories(outputDir);
    const std::string stem = std::filesystem::path(inputPath).stem().string() + "." + stemSuffix;
    const auto taggedPath = outputDir / (stem + ".tagged.rgba16f");
    const auto configPath = outputDir / (stem + ".txt");
    const float white = metadata.effectiveWhiteLevel;
    const auto& black = metadata.blackLevelPhysicalRggb;
    std::ofstream tagged(taggedPath, std::ios::binary | std::ios::trunc);
    if (!tagged) throw std::runtime_error("cannot write " + taggedPath.string());
    const auto norm = [&](std::uint32_t x, std::uint32_t y) {
        const std::uint32_t phase = (y & 1u) * 2u + (x & 1u);
        // Bundle CFA is RGGB-ordered phases; remap for non-RGGB like the merge sampler.
        std::uint32_t phaseForCfa = phase;
        if (cfa == 1u) phaseForCfa = (phase == 0u ? 1u : (phase == 1u ? 0u : (phase == 2u ? 3u : 2u)));
        else if (cfa == 2u) phaseForCfa = (phase == 0u ? 2u : (phase == 1u ? 3u : (phase == 2u ? 0u : 1u)));
        else if (cfa == 3u) phaseForCfa = 3u - phase;
        const float b = black[phaseForCfa];
        const float den = std::max(1.f, white - b);
        const float raw = static_cast<float>(raw16[static_cast<std::size_t>(y) * width + x]);
        float v = (raw - b) / den;
        if (!std::isfinite(v) || v <= 0.f) v = 0.f;
        if (v > 1.f) v = 1.f;
        std::uint16_t mag = floatToHalf(v);
        // Match merged-path tagging: magnitude cleared for <=0, sign bit = near-clip flag.
        if (v <= 0.f) mag = 0u;
        else mag &= 0x7fffu;
        if (v >= .995f) mag |= 0x8000u;
        return mag;
    };
    for (std::uint32_t y = 0; y < height; y += 2u) {
        for (std::uint32_t x = 0; x < width; x += 2u) {
            std::array<std::array<std::uint32_t, 2>, 4> q{};
            if (cfa == 0u) q = {{{x, y}, {x + 1u, y}, {x, y + 1u}, {x + 1u, y + 1u}}};
            else if (cfa == 1u) q = {{{x + 1u, y}, {x, y}, {x + 1u, y + 1u}, {x, y + 1u}}};
            else if (cfa == 2u) q = {{{x, y + 1u}, {x + 1u, y + 1u}, {x, y}, {x + 1u, y}}};
            else q = {{{x + 1u, y + 1u}, {x, y + 1u}, {x + 1u, y}, {x, y}}};
            const std::array<std::uint16_t, 4> cell{
                {norm(q[0][0], q[0][1]), norm(q[1][0], q[1][1]), norm(q[2][0], q[2][1]), norm(q[3][0], q[3][1])}};
            tagged.write(reinterpret_cast<const char*>(cell.data()), sizeof(cell));
        }
    }
    tagged.close();
    const auto color = rawrcam::color::deriveFrameColorTransform(metadata, rawrcam::color::PreviewColorMode::Auto);
    const auto working = rawrcam::color::math::multiply(rawrcam::color::math::kLinearSrgbToAcesAp1,
                                                        color.cameraToLinearSrgbRowMajor);
    const auto columnMajor = rawrcam::color::math::toColumnMajor(working);
    const auto& gains = color.baselineWbRggb;
    std::ofstream config(configPath, std::ios::trunc);
    if (!config) throw std::runtime_error("cannot write " + configPath.string());
    config << "source=" << inputPath << sourceTag << '\n'
           << "width=" << width << "\nheight=" << height << "\ncfa=" << cfa << '\n'
            << "fccSteps=2\ndualAutoContrast=1\ndualContrastPercent=20\nexposureEV=0\n"
           << "wbRgb=" << gains[0] << ',' << .5f * (gains[1] + gains[2]) << ',' << gains[3] << '\n'
           << "cameraToWorkingColumnMajor=";
    for (std::size_t i = 0; i < columnMajor.size(); ++i) config << (i ? "," : "") << columnMajor[i];
    config << '\n';
    std::cout << "OFFLINE_INPUT tagged=" << taggedPath << " config=" << configPath
              << " color_source=" << color.source << " kind=" << stemSuffix << '\n';
}

void imageBarrier(VkCommandBuffer command, VkImage image, VkImageLayout oldLayout, VkImageLayout newLayout,
                  VkAccessFlags srcAccess, VkAccessFlags dstAccess, VkPipelineStageFlags srcStage,
                  VkPipelineStageFlags dstStage) {
    VkImageMemoryBarrier barrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    barrier.srcAccessMask = srcAccess;
    barrier.dstAccessMask = dstAccess;
    barrier.oldLayout = oldLayout;
    barrier.newLayout = newLayout;
    barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.image = image;
    barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdPipelineBarrier(command, srcStage, dstStage, 0, 0, nullptr, 0, nullptr, 1, &barrier);
}

// Write one decoded RAW16 frame as a minimal standalone DNG (no opcodes /
// lens shading) so external burst tools (e.g. hdr-plus-swift) can consume
// RZSL bursts. Tags come from the frame's own RZSL metadata.
void writeFrameDng(const std::filesystem::path& file, std::uint32_t cfa, std::uint32_t width, std::uint32_t height,
                   const std::string& rawMetadata, const rawrcam::metadata::FrameMetadataSnapshot& metadata,
                   const std::uint16_t* raw16, float baselineExposureEv = 0.0f) {
    static const std::array<std::array<std::uint8_t, 4>, 4> kCfaBytes{{
        {0, 1, 1, 2}, {1, 0, 2, 1}, {1, 2, 0, 1}, {2, 1, 1, 0}}};  // RGGB GRBG GBRG BGGR
    tinydng_cfa cfaInfo{};
    cfaInfo.present = 1;
    cfaInfo.pattern_dim[0] = cfaInfo.pattern_dim[1] = 2;
    for (int i = 0; i < 4; ++i) cfaInfo.pattern[i] = kCfaBytes[std::min(cfa, 3u)][std::size_t(i)];
    cfaInfo.pattern_size = 4;
    cfaInfo.plane_color[0] = 0;
    cfaInfo.plane_color[1] = 1;
    cfaInfo.plane_color[2] = 2;
    cfaInfo.plane_color_count = 3;
    cfaInfo.layout = 1;

    tinydng_raw_info raw{};
    raw.has_dng_version = 1;
    raw.dng_version[0] = 1;
    raw.dng_version[1] = 4;
    std::string model = "Rawr RZSL camera " + tsv(rawMetadata, "cameraId");
    raw.unique_camera_model = model.data();
    // BlackLevel is in CFA-pattern order; RZSL stores physical R,Gr,Gb,B.
    const auto& black = metadata.blackLevelPhysicalRggb;
    const auto& pattern = kCfaBytes[std::min(cfa, 3u)];
    int greenSeen = 0;
    for (int i = 0; i < 4; ++i) {
        const int colour = pattern[std::size_t(i)];
        const float value = colour == 0 ? black[0] : colour == 2 ? black[3] : black[std::size_t(1 + greenSeen++)];
        raw.black_level_exact[i] = value;
        raw.black_level[i] = static_cast<std::int32_t>(std::lround(value));
    }
    raw.has_black_level_exact = 1;
    raw.black_level_present = 1;
    raw.has_black_level_repeat = 1;
    raw.black_level_repeat[0] = raw.black_level_repeat[1] = 2;
    raw.white_level_present = 1;
    raw.white_level[0] = std::max(1, int(std::lround(metadata.effectiveWhiteLevel)));

    const auto& color = metadata.cameraContext->color;
    const auto copy9 = [](double* dst, const rawrcam::metadata::Matrix3x3& m) {
        for (int i = 0; i < 9; ++i) dst[i] = m.rowMajor[std::size_t(i)];
    };
    if (color.colorTransform1.valid) {
        raw.color_matrix_present = 1;
        copy9(raw.color_matrix1, color.colorTransform1);
        raw.calibration_illuminant1 = std::uint16_t(std::max(0, color.referenceIlluminant1));
        if (color.forwardMatrix1.valid) { copy9(raw.forward_matrix1, color.forwardMatrix1); raw.has_forward_matrix1 = 1; }
        if (color.calibrationTransform1.valid) {
            copy9(raw.camera_calibration1, color.calibrationTransform1);
            raw.camera_calibration_present = 1;
        }
        if (color.colorTransform2.valid && color.referenceIlluminant2 > 0) {
            raw.has_color_matrix2 = 1;
            copy9(raw.color_matrix2, color.colorTransform2);
            raw.calibration_illuminant2 = std::uint16_t(color.referenceIlluminant2);
            if (color.forwardMatrix2.valid) { copy9(raw.forward_matrix2, color.forwardMatrix2); raw.has_forward_matrix2 = 1; }
            if (color.calibrationTransform2.valid) {
                copy9(raw.camera_calibration2, color.calibrationTransform2);
                raw.has_camera_calibration2 = 1;
            }
        }
    }
    if (metadata.hasNeutralColorPoint) {
        for (int i = 0; i < 3; ++i) raw.as_shot_neutral[i] = metadata.neutralColorPoint[std::size_t(i)];
        raw.has_as_shot_neutral = 1;
    }
    if (baselineExposureEv != 0.0f) {
        raw.baseline_exposure = baselineExposureEv;
        raw.has_baseline_exposure = 1;
    }

    tinydng_exif exif{};
    const auto exposureNs = tsv(rawMetadata, "exposureTimeNs");
    if (!exposureNs.empty()) {
        // 1/1e6 s units keep sub-ms ZSL exposures exact enough for EV ratios.
        exif.exposure_time[0] = static_cast<std::int32_t>(std::llround(std::stod(exposureNs) / 1000.0));
        exif.exposure_time[1] = 1000000;
        exif.has_exposure_time = 1;
    }
    const auto iso = tsv(rawMetadata, "sensitivity");
    if (!iso.empty()) {
        exif.iso = static_cast<std::uint32_t>(std::stoul(iso));
        exif.has_iso = 1;
    }
    std::string make = "Rawr";
    exif.make = make.data();
    exif.model = model.data();
    exif.orientation = 1;

    tinydng_write_image image{};
    image.width = width;
    image.height = height;
    image.samples_per_pixel = 1;
    image.bits_per_sample = 16;
    image.data = reinterpret_cast<const std::uint8_t*>(raw16);
    image.data_size = std::size_t(width) * height * 2u;
    image.cfa = &cfaInfo;
    image.raw = &raw;
    image.exif = &exif;
    tinydng_write_options options{};
    options.as_dng = 1;
    options.compression = 1;

    tinydng_error err{};
    tinydng_config config{};
    tinydng_context* ctx = tinydng_context_create(&config, &err);
    if (!ctx) throw std::runtime_error("tinydng context: " + std::string(err.message));
    const tinydng_status status = tinydng_write_file(ctx, file.string().c_str(), &image, &options, &err);
    tinydng_context_destroy(ctx);
    if (status != TINYDNG_OK)
        throw std::runtime_error("cannot write " + file.string() + ": " + std::string(err.message));
}

struct TuneOpts {
    std::string noiseSource = "burst";  // matches the app (always burst-fitted)
    bool dumpLinear = false;
    int nativeRgb = -1;  // --native-rgb 0|1: also run the app's native-RGB prepare (site chroma off / on), dump .native.linear.rgba16f
    bool dumpCfa = false;
    int repeat = 1;
    int maxFrames = 0;  // 0 = all frames
    std::string calProfile;  // calibration.txt (R/G1/G2/B a/b lines) for noise-source=calibrated
    std::string suffix;
    bool dumpBase = false;
    bool dumpAllSingles = false;
    // Also write each decoded frame's unclipped RAW16 mosaic (dark-frame /
    // fixed-pattern analysis; the tagged dumps clip at black).
    bool dumpRaw16 = false;
    // Write every decoded frame as frame_NN.dng (+ ref.txt) into this dir.
    std::string exportDng;
    std::string exportMergedDng;
    bool duplicateMiddle = false;  // diagnostic: every frame = the middle frame (perfect alignment)
    bool hotPixels = true;
    std::string hotPixelList;  // test/diagnostic override: "x y" per line
    std::string reference = "recorded";  // recorded|middle|sharpest|darkest
    std::string mergeAlgorithm = "rexture";  // rexture|hdrplus-freq
    std::string dumpStages;  // rexture: directory for stage dumps (compare.py layout)
    bool dumpStagesProbe = false;  // --dump-stages-probe: same, but on the production path (no verification kernels)
    std::string noiseAb;     // "a,b": scalar noise model override (normalised units)
    std::string injectFlow;  // rexture verification: dump dir whose frames/<i>/flow replaces the estimated fine flow
    bool rextureDetailRestore = false;  // --rexture-detail-restore 0|1 (the app's Rexturation, off by default)
    bool rextureMovingRestore = true;   // --rexture-moving 0|1 (moving-texture restore, on by default)
    int rextureDetailRestoreFlag = -1;  // -1 = not given on the command line (recorded flag, if any, applies)
    int rextureMovingRestoreFlag = -1;
    // Hybrid Rexture (bundle carries donor + full-size frames): stage switches for A/B debugging.
    bool hybridNoTransfer = false;      // --hybrid-no-transfer: project Merge A alone (no donor chroma)
    bool hybridNoLuma = false;          // --hybrid-no-luma: skip the DCG-prior luma denoise
    bool dumpDonor = false;             // --dump-donor: also write the donor (Merge B) linear RGB
    int hybridDetailRestore = -1;       // --hybrid-detail-restore 0|1: override Merge A's Rexturation (default: on)
    int hybridMovingRestore = -1;       // --hybrid-moving-restore 0|1: override Merge A's moving-texture restore (default: on)
    float hybridLumaBand0 = -1.0f;      // --hybrid-luma-band0 F: Merge A's rx_even band-0 luma target (default: 0.03, 0 = off)
    bool hybridLumaDemosaic = false;    // --hybrid-luma-demosaic 0|1: AMaZE the hybrid CFA and take its luma only (default off here)
    rawr::raw_merge_hdrplus_gpu::Config hdrplus{};
};

std::uint64_t fnv1a(const void* data, std::size_t bytes) {
    const auto* p = static_cast<const std::uint8_t*>(data);
    std::uint64_t hash = 1469598103934665603ull;
    for (std::size_t i = 0; i < static_cast<std::size_t>(bytes); ++i) hash = (hash ^ p[i]) * 1099511628211ull;
    return hash;
}

// Offline DNG-burst layout (.cache/dng_burst/rawburst convention, byte-exact
// with the checked-in Sea converter): GBRG source DNGs cropped to RGGB,
// frame_NN.raw16 (W*H uint16 mosaic) + frame_NN.meta (TSV metadata carrying
// the per-frame DNG Camera2 noise profile) + bundle.txt.
// Frames already hold raw pixels, so they decode via the memcpy path.
rawr::zsl_container::Bundle rawburstBundle(const std::string& path) {
    const std::string dir = path.substr(std::string("rawburst:").size());
    const auto kv = [&](const std::string& file) {
        std::map<std::string, std::string> out;
        std::ifstream in(std::filesystem::path(dir) / file);
        if (!in) throw std::runtime_error("cannot open " + dir + "/" + file);
        std::string line;
        while (std::getline(in, line)) {
            const auto eq = line.find('=');
            if (eq != std::string::npos) out[line.substr(0, eq)] = line.substr(eq + 1u);
        }
        return out;
    };
    const auto info = kv("bundle.txt");
    const std::uint32_t width = static_cast<std::uint32_t>(std::stoul(info.at("width")));
    const std::uint32_t height = static_cast<std::uint32_t>(std::stoul(info.at("height")));
    const std::uint32_t cfa = static_cast<std::uint32_t>(std::stoul(info.at("cfa")));
    const int frames = std::stoi(info.at("frames"));
    if (!(width & 1u) && !(height & 1u) && cfa <= 3u && frames >= 2) {}
    rawr::zsl_container::Bundle out{};
    out.cfa = cfa;
    char name[32];
    for (int i = 0; i < frames; ++i) {
        std::snprintf(name, sizeof(name), "frame_%02d", i);
        std::ifstream meta(std::filesystem::path(dir) / (std::string(name) + ".meta"), std::ios::binary);
        if (!meta) throw std::runtime_error(std::string("cannot open ") + name + ".meta");
        std::string metadata((std::istreambuf_iterator<char>(meta)), std::istreambuf_iterator<char>());
        std::ifstream raw(std::filesystem::path(dir) / (std::string(name) + ".raw16"),
                          std::ios::binary | std::ios::ate);
        if (!raw) throw std::runtime_error(std::string("cannot open ") + name + ".raw16");
        const std::streamoff bytes = raw.tellg();
        if (bytes != static_cast<std::streamoff>(std::size_t(width) * height * 2u))
            throw std::runtime_error(std::string(name) + ".raw16 size mismatch");
        raw.seekg(0);
        rawr::zsl_container::PackedFrame f{};
        f.width = width;
        f.height = height;
        f.gpuPacket.resize(static_cast<std::size_t>(bytes));
        if (!raw.read(reinterpret_cast<char*>(f.gpuPacket.data()), bytes))
            throw std::runtime_error(std::string("cannot read ") + name + ".raw16");
        const auto num = [&](const char* key, std::uint64_t fallback) {
            const std::string prefix = std::string(key) + "\t";
            const auto at = metadata.find(prefix);
            if (at == std::string::npos) return fallback;
            return static_cast<std::uint64_t>(std::stoull(metadata.substr(at + prefix.size())));
        };
        f.frameId = num("zslFrameId", static_cast<std::uint64_t>(i + 1));
        f.timestampNs = num("timestampNs", 1000000000ull + static_cast<std::uint64_t>(i) * 33333333ull);
        f.metadata = std::move(metadata);
        out.frames.push_back(std::move(f));
    }
    return out;
}

// XYZ white (Y=1) of a DNG CalibrationIlluminant (EXIF LightSource id).
// Named standards use their tabulated whites; other ids go through the
// nominal CCT on the Planckian (<4000 K) or daylight locus.
std::array<double, 3> illuminantWhiteXyz(int id) {
    switch (id) {
        case 17: return {1.09850, 1, 0.35585};  // Standard light A
        case 18: return {0.99072, 1, 0.85223};  // Standard light B
        case 19: return {0.98074, 1, 1.18232};  // Standard light C
        case 20: return {0.95682, 1, 0.92149};  // D55
        case 21: return {0.95047, 1, 1.08883};  // D65
        case 22: return {0.94972, 1, 1.22638};  // D75
        case 23: return {0.96422, 1, 0.82521};  // D50
        default: break;
    }
    const auto cct = rawrcam::color::math::referenceIlluminantCctKelvin(id);
    const double t = cct ? *cct : 5003.0;
    double x = 0, y = 0;
    if (t < 4000.0) {  // Kim et al. cubic Planckian locus approximation
        x = -0.2661239e9 / (t * t * t) - 0.2343589e6 / (t * t) + 0.8776956e3 / t + 0.179910;
        y = t < 2222.0 ? -1.1063814 * x * x * x - 1.34811020 * x * x + 2.18555832 * x - 0.20219683
                       : -0.9549476 * x * x * x - 1.37418593 * x * x + 2.09137015 * x - 0.16748867;
    } else {  // CIE daylight locus
        x = t <= 7000.0 ? -4.6070e9 / (t * t * t) + 2.9678e6 / (t * t) + 0.09911e3 / t + 0.244063
                        : -2.0064e9 / (t * t * t) + 1.9018e6 / (t * t) + 0.24748e3 / t + 0.237040;
        y = -3.0 * x * x + 2.87 * x - 0.275;
    }
    return {x / y, 1, (1 - x - y) / y};
}

using Mat3d = std::array<double, 9>;
Mat3d mul3(const Mat3d& a, const Mat3d& b) {
    Mat3d out{};
    for (int r = 0; r < 3; ++r)
        for (int c = 0; c < 3; ++c)
            for (int k = 0; k < 3; ++k) out[r * 3 + c] += a[r * 3 + k] * b[k * 3 + c];
    return out;
}
std::array<double, 3> mul3(const Mat3d& a, const std::array<double, 3>& v) {
    return {a[0] * v[0] + a[1] * v[1] + a[2] * v[2], a[3] * v[0] + a[4] * v[1] + a[5] * v[2],
            a[6] * v[0] + a[7] * v[1] + a[8] * v[2]};
}
Mat3d inv3(const Mat3d& m) {
    const double det = m[0] * (m[4] * m[8] - m[5] * m[7]) - m[1] * (m[3] * m[8] - m[5] * m[6]) +
                       m[2] * (m[3] * m[7] - m[4] * m[6]);
    if (!(std::abs(det) > 1e-12)) throw std::runtime_error("DNG: singular color matrix");
    return {(m[4] * m[8] - m[5] * m[7]) / det, (m[2] * m[7] - m[1] * m[8]) / det, (m[1] * m[5] - m[2] * m[4]) / det,
            (m[5] * m[6] - m[3] * m[8]) / det, (m[0] * m[8] - m[2] * m[6]) / det, (m[2] * m[3] - m[0] * m[5]) / det,
            (m[3] * m[7] - m[4] * m[6]) / det, (m[1] * m[6] - m[0] * m[7]) / det, (m[0] * m[4] - m[1] * m[3]) / det};
}

// DNG-spec ForwardMatrix equivalent of a ColorMatrix (XYZ -> reference camera)
// at its calibration illuminant: maps the WB-balanced reference camera RGB to
// D50 XYZ, with camera neutral (1,1,1) landing exactly on D50 via Bradford.
// Used when the DNG omits ForwardMatrixN, since the app colour solver
// (ColorCalibration.cpp) is forward-matrix based.
Mat3d forwardFromColorMatrix(const Mat3d& colorMatrix, int illuminant) {
    const Mat3d bradford{.8951, .2664, -.1614, -.7502, 1.7135, .0367, .0389, -.0685, 1.0296};
    const auto white = illuminantWhiteXyz(illuminant);
    const auto from = mul3(bradford, white);
    const auto to = mul3(bradford, std::array<double, 3>{0.96422, 1, 0.82521});
    Mat3d scale{};
    for (int i = 0; i < 3; ++i) scale[i * 4] = to[i] / from[i];
    const Mat3d adapt = mul3(inv3(bradford), mul3(scale, bradford));
    const auto neutral = mul3(colorMatrix, white);
    Mat3d diag{};
    for (int i = 0; i < 3; ++i) diag[i * 4] = neutral[i];
    return mul3(adapt, mul3(inv3(colorMatrix), diag));
}

// DNG burst: every *.dng in a directory (sorted by name) becomes one frame,
// decoded by the app's production DngSource. Pixels are the raw mosaic of the
// DNG crop (trimmed to even size); metadata is synthesized in the TSV layout
// frameMetadata() reads, so colour goes through the same app solver as RZSL.
// DNG opcodes (lens-shading gain maps) are not applied, as with RZSL input.
rawr::zsl_container::Bundle dngBundle(const std::string& path) {
    const std::string dir = path.substr(std::string("dng:").size());
    std::vector<std::filesystem::path> files;
    for (const auto& entry : std::filesystem::directory_iterator(dir)) {
        std::string ext = entry.path().extension().string();
        std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) { return std::tolower(c); });
        if (entry.is_regular_file() && ext == ".dng") files.push_back(entry.path());
    }
    std::sort(files.begin(), files.end());
    if (files.size() < 2) throw std::runtime_error("DNG burst needs at least two .dng files in " + dir);
    rawr::zsl_container::Bundle out{};
    for (std::size_t i = 0; i < files.size(); ++i) {
        rawrcam::renderer::DngSource source(files[i].string());
        const auto& raw = source.info().raw;
        const std::uint32_t cx = source.crop[0], cy = source.crop[1];
        const std::uint32_t width = source.crop[2] & ~1u, height = source.crop[3] & ~1u;
        // DngSource CFA and black sites are raster-absolute; rebase to the crop.
        const std::uint32_t cfa = source.cfa ^ (cx & 1u) ^ ((cy & 1u) << 1u);
        if (i == 0) out.cfa = cfa;
        else if (cfa != out.cfa || width != out.frames.front().width || height != out.frames.front().height)
            throw std::runtime_error("DNG burst: " + files[i].filename().string() + " geometry/CFA differs");
        if (!(source.whiteLevel > 0)) throw std::runtime_error("DNG burst: missing WhiteLevel");
        // Bundle phases are RGGB-ordered: channel = cropPhase ^ cfa (inverse of
        // the merge sampler's remap).
        std::array<double, 4> blackRggb{};
        for (std::uint32_t phase = 0; phase < 4u; ++phase) {
            const std::uint32_t site = (((cy + (phase >> 1u)) & 1u) << 1u) | ((cx + (phase & 1u)) & 1u);
            blackRggb[phase ^ cfa] = source.black[site];
        }
        const auto matrix = [](const double* m) { return Mat3d{m[0], m[1], m[2], m[3], m[4], m[5], m[6], m[7], m[8]}; };
        const auto anyNonZero = [](const double* m) { return std::any_of(m, m + 9, [](double v) { return v != 0; }); };
        const Mat3d identity{1, 0, 0, 0, 1, 0, 0, 0, 1};
        const int illum1 = raw.calibration_illuminant1 ? raw.calibration_illuminant1 : 21;
        const bool dual = raw.has_color_matrix2 && anyNonZero(raw.color_matrix2) && raw.calibration_illuminant2;
        const int illum2 = dual ? raw.calibration_illuminant2 : illum1;
        const Mat3d cm1 = matrix(raw.color_matrix1);
        const Mat3d cm2 = dual ? matrix(raw.color_matrix2) : cm1;
        const Mat3d cc1 = raw.camera_calibration_present ? matrix(raw.camera_calibration1) : identity;
        const Mat3d cc2 = raw.camera_calibration_present && raw.has_camera_calibration2 &&
                                  anyNonZero(raw.camera_calibration2)
                              ? matrix(raw.camera_calibration2)
                              : cc1;
        const Mat3d fm1 = raw.has_forward_matrix1 && anyNonZero(raw.forward_matrix1) ? matrix(raw.forward_matrix1)
                                                                                      : forwardFromColorMatrix(cm1, illum1);
        const Mat3d fm2 = dual && raw.has_forward_matrix2 && anyNonZero(raw.forward_matrix2)
                              ? matrix(raw.forward_matrix2)
                              : (dual ? forwardFromColorMatrix(cm2, illum2) : fm1);
        std::ostringstream meta;
        meta << std::setprecision(9);
        const auto putMatrix = [&](const char* key, const Mat3d& m) {
            meta << key << "\t1";
            for (double v : m) meta << ',' << v;
            meta << '\n';
        };
        meta << "blackLevelPhysicalRggb\t" << blackRggb[0] << ',' << blackRggb[1] << ',' << blackRggb[2] << ','
             << blackRggb[3] << '\n'
             << "effectiveWhiteLevel\t" << source.whiteLevel << '\n'
             << "colorCorrectionGainsRggb\t" << source.wb[0] << ',' << source.wb[1] << ',' << source.wb[1] << ','
             << source.wb[2] << '\n'
             << "neutralColorPoint\t1," << raw.as_shot_neutral[0] << ',' << raw.as_shot_neutral[1] << ','
             << raw.as_shot_neutral[2] << '\n'
             << "referenceIlluminant1\t" << illum1 << '\n'
             << "referenceIlluminant2\t" << illum2 << '\n';
        putMatrix("colorTransform1", cm1);
        putMatrix("colorTransform2", cm2);
        putMatrix("calibrationTransform1", cc1);
        putMatrix("calibrationTransform2", cc2);
        putMatrix("forwardMatrix1", fm1);
        putMatrix("forwardMatrix2", fm2);
        meta << "zslFrameId\t" << (i + 1) << '\n'
             << "timestampNs\t" << (1000000000ull + i * 33333333ull) << '\n';
        if (const auto exposure = source.exposureTimeNs()) meta << "exposureTimeNs\t" << *exposure << '\n';
        if (const auto iso = source.sensitivity()) meta << "sensitivity\t" << *iso << '\n';
        const auto pixels = source.read(cx, cy, width, height);
        rawr::zsl_container::PackedFrame f{};
        f.width = width;
        f.height = height;
        f.gpuPacket.resize(pixels.size() * sizeof(std::uint16_t));
        std::memcpy(f.gpuPacket.data(), pixels.data(), f.gpuPacket.size());
        f.frameId = i + 1;
        f.timestampNs = 1000000000ull + i * 33333333ull;
        f.metadata = meta.str();
        std::cerr << "dng frame=" << i << ' ' << files[i].filename().string() << ' ' << width << 'x' << height
                  << " cfa=" << cfa << " white=" << source.whiteLevel << (raw.has_forward_matrix1 ? "" : " fm=synth")
                  << '\n';
        out.frames.push_back(std::move(f));
    }
    return out;
}

// Resolved noise model for a merge from the recorded replay header or a diagnostic override (--noise-source).
void applyNoiseSource(const std::string& refMetadata, const rawrcam::metadata::FrameMetadataSnapshot& refMeta,
                      const TuneOpts& tune, bool isSynthetic, rawr::raw_merge_common::Config& merge) {
    if (tune.noiseSource == "recorded" || tune.noiseSource == "burst") {
        const bool recorded = rawr::raw_gpu_pipeline::applyReplayNoise(refMetadata, merge);
        std::cerr << "noise_source=" << (recorded ? "recorded_resolved" : "legacy_missing_recorded_model") << '\n';
        if (merge.sensorNoiseProfile) {
            const auto& n = *merge.sensorNoiseProfile;
            std::cerr << "noise_profile slope=" << n.slopeBySite[0] << ',' << n.slopeBySite[1] << ',' << n.slopeBySite[2]
                      << ',' << n.slopeBySite[3] << " offset=" << n.offsetBySite[0] << ',' << n.offsetBySite[1] << ','
                      << n.offsetBySite[2] << ',' << n.offsetBySite[3] << '\n';
        }
        if (isSynthetic && !recorded) {
            std::cerr << "noise_warn=synthetic_has_no_recorded_model_using_legacy_explicitly\n";
        }
    } else if (tune.noiseSource == "camera2") {
        // Parity with the app fix: Camera2 S,O are sensor-DN domain, the merge
        // consumes normalized variance. a=S/range, b=(S*black+O)/range^2.
        std::istringstream in(tsv(refMetadata, "sensorNoiseProfile"));
        double sRaw[4], oRaw[4];
        for (int i = 0; i < 4; ++i)
            if (!(in >> sRaw[i] >> oRaw[i]))
                throw std::invalid_argument("RZSL: missing Camera2 noise profile");
        const float white = refMeta.effectiveWhiteLevel;
        rawr::raw_merge_common::CfaNoiseProfile profile{};
        for (int i = 0; i < 4; ++i) {
            const float black = refMeta.blackLevelPhysicalRggb[i];
            const float range = white - black;
            if (!(std::isfinite(sRaw[i]) && std::isfinite(oRaw[i]) && std::isfinite(range) && range > 0.f &&
                  sRaw[i] >= 0.0 && oRaw[i] >= 0.0))
                throw std::invalid_argument("RZSL: invalid Camera2 noise levels");
            profile.slopeBySite[i] = static_cast<float>(sRaw[i] / range);
            profile.offsetBySite[i] =
                static_cast<float>((sRaw[i] * black + oRaw[i]) / (double(range) * range));
        }
        if (!rawr::raw_merge_common::valid(profile)) throw std::invalid_argument("RZSL: invalid Camera2 noise profile");
        merge.sensorNoiseProfile = profile;
        std::cerr << "noise_source=camera2_override white=" << white
                  << " slope=" << profile.slopeBySite[0] << " offset=" << profile.offsetBySite[0] << '\n';
    } else if (tune.noiseSource == "calibrated") {
        // Investigation-only: inject a fitted calibration.txt profile
        // (lines "R a=.. b=.." for R/G1/G2/B) to test an effective floor
        // without touching production code.
        if (tune.calProfile.empty()) throw std::invalid_argument("calibrated needs --cal-profile");
        std::ifstream cal(tune.calProfile);
        if (!cal) throw std::invalid_argument("cannot open --cal-profile");
        rawr::raw_merge_common::CfaNoiseProfile profile{};
        const char* want[4] = {"R", "G1", "G2", "B"};
        std::string line;
        int got = 0;
        while (std::getline(cal, line)) {
            if (line.empty() || line[0] == '#') continue;
            std::istringstream ls(line);
            std::string ch, aeq, beq;
            if (!(ls >> ch >> aeq >> beq)) throw std::invalid_argument("bad --cal-profile line");
            if (got >= 4 || ch != want[got]) throw std::invalid_argument("bad --cal-profile channel order");
            profile.slopeBySite[got] = std::stof(aeq.substr(aeq.find('=') + 1));
            profile.offsetBySite[got] = std::stof(beq.substr(beq.find('=') + 1));
            ++got;
        }
        if (got != 4) throw std::invalid_argument("incomplete --cal-profile");
        if (!rawr::raw_merge_common::valid(profile)) throw std::invalid_argument("invalid --cal-profile");
        merge.sensorNoiseProfile = profile;
        std::cerr << "noise_source=calibrated_override slope=" << profile.slopeBySite[0]
                  << " offset=" << profile.offsetBySite[0] << '\n';
    } else std::cerr << "noise_source=legacy_override\n";
    if (!tune.noiseAb.empty()) {
        const auto comma = tune.noiseAb.find(',');
        if (comma == std::string::npos) throw std::invalid_argument("--noise-ab needs A,B");
        merge.sensorNoiseProfile.reset();
        merge.noiseAlpha = std::stof(tune.noiseAb.substr(0, comma));
        merge.noiseBeta = std::stof(tune.noiseAb.substr(comma + 1));
        std::cerr << "noise_source=scalar_override alpha=" << merge.noiseAlpha << " beta=" << merge.noiseBeta << '\n';
    }
}

// Raw hot-pixel suppression (vkdt hotpx) recorded in the replay header of newer bundles: `rawrRawHotPx\t<enabled> <noise>
// <sigma>`, with the profile rebuilt from the same frame's sensorNoiseProfile like MergeProcessor::run. Absent = off.
void applyRawHotPxFromMetadata(const std::string& metadata, std::uint32_t cfa,
                               rawr::raw_merge_common::Config& merge) {
    const auto text = tsv(metadata, "rawrRawHotPx");
    if (text.empty()) return;
    std::istringstream in(text);
    int enabled = 0;
    float noise = 0.0f, sigma = 0.0f;
    if (!(in >> enabled >> noise >> sigma) || !enabled) return;
    rawr::raw_hotpx::Params params{};
    params.enabled = true;
    params.noise = noise;
    params.sigma = sigma;
    if (!rawr::raw_hotpx::validParams(params)) return;
    const auto meta = frameMetadata(metadata);
    std::array<double, 4> blackPhase{};
    const auto ordered = rawrcam::geometry::reorderRggbByCode(meta.blackLevelPhysicalRggb, cfa);
    for (int p = 0; p < 4; ++p) blackPhase[std::size_t(p)] = ordered[std::size_t(p)];
    rawr::raw_hotpx::Profile profile{};
    const bool profiled = rawr::raw_hotpx::buildProfilePerSite(
        meta.sensorNoiseProfile.data(), meta.sensorNoiseProfile.size(), cfa, blackPhase, meta.effectiveWhiteLevel,
        profile);
    merge.rawHotPxEnabled = true;
    merge.rawHotPxNoise = params.noise;
    merge.rawHotPxSigma = params.sigma;
    merge.rawHotPxProfileValid = profiled && profile.valid;
    merge.rawHotPxA = profile.a;
    merge.rawHotPxB = profile.b;
    std::cerr << "raw_hotpx=1 noise=" << params.noise << " sigma=" << params.sigma
              << " profile=" << (merge.rawHotPxProfileValid ? 1 : 0) << '\n';
}

int replayHybrid(const std::string& path, rawr::zsl_container::Bundle&& bundle,
                 const std::filesystem::path& outputDir, TuneOpts tune) {
    namespace ct = rawrcam::capture::multiframe::chroma_transfer;
    std::vector<std::size_t> donorIdx, fullIdx;
    for (std::size_t i = 0; i < bundle.frames.size(); ++i) {
        if (tsv(bundle.frames[i].metadata, "rawrHybridRole") == "full") fullIdx.push_back(i);
        else donorIdx.push_back(i);
    }
    if (donorIdx.empty() || fullIdx.empty()) throw std::runtime_error("hybrid bundle needs donor and full frames");
    const std::uint32_t donorW = bundle.frames[donorIdx.front()].width;
    const std::uint32_t donorH = bundle.frames[donorIdx.front()].height;
    const std::uint32_t fullW = bundle.frames[fullIdx.front()].width;
    const std::uint32_t fullH = bundle.frames[fullIdx.front()].height;
    for (std::size_t i : donorIdx)
        if (bundle.frames[i].width != donorW || bundle.frames[i].height != donorH)
            throw std::runtime_error("hybrid: donor frame geometry mismatch");
    for (std::size_t i : fullIdx)
        if (bundle.frames[i].width != fullW || bundle.frames[i].height != fullH)
            throw std::runtime_error("hybrid: full frame geometry mismatch");
    if (fullW != donorW * 2u || fullH != donorH * 2u)
        throw std::runtime_error("hybrid: full geometry must be 2x the donor geometry");
    const auto baseIdxText = tsv(bundle.frames[donorIdx.front()].metadata, "rawrHybridBaseIndex");
    const auto fullCountText = tsv(bundle.frames[donorIdx.front()].metadata, "rawrHybridFullCount");
    const std::size_t baseFullIndex = baseIdxText.empty() ? fullIdx.size() / 2 : std::stoul(baseIdxText);
    if (baseFullIndex >= fullIdx.size()) throw std::runtime_error("hybrid: base full index out of range");
    if (!fullCountText.empty() && std::stoul(fullCountText) != fullIdx.size())
        throw std::runtime_error("hybrid: recorded full count differs from the bundle");

    auto context = vktest::ctx();
    std::cerr << "device=" << context.prop.deviceName << " input=" << path << " hybrid=rexture donor=" << donorIdx.size()
              << " full=" << fullIdx.size() << " donor_geometry=" << donorW << 'x' << donorH
              << " full_geometry=" << fullW << 'x' << fullH << " base_full=" << baseFullIndex << " cfa=" << bundle.cfa
              << '\n';
    Commands commands(context);
    rawr::zsl_codec::VulkanDecoder decoder;
    decoder.initialize(context.dev);

    const auto decodeBegin = Clock::now();
    std::size_t maxPacket = 0;
    for (const auto& frame : bundle.frames) maxPacket = std::max(maxPacket, frame.gpuPacket.size());
    auto packetBuffer = vktest::mkBuf(context.pd, context.dev, maxPacket,
                                      VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                                      VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    std::vector<vktest::Img> images(bundle.frames.size());
    std::vector<rawrcam::metadata::FrameMetadataSnapshot> metas(bundle.frames.size());
    for (std::size_t i = 0; i < bundle.frames.size(); ++i) {
        auto& frame = bundle.frames[i];
        auto& image = images[i];
        image = vktest::mkImg(context.pd, context.dev, frame.width, frame.height, VK_FORMAT_R16_UINT,
                              VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                                  VK_IMAGE_USAGE_TRANSFER_DST_BIT);
        void* mapped = nullptr;
        vktest::ck(vkMapMemory(context.dev, packetBuffer.m, 0, frame.gpuPacket.size(), 0, &mapped), "map packet");
        std::memcpy(mapped, frame.gpuPacket.data(), frame.gpuPacket.size());
        vkUnmapMemory(context.dev, packetBuffer.m);
        decoder.beginBatch();
        const std::uint32_t fw = frame.width, fh = frame.height;
        const std::size_t packetBytes = frame.gpuPacket.size();
        const rawr::zsl_codec::DecodePacket packet{packetBuffer.b,
                                                   packetBytes,
                                                   fw,
                                                   fh,
                                                   frame.tilesX,
                                                   frame.tilesY,
                                                   frame.streams,
                                                   frame.tableBytes,
                                                   frame.payloadBytes};
        commands.submit(context.q, [&](VkCommandBuffer command) {
            imageBarrier(command, image.i, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, 0,
                         VK_ACCESS_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
            decoder.record(command, packet, image.v);
        });
        metas[i] = frameMetadata(frame.metadata);
        std::vector<std::uint8_t>().swap(frame.gpuPacket);
    }
    const double decodeMs = std::chrono::duration<double, std::milli>(Clock::now() - decodeBegin).count();
    std::cerr << "hybrid_decode_ms=" << decodeMs << '\n';

    const std::uint32_t cfa = bundle.cfa;
    const auto baseFullMeta = metas[fullIdx[baseFullIndex]];
    const std::string baseFullText = bundle.frames[fullIdx[baseFullIndex]].metadata;
    const auto baseFullColor = rawrcam::color::deriveFrameColorTransform(baseFullMeta, rawrcam::color::PreviewColorMode::Auto);

    // ---- References ----
    const auto refText = tsv(bundle.frames[donorIdx.front()].metadata, "rawrReferenceIndex");
    std::size_t donorRef = refText.empty() ? donorIdx.size() / 2 : std::stoul(refText);
    if (donorRef >= donorIdx.size()) throw std::runtime_error("hybrid: donor reference index out of range");
    std::cout << "HYBRID donor=" << donorIdx.size() << " full=" << fullIdx.size() << " donor_ref=" << donorRef
              << " base_full=" << baseFullIndex << " donor_geom=" << donorW << 'x' << donorH
              << " full_geom=" << fullW << 'x' << fullH << '\n';

    auto submit = [&](const VkSubmitInfo& info, VkFence fence) {
        vktest::ck(vkQueueSubmit(context.q, 1, &info, fence), "hybrid queue submit");
    };

    // ---- Anchor: the binned full-size base (the same reduction SessionEngine::prepareHybridBurst runs) ----
    rawr::vk::OwnedImage anchor{};
    {
        const VkDeviceSize rawBytes = VkDeviceSize(fullW) * fullH * 2u;
        auto rawBuf = vktest::mkBuf(context.pd, context.dev, rawBytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                    VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        const auto& baseImage = images[fullIdx[baseFullIndex]];
        commands.submit(context.q, [&](VkCommandBuffer command) {
            imageBarrier(command, baseImage.i, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                         VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
            VkBufferImageCopy copy{};
            copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            copy.imageExtent = {fullW, fullH, 1};
            vkCmdCopyImageToBuffer(command, baseImage.i, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, rawBuf.b, 1, &copy);
            imageBarrier(command, baseImage.i, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL,
                         VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
        });
        const auto binOut = rawr::raw_ingress::BayerBinner::outputSize(fullW, fullH, 2);
        if (binOut.width != donorW || binOut.height != donorH)
            throw std::runtime_error("hybrid: anchor bin size does not match the donor geometry");
        anchor = rawr::vk::createOwnedImage(context.pd, context.dev, binOut.width, binOut.height, VK_FORMAT_R16_UINT,
                                            VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                                                VK_IMAGE_USAGE_TRANSFER_DST_BIT);
        auto binner = rawr::raw_ingress::BayerBinner::create({context.pd, context.dev, context.qf});
        static constexpr std::uint8_t kColours[4][4] = {{0, 1, 1, 2}, {1, 0, 2, 1}, {1, 2, 0, 1}, {2, 1, 1, 0}};
        const std::uint32_t order = std::min<std::uint32_t>(cfa, 3u);
        const auto black = rawrcam::geometry::reorderRggbByCode(baseFullMeta.blackLevelPhysicalRggb, cfa);
        const auto gains = rawrcam::capture::reducedRawWhiteBalance(baseFullMeta);
        rawr::raw_ingress::BayerBinner::Bin f{};
        f.source = rawBuf.b;
        f.destination = anchor.view;
        f.width = fullW;
        f.height = fullH;
        f.rowStrideBytes = fullW * 2u;
        for (int i = 0; i < 4; ++i) {
            f.black[i] = black[std::size_t(i)];
            f.wbGains[i] = gains[kColours[order][std::size_t(i)]];
        }
        f.white = baseFullMeta.effectiveWhiteLevel;
        f.order = order;
        f.codeGain = 4.0f;
        f.ratio = 2;
        commands.submit(context.q, [&](VkCommandBuffer command) {
            imageBarrier(command, anchor.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, 0,
                         VK_ACCESS_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
            binner->bin(command, 0, f);
            imageBarrier(command, anchor.image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL,
                         VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
        });
        vktest::delBuf(context.dev, rawBuf);
    }
    const auto baseColor = rawrcam::color::deriveFrameColorTransform(baseFullMeta, rawrcam::color::PreviewColorMode::Auto);
    rawr::raw_gpu_pipeline::MultiframeFrameParameters anchorParams{};
    {
        auto black4 = baseFullMeta.blackLevelPhysicalRggb;
        for (auto& v : black4) v *= 4.0f;
        anchorParams.normalization.blackByPhase = rawrcam::geometry::reorderRggbByCode(black4, cfa);
        anchorParams.normalization.whiteLevel = baseFullMeta.effectiveWhiteLevel * 4.0f;
        anchorParams.whiteBalance = rawrcam::color::collapseRggbToRgb(baseColor.baselineWbRggb);
    }
    const float anchorExposure =
        float(rawrcam::capture::multiframe::linearExposure(baseFullMeta) * 1.0e-6);

    // ---- Merge B (donor): ring frames, anchor alignment, both restore stages off (MergeProcessor::run) ----
    rawr::raw_gpu_pipeline::AndroidBurstCoordinator coordinator;
    struct RunResultHolder {
        rawr::raw_gpu_pipeline::BurstRunResult value{};
    };
    auto initCoordinator = [&](std::uint32_t w, std::uint32_t h, const rawr::raw_merge_common::Config& cfg) {
        coordinator.initialize(context.pd, context.dev, context.qf, submit, w, h, {}, cfg,
                               rawr::raw_gpu_pipeline::MergeAlgorithm::Rexture,
                               rawr::raw_merge_hdrplus_gpu::Config{});
    };

    rawr::raw_merge_common::Config donorMerge{};
    donorMerge.cfa = static_cast<rawr::raw_merge_common::CfaPattern>(cfa);
    {
        const auto& refTextMeta = bundle.frames[donorIdx[donorRef]].metadata;
        applyNoiseSource(refTextMeta, metas[donorIdx[donorRef]], tune, false, donorMerge);
        if (tune.noiseSource == "burst") donorMerge.estimateNoiseFromBurst = true;
        applyRawHotPxFromMetadata(refTextMeta, cfa, donorMerge);
        if (tune.hotPixels) {
            donorMerge.hotPixels = metas[donorIdx[donorRef]].hotPixelMap;
            if (!tune.hotPixelList.empty()) {
                std::ifstream list(tune.hotPixelList);
                if (!list) throw std::invalid_argument("cannot open --hot-pixel-list");
                donorMerge.hotPixels.clear();
                for (std::int32_t v; list >> v;) donorMerge.hotPixels.push_back(v);
            }
        }
    }
    std::vector<rawr::raw_gpu_pipeline::BurstFrame> donorBurst;
    donorBurst.reserve(donorIdx.size());
    for (std::size_t i : donorIdx) {
        rawr::raw_gpu_pipeline::BurstFrame frame{};
        frame.raw = {{bundle.frames[i].frameId, bundle.frames[i].timestampNs, donorW, donorH},
                     images[i].i,
                     images[i].v,
                     VK_FORMAT_R16_UINT,
                     VkDeviceSize(donorW) * donorH * 2u};
        frame.parameters = parameters(metas[i]);
        frame.exposure = float(rawrcam::capture::multiframe::linearExposure(metas[i]) * 1.0e-6);
        donorBurst.push_back(frame);
    }
    coordinator.setRextureDetailRestore(false);
    coordinator.setRextureMovingRestore(false);
    coordinator.setRextureLumaBand0Target(0.0f);
    coordinator.setRextureAlignmentReference(
        rawr::raw_gpu_pipeline::AndroidBurstCoordinator::AlignmentReference{anchor.view, anchorParams, anchorExposure});
    initCoordinator(donorW, donorH, donorMerge);
    const auto donorBegin = Clock::now();
    auto resultB = coordinator.run(donorBurst, static_cast<std::uint32_t>(donorRef));
    const double donorMs = std::chrono::duration<double, std::milli>(Clock::now() - donorBegin).count();
    std::cerr << "hybrid_donor ms=" << donorMs << " frames=" << resultB.frameCount
              << " noise=" << (resultB.noiseEstimated ? 1 : 0) << '\n';

    // Copy Merge B's output and support map out of the arena before the full-size re-init frees it.
    rawr::vk::OwnedImage donor{};
    rawr::vk::OwnedImage support{};
    auto copyOut = [&](VkImage src, const std::vector<std::uint32_t>& extent, VkFormat format,
                       rawr::vk::OwnedImage& dst) {
        if (src == VK_NULL_HANDLE) return;
        dst = rawr::vk::createOwnedImage(context.pd, context.dev, extent[0], extent[1], format,
                                         VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                                             VK_IMAGE_USAGE_TRANSFER_DST_BIT);
        commands.submit(context.q, [&](VkCommandBuffer command) {
            imageBarrier(command, src, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                         VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
            imageBarrier(command, dst.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0,
                         VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                         VK_PIPELINE_STAGE_TRANSFER_BIT);
            VkImageCopy copy{};
            copy.srcSubresource = copy.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            copy.extent = {extent[0], extent[1], 1};
            vkCmdCopyImage(command, src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst.image,
                           VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
            imageBarrier(command, dst.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL,
                         VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                         VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
        });
    };
    copyOut(resultB.output, {donorW, donorH}, VK_FORMAT_R16G16B16A16_SFLOAT, donor);
    if (resultB.supportImage != VK_NULL_HANDLE && resultB.supportExtent.width && resultB.supportExtent.height)
        copyOut(resultB.supportImage, {resultB.supportExtent.width, resultB.supportExtent.height},
                VK_FORMAT_R16_SFLOAT, support);

    // ---- Merge A (full): the full-size frames, Rexture with both restore stages on ----
    rawr::raw_merge_common::Config fullMerge{};
    fullMerge.cfa = static_cast<rawr::raw_merge_common::CfaPattern>(cfa);
    {
        applyNoiseSource(baseFullText, baseFullMeta, tune, false, fullMerge);
        if (tune.noiseSource == "burst") fullMerge.estimateNoiseFromBurst = true;
        if (tune.hotPixels) {
            fullMerge.hotPixels = baseFullMeta.hotPixelMap;
            if (!tune.hotPixelList.empty()) {
                std::ifstream list(tune.hotPixelList);
                if (!list) throw std::invalid_argument("cannot open --hot-pixel-list");
                fullMerge.hotPixels.clear();
                for (std::int32_t v; list >> v;) fullMerge.hotPixels.push_back(v);
            }
        }
    }
    std::vector<rawr::raw_gpu_pipeline::BurstFrame> fullBurst;
    fullBurst.reserve(fullIdx.size());
    // The app builds Merge A's frames from the full base frame's levels and the donor reference's WB
    // (MfsrCaptureJob: collapseRggbToRgb(job->referenceColor.baselineWbRggb)).
    const auto donorRefColor =
        rawrcam::color::deriveFrameColorTransform(metas[donorIdx[donorRef]], rawrcam::color::PreviewColorMode::Auto);
    const auto fullWhiteBalance = rawrcam::color::collapseRggbToRgb(donorRefColor.baselineWbRggb);
    for (std::size_t i : fullIdx) {
        rawr::raw_gpu_pipeline::BurstFrame frame{};
        frame.raw = {{bundle.frames[i].frameId, bundle.frames[i].timestampNs, fullW, fullH},
                     images[i].i,
                     images[i].v,
                     VK_FORMAT_R16_UINT,
                     VkDeviceSize(fullW) * fullH * 2u};
        frame.parameters.normalization.blackByPhase =
            rawrcam::geometry::reorderRggbByCode(baseFullMeta.blackLevelPhysicalRggb, cfa);
        frame.parameters.normalization.whiteLevel = baseFullMeta.effectiveWhiteLevel;
        frame.parameters.whiteBalance = fullWhiteBalance;
        fullBurst.push_back(frame);
    }
    std::cerr << "hybrid_full wb=" << fullWhiteBalance[0] << '/' << fullWhiteBalance[1] << '/'
              << fullWhiteBalance[2] << " (donor_ref_color)\n";
    coordinator.releaseScratch();
    const bool fullDetailRestore = tune.hybridDetailRestore < 0 ? true : tune.hybridDetailRestore != 0;
    const bool fullMovingRestore = tune.hybridMovingRestore < 0 ? true : tune.hybridMovingRestore != 0;
    const float fullLumaBand0 = tune.hybridLumaBand0 < 0.0f ? 0.03f : tune.hybridLumaBand0;
    coordinator.setRextureDetailRestore(fullDetailRestore);
    coordinator.setRextureMovingRestore(fullMovingRestore);
    coordinator.setRextureLumaBand0Target(fullLumaBand0);
    std::cerr << "hybrid_full restore detail=" << fullDetailRestore << " moving=" << fullMovingRestore
              << " luma_band0=" << fullLumaBand0 << '\n';
    initCoordinator(fullW, fullH, fullMerge);
    const auto fullBegin = Clock::now();
    auto resultA = coordinator.run(fullBurst, static_cast<std::uint32_t>(baseFullIndex));
    const double fullMs = std::chrono::duration<double, std::milli>(Clock::now() - fullBegin).count();
    std::cerr << "hybrid_full ms=" << fullMs << " frames=" << resultA.frameCount
              << " noise=" << (resultA.noiseEstimated ? 1 : 0) << '\n';

    // ---- Chroma transfer (donor cell chroma onto the full luma) ----
    float hybridExposureGain = 1.0f;
    if (!tune.hybridNoTransfer) {
        const auto mergedNoise = [](const rawr::raw_gpu_pipeline::BurstRunResult& r, float& a, float& b) {
            if (!r.noiseEstimated) return false;
            const float frames = r.effectiveFrames > 0.0f ? std::max(r.effectiveFrames, 1.0f)
                                                          : float(std::max<std::uint32_t>(r.frameCount, 1u));
            const auto& n = r.estimatedNoise;
            a = 0.25f * (n.slopeBySite[0] + n.slopeBySite[1] + n.slopeBySite[2] + n.slopeBySite[3]) / frames;
            b = 0.25f * (n.offsetBySite[0] + n.offsetBySite[1] + n.offsetBySite[2] + n.offsetBySite[3]) / frames;
            return std::isfinite(a) && a > 0.0f && std::isfinite(b) && b >= 0.0f;
        };
        ct::ChromaTransferGpu transfer;
        transfer.initialize(context.pd, context.dev, context.qf, submit);
        ct::Params tp{};
        tp.donorWidth = donorW;
        tp.donorHeight = donorH;
        tp.fullWidth = fullW;
        tp.fullHeight = fullH;
        tp.eps = 1e-4f;
        tp.supportView = support.view;
        tp.outView = resultA.outputView;
        // Full-merge luma noise model for the noise-aware edge gate.
        float fullA = 0.0f, fullB = 0.0f;
        if (mergedNoise(resultA, fullA, fullB)) {
            tp.fullLumaNoiseA = fullA;
            tp.fullLumaNoiseB = fullB;
        }
        // Donor cell chroma noise model and multi-band coring (MfsrCaptureJob.cpp).
        {
            const auto& dn = resultB.estimatedNoise;
            const float frames = resultB.effectiveFrames > 0.0f
                                     ? std::max(resultB.effectiveFrames, 1.0f)
                                     : float(std::max<std::uint32_t>(resultB.frameCount, 1u));
            constexpr float rho = 0.20f;
            const float cellVarGain = 0.25f * (1.0f + rho) * (1.0f + rho);
            const float inv = cellVarGain / frames;
            constexpr float calR = 1.5f, calG = 1.0f, calB = 1.5f;
            const std::array<float, 3> slope = {dn.slopeBySite[0] * inv * calR,
                                                0.5f * (dn.slopeBySite[1] + dn.slopeBySite[2]) * inv * calG,
                                                dn.slopeBySite[3] * inv * calB};
            const std::array<float, 3> offset = {dn.offsetBySite[0] * inv * calR,
                                                 0.5f * (dn.offsetBySite[1] + dn.offsetBySite[2]) * inv * calG,
                                                 dn.offsetBySite[3] * inv * calB};
            const bool valid = resultB.noiseEstimated && std::isfinite(slope[0]) && std::isfinite(slope[1]) &&
                               std::isfinite(slope[2]) && std::isfinite(offset[0]) && std::isfinite(offset[1]) &&
                               std::isfinite(offset[2]) && (slope[0] > 0.0f || offset[0] > 0.0f) &&
                               (slope[1] > 0.0f || offset[1] > 0.0f) && (slope[2] > 0.0f || offset[2] > 0.0f);
            tp.donorNoiseSlope = slope;
            tp.donorNoiseOffset = offset;
            tp.donorNoiseCorr = rho;
            tp.coreLow = 1.0f;
            tp.coreHigh = 2.0f;
            tp.chromaCore = valid;
            std::cerr << "hybrid_chroma core=" << (tp.chromaCore ? 1 : 0) << " rho=" << rho
                      << " slope=" << slope[0] << '/' << slope[1] << '/' << slope[2] << " offset=" << offset[0] << '/'
                      << offset[1] << '/' << offset[2] << " fullA=" << fullA << " fullB=" << fullB << '\n';
        }
        ct::Result tr{};
        const bool ok = transfer.run(donor.image, donor.view, resultA.output, resultA.outputView, tp, &tr);
        if (!ok) throw std::runtime_error("hybrid_chroma_transfer_failed");
        hybridExposureGain = tr.exposureGain;
        std::cerr << "hybrid_chroma_gain=" << hybridExposureGain << '\n';
    }

    // ---- Multi-band Wiener luma denoise with the DCG donor as prior ----
    if (!tune.hybridNoLuma) {
        const auto mergedNoise = [](const rawr::raw_gpu_pipeline::BurstRunResult& r, float& a, float& b) {
            if (!r.noiseEstimated) return false;
            const float frames = r.effectiveFrames > 0.0f ? std::max(r.effectiveFrames, 1.0f)
                                                          : float(std::max<std::uint32_t>(r.frameCount, 1u));
            const auto& n = r.estimatedNoise;
            a = 0.25f * (n.slopeBySite[0] + n.slopeBySite[1] + n.slopeBySite[2] + n.slopeBySite[3]) / frames;
            b = 0.25f * (n.offsetBySite[0] + n.offsetBySite[1] + n.offsetBySite[2] + n.offsetBySite[3]) / frames;
            return std::isfinite(a) && a > 0.0f && std::isfinite(b) && b >= 0.0f;
        };
        float s50 = 0.0f, b50 = 0.0f, sD = 0.0f, bD = 0.0f;
        if (mergedNoise(resultA, s50, b50) && mergedNoise(resultB, sD, bD)) {
            rawrcam::capture::multiframe::LumaDenoiseGpu luma;
            luma.initialize(context.pd, context.dev, context.qf, submit);
            rawrcam::capture::multiframe::LumaDenoiseGpu::Params lp{};
            lp.width = fullW;
            lp.height = fullH;
            lp.donorWidth = donorW;
            lp.donorHeight = donorH;
            lp.slope50 = s50;
            lp.offset50 = b50;
            lp.slopeD = sD;
            lp.offsetD = bD;
            lp.donorExposureGain = hybridExposureGain;
            lp.tLow = 0.6f;
            lp.tHigh = 1.2f;
            const bool applied = luma.run(resultA.output, resultA.outputView, donor.image, donor.view, lp);
            std::cerr << "hybrid_luma_denoise applied=" << (applied ? 1 : 0) << '\n';
        } else {
            std::cerr << "hybrid_luma_denoise skip=no_noise_model\n";
        }
    }

    // ---- Hybrid luma from demosaic (option B): project the hybrid RGB to CFA, AMaZE it, keep only its luma ----
    if (tune.hybridLumaDemosaic) {
        const auto demBegin = Clock::now();
        rawr::raw_multiframe_output::MultiframeOutputAdapter demAdapter;
        demAdapter.initialize(context.pd, context.dev, context.qf, submit, fullW, fullH);
        // Unity LSC for the internal CFA: resultA is not LSC yet (prepareRgb applies it later). The CFA pattern
        // still has to be set (prepare_packed_cfa maps cells by p.cfa), without sensor clip.
        rawr::raw_multiframe_output::SensorClipParams clipParams{};
        clipParams.cfa = cfa;
        demAdapter.preparePackedCfa(resultA.outputView, 0, 0, {}, clipParams);
        rawr::vk::OwnedImage amazeOut = rawr::vk::createOwnedImage(
            context.pd, context.dev, fullW, fullH, VK_FORMAT_R16G16B16A16_SFLOAT,
            VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT);
        {
            ::amaze::PipelineConfig cfg{};
            cfg.width = fullW;
            cfg.height = fullH;
            cfg.pattern = static_cast<::amaze::BayerPattern>(cfa);
            cfg.inputMode = ::amaze::InputMode::PackedCfaRgba16fImage;
            cfg.tileSlots = 12;
            cfg.halfScratch = false;
            const ::amaze::VulkanContext vc{context.pd, context.dev, context.qf, nullptr, VK_NULL_HANDLE};
            ::amaze::AmazePipeline amaze(vc, raw_demosaic::embeddedAmazeShaders(), cfg);
            ::amaze::PackedCfaImageView in{};
            in.image = demAdapter.rgbImage();
            in.view = demAdapter.rgbView();
            in.format = VK_FORMAT_R16G16B16A16_SFLOAT;
            in.layout = VK_IMAGE_LAYOUT_GENERAL;
            in.width = fullW / 2u;
            in.height = fullH / 2u;
            in.rawWidth = fullW;
            in.rawHeight = fullH;
            in.pattern = cfg.pattern;
            ::amaze::LinearRgbImage out{};
            out.image = amazeOut.image;
            out.view = amazeOut.view;
            out.format = VK_FORMAT_R16G16B16A16_SFLOAT;
            out.layout = VK_IMAGE_LAYOUT_GENERAL;
            out.width = fullW;
            out.height = fullH;
            commands.submit(context.q, [&](VkCommandBuffer command) {
                imageBarrier(command, amazeOut.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, 0,
                             VK_ACCESS_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
                // fullWhiteBalance is the RGB collapse {R, G, B}; AMaZE takes gains relative to green (green = 1),
                // same as AmazeStillProcessor::amazeWhiteBalance on the RGGB quad.
                const float g = fullWhiteBalance[1];
                amaze.record(command, in, out, {fullWhiteBalance[0] / g, 1.0f, fullWhiteBalance[2] / g});
            });
        }
        rawrcam::capture::multiframe::LumaDemosaicGpu swap;
        swap.initialize(context.pd, context.dev, context.qf, submit);
        const bool swapped = swap.run(resultA.output, resultA.outputView, amazeOut.view, fullW, fullH);
        swap.reset();
        if (!swapped) throw std::runtime_error("hybrid_luma_demosaic_swap_failed");
        rawr::vk::destroyOwnedImage(context.dev, amazeOut);
        demAdapter.reset();
        std::cerr << "hybrid_luma_demosaic alg=amaze ms="
                  << std::chrono::duration<double, std::milli>(Clock::now() - demBegin).count() << '\n';
    }

    // ---- Project the final RGB to 16-bit CFA at the base full frame's levels ----
    rawr::raw_multiframe_output::MultiframeOutputAdapter outputAdapter;
    outputAdapter.initialize(context.pd, context.dev, context.qf, submit, fullW, fullH);
    rawr::raw_multiframe_output::CfaProjectionParameters projection{};
    projection.blackByPhase = rawrcam::geometry::reorderRggbByCode(baseFullMeta.blackLevelPhysicalRggb, cfa);
    projection.whiteLevel = baseFullMeta.effectiveWhiteLevel;
    projection.cfa = cfa;
    projection.codeScale = rawr::raw_multiframe_output::sixteenBitCodeScale(projection.whiteLevel);
    projection.sourceIsCfaR32f = false;
    const auto packed = outputAdapter.projectMerged(resultA.output, resultA.outputView, projection);
    std::vector<std::uint16_t> codes(std::size_t(fullW) * fullH);
    for (std::uint32_t y = 0; y < fullH; ++y)
        std::memcpy(codes.data() + std::size_t(y) * fullW,
                    packed.pixels.data() + std::size_t(y) * packed.rowStrideBytes, std::size_t(fullW) * 2u);
    if (!tune.exportMergedDng.empty()) {
        auto refMeta = baseFullMeta;
        for (auto& black : refMeta.blackLevelPhysicalRggb) black *= projection.codeScale;
        refMeta.effectiveWhiteLevel *= projection.codeScale;
        std::filesystem::path file = tune.exportMergedDng;
        if (file.has_parent_path()) std::filesystem::create_directories(file.parent_path());
        writeFrameDng(file, cfa, fullW, fullH, baseFullText, refMeta, codes.data(), 0.0f);
        std::cerr << "merged_dng=" << file.string() << " scale=" << projection.codeScale << '\n';
    }

    // ---- Readback of the final linear RGB (tagged input + optional linear dump) ----
    std::filesystem::create_directories(outputDir);
    const VkDeviceSize outputBytes = VkDeviceSize(fullW) * fullH * 8u;
    auto readback = vktest::mkBuf(context.pd, context.dev, outputBytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                  VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    commands.submit(context.q, [&](VkCommandBuffer command) {
        imageBarrier(command, resultA.output, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                     VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                     VK_PIPELINE_STAGE_TRANSFER_BIT);
        VkBufferImageCopy copy{};
        copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        copy.imageExtent = {fullW, fullH, 1};
        vkCmdCopyImageToBuffer(command, resultA.output, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, readback.b, 1, &copy);
    });
    void* output = nullptr;
    vktest::ck(vkMapMemory(context.dev, readback.m, 0, outputBytes, 0, &output), "map hybrid output");
    writeOfflineInput(outputDir, path, cfa, fullW, fullH, baseFullMeta, output, tune.suffix);
    if (tune.dumpLinear) {
        const auto linearPath = outputDir / (std::filesystem::path(path).stem().string() +
                                             (tune.suffix.empty() ? "" : "." + tune.suffix) + ".linear.rgba16f");
        std::ofstream linear(linearPath, std::ios::binary | std::ios::trunc);
        linear.write(static_cast<const char*>(output), static_cast<std::streamsize>(outputBytes));
        if (!linear) throw std::runtime_error("cannot write " + linearPath.string());
    }
    if (tune.dumpDonor && donor.image != VK_NULL_HANDLE) {
        const VkDeviceSize donorBytes = VkDeviceSize(donorW) * donorH * 8u;
        auto donorReadback = vktest::mkBuf(context.pd, context.dev, donorBytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                           VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        commands.submit(context.q, [&](VkCommandBuffer command) {
            imageBarrier(command, donor.image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                         VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
            VkBufferImageCopy copy{};
            copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            copy.imageExtent = {donorW, donorH, 1};
            vkCmdCopyImageToBuffer(command, donor.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, donorReadback.b, 1,
                                   &copy);
            imageBarrier(command, donor.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL,
                         VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
        });
        void* donorMapped = nullptr;
        vktest::ck(vkMapMemory(context.dev, donorReadback.m, 0, donorBytes, 0, &donorMapped), "map donor output");
        const auto donorPath = outputDir / (std::filesystem::path(path).stem().string() +
                                            (tune.suffix.empty() ? "" : "." + tune.suffix) + ".donor.linear.rgba16f");
        std::ofstream donorOut(donorPath, std::ios::binary | std::ios::trunc);
        donorOut.write(static_cast<const char*>(donorMapped), static_cast<std::streamsize>(donorBytes));
        if (!donorOut) throw std::runtime_error("cannot write " + donorPath.string());
        vkUnmapMemory(context.dev, donorReadback.m);
        vktest::delBuf(context.dev, donorReadback);
    }
    vkUnmapMemory(context.dev, readback.m);
    vktest::delBuf(context.dev, readback);

    coordinator.reset();
    outputAdapter.reset();
    decoder.reset();
    for (auto& image : images) vktest::delImg(context.dev, image);
    vktest::delBuf(context.dev, packetBuffer);
    rawr::vk::destroyOwnedImage(context.dev, anchor);
    rawr::vk::destroyOwnedImage(context.dev, donor);
    rawr::vk::destroyOwnedImage(context.dev, support);
    commands.reset();
    vktest::delCtx(context);
    return 0;
}

int replay(const std::string& path, const std::filesystem::path& outputDir, TuneOpts tune) {    const auto loadBegin = Clock::now();
    const bool isSynthetic = path.rfind("synthetic:", 0) == 0;
    const bool isRawburst = path.rfind("rawburst:", 0) == 0;
    const bool isDng = path.rfind("dng:", 0) == 0;
    const bool isRawPixels = isSynthetic || isRawburst || isDng;
    auto bundle = isSynthetic  ? synthetic::burst(path)
                  : isRawburst ? rawburstBundle(path)
                  : isDng      ? dngBundle(path)
                               : rawr::zsl_container::readBundle(path);
    const double loadMs = std::chrono::duration<double, std::milli>(Clock::now() - loadBegin).count();
    // Hybrid Rexture bundle: donor (ring) frames plus the full-size (detail) frames in one file. Frames carry rawrHybridRole.
    {
        bool hasFullRole = false, hasDonorRole = false, incomplete = false;
        for (const auto& frame : bundle.frames) {
            const auto role = tsv(frame.metadata, "rawrHybridRole");
            if (role == "full") hasFullRole = true;
            else if (role == "donor") hasDonorRole = true;
            if (!tsv(frame.metadata, "rawrHybridIncomplete").empty()) incomplete = true;
        }
        if (hasFullRole && hasDonorRole) return replayHybrid(path, std::move(bundle), outputDir, std::move(tune));
        if (incomplete) std::cerr << "hybrid_warn=incomplete_bundle_donor_only\n";
    }
    if (bundle.frames.size() < 2) throw std::runtime_error("bundle needs at least two frames");
    const auto width = bundle.frames.front().width;
    const auto height = bundle.frames.front().height;
    for (const auto& frame : bundle.frames)
        if (frame.width != width || frame.height != height) throw std::runtime_error("mixed frame geometry");

    auto context = vktest::ctx();
    std::cerr << "device=" << context.prop.deviceName
              << " shared_kb=" << (context.prop.limits.maxComputeSharedMemorySize / 1024u)
              << " max_invocations=" << context.prop.limits.maxComputeWorkGroupInvocations
              << " input=" << path << " frames=" << bundle.frames.size()
              << " geometry=" << width << 'x' << height << " cfa=" << bundle.cfa << '\n';
    Commands commands(context);
    rawr::zsl_codec::VulkanDecoder decoder;
    decoder.initialize(context.dev);

    std::size_t maxPacket = 0;
    for (const auto& frame : bundle.frames) maxPacket = std::max(maxPacket, frame.gpuPacket.size());
    auto packetBuffer = vktest::mkBuf(context.pd, context.dev, maxPacket, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                                      VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    std::vector<vktest::Img> images;
    images.reserve(bundle.frames.size());
    std::vector<rawr::raw_gpu_pipeline::BurstFrame> burst;
    std::vector<rawrcam::metadata::FrameMetadataSnapshot> metadata;
    burst.reserve(bundle.frames.size());
    metadata.reserve(bundle.frames.size());

    const auto decodeBegin = Clock::now();
    for (auto& frame : bundle.frames) {
        images.push_back(vktest::mkImg(context.pd, context.dev, width, height, VK_FORMAT_R16_UINT,
                                      VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT));
        void* mapped = nullptr;
        vktest::ck(vkMapMemory(context.dev, packetBuffer.m, 0, frame.gpuPacket.size(), 0, &mapped), "map packet");
        std::memcpy(mapped, frame.gpuPacket.data(), frame.gpuPacket.size());
        vkUnmapMemory(context.dev, packetBuffer.m);
        decoder.beginBatch();
        auto& image = images.back();
        commands.submit(context.q, [&](VkCommandBuffer command) {
            imageBarrier(command, image.i, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, 0,
                         VK_ACCESS_SHADER_WRITE_BIT, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                         VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
            rawr::zsl_codec::DecodePacket packet{packetBuffer.b,
                                                 frame.gpuPacket.size(),
                                                 frame.width,
                                                 frame.height,
                                                 frame.tilesX,
                                                 frame.tilesY,
                                                 frame.streams,
                                                 frame.tableBytes,
                                                 frame.payloadBytes};
            if (isRawPixels) {
                imageBarrier(command, image.i, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                             VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
                             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
                VkBufferImageCopy copy{};
                copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}; copy.imageExtent = {width, height, 1};
                vkCmdCopyBufferToImage(command, packetBuffer.b, image.i, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
                imageBarrier(command, image.i, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL,
                             VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                             VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
            } else decoder.record(command, packet, image.v);
        });
        rawr::zsl_ring::GpuRawImageView raw{{frame.frameId, frame.timestampNs, width, height},
                                            image.i,
                                            image.v,
                                            VK_FORMAT_R16_UINT,
                                            VkDeviceSize(width) * height * 2u};
        metadata.push_back(frameMetadata(frame.metadata));
        burst.push_back({raw, parameters(metadata.back())});
        burst.back().exposure = float(rawrcam::capture::multiframe::linearExposure(metadata.back()) * 1.0e-6);
        std::vector<std::uint8_t>().swap(frame.gpuPacket);
    }
    const double decodeMs = std::chrono::duration<double, std::milli>(Clock::now() - decodeBegin).count();
    if (tune.duplicateMiddle) {
        const std::size_t mid = images.size() / 2;
        commands.submit(context.q, [&](VkCommandBuffer command) {
            for (std::size_t fi = 0; fi < images.size(); ++fi) {
                if (fi == mid) continue;
                VkImageCopy copy{};
                copy.srcSubresource = copy.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
                copy.extent = {width, height, 1};
                vkCmdCopyImage(command, images[mid].i, VK_IMAGE_LAYOUT_GENERAL, images[fi].i, VK_IMAGE_LAYOUT_GENERAL, 1, &copy);
            }
            VkMemoryBarrier barrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER, nullptr, VK_ACCESS_TRANSFER_WRITE_BIT,
                                    VK_ACCESS_SHADER_READ_BIT};
            vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1,
                                 &barrier, 0, nullptr, 0, nullptr);
        });
        std::cerr << "diagnostic=duplicate_middle frame=" << mid << '\n';
    }

    rawr::raw_merge_common::Config merge{};
    merge.cfa = static_cast<rawr::raw_merge_common::CfaPattern>(bundle.cfa);
    const auto referenceText = tsv(bundle.frames.front().metadata, "rawrReferenceIndex");
    std::size_t originalRef = referenceText.empty() ? burst.size() / 2 : std::stoul(referenceText);
    // Device-computed per-frame scores, when the bundle carries them (new
    // Sharpest captures). Empty for old bundles and Middle-mode captures.
    const auto storedScores = [&]() {
        std::vector<float> out;
        for (auto& frame : bundle.frames) {
            const auto text = tsv(frame.metadata, "sharpnessScore");
            if (text.empty()) return std::vector<float>{};
            try {
                out.push_back(std::stof(text));
            } catch (...) {
                return std::vector<float>{};
            }
        }
        if (out.size() != burst.size()) return std::vector<float>{};
        return out;
    }();
    const auto middleIndex = static_cast<std::uint32_t>(burst.size() / 2);
    if (tune.reference == "middle") {
        originalRef = burst.size() / 2;
        std::cerr << "reference_source=middle_override ref=" << originalRef << '\n';
    } else if (tune.reference == "sharpest") {
        // Offline parity via the native reference scorer (same formula as
        // the on-device GPU path). Read back each decoded RAW16 once; fine
        // for an offline tool.
        const VkDeviceSize rawBytes = VkDeviceSize(width) * height * 2u;
        auto scoreReadback =
            vktest::mkBuf(context.pd, context.dev, rawBytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                          VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        const auto pattern = bundle.cfa <= 3u ? static_cast<raw_sharpness::BayerPattern>(bundle.cfa)
                                              : raw_sharpness::BayerPattern::RGGB;
        std::vector<float> sharpScores;
        sharpScores.reserve(images.size());
        for (std::size_t fi = 0; fi < images.size(); ++fi) {
            commands.submit(context.q, [&](VkCommandBuffer command) {
                imageBarrier(command, images[fi].i, VK_IMAGE_LAYOUT_GENERAL,
                             VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_SHADER_WRITE_BIT,
                             VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                             VK_PIPELINE_STAGE_TRANSFER_BIT);
                VkBufferImageCopy copy{};
                copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
                copy.imageExtent = {width, height, 1};
                vkCmdCopyImageToBuffer(command, images[fi].i, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                       scoreReadback.b, 1, &copy);
            });
            void* mapped = nullptr;
            vktest::ck(vkMapMemory(context.dev, scoreReadback.m, 0, rawBytes, 0, &mapped), "map score raw");
            const float score = raw_sharpness::reference::scoreCpu(static_cast<const std::uint8_t*>(mapped),
                                                                  width, height, pattern, 65535.f);
            vkUnmapMemory(context.dev, scoreReadback.m);
            std::cerr << "sharpness frame=" << fi << " score=" << score << '\n';
            sharpScores.push_back(score);
        }
        vktest::delBuf(context.dev, scoreReadback);
        const std::size_t best =
            raw_sharpness::reference::selectSharpest(sharpScores, middleIndex);
        if (sharpScores[best] > 0.f) originalRef = best;
        std::cerr << "reference_source=sharpest recomputed ref=" << originalRef << " score=" << sharpScores[best]
                  << '\n';
        if (!storedScores.empty()) {
            const std::size_t deviceBest =
                raw_sharpness::reference::selectSharpest(storedScores, middleIndex);
            std::cerr << "reference_device ref=" << deviceBest << " score=" << storedScores[deviceBest]
                      << " match=" << (deviceBest == originalRef ? 1 : 0) << '\n';
        }
    } else if (!storedScores.empty()) {
        // Exact on-device decision, ties included: the bundle carries the
        // device-computed per-frame scores.
        const std::size_t best = raw_sharpness::reference::selectSharpest(storedScores, middleIndex);
        if (best < burst.size()) {
            if (best != originalRef) {
                std::cerr << "reference_note=stored-scores override recorded-index " << originalRef << "->" << best
                          << '\n';
            }
            originalRef = best;
        }
        std::cerr << "reference_source=recorded_scores ref=" << originalRef << '\n';
    } else {
        std::cerr << "reference_source=recorded_index ref=" << originalRef << '\n';
    }
    if (originalRef >= burst.size()) throw std::invalid_argument("RZSL: reference index out of range");
    applyNoiseSource(bundle.frames[originalRef].metadata, metadata[originalRef], tune, isSynthetic, merge);
    if (!isRawPixels) applyRawHotPxFromMetadata(bundle.frames[originalRef].metadata, bundle.cfa, merge);
    // Frame flags the app attaches to every Rexture frame (hybrid Rexture only for now). CLI flags win.
    if (!isRawPixels) {
        if (tune.rextureDetailRestoreFlag < 0) {
            if (const auto detail = tsv(bundle.frames[originalRef].metadata, "rawrRextureDetailRestore");
                !detail.empty())
                tune.rextureDetailRestore = std::stoi(detail) != 0;
        }
        if (tune.rextureMovingRestoreFlag < 0) {
            if (const auto moving = tsv(bundle.frames[originalRef].metadata, "rawrRextureMovingRestore");
                !moving.empty())
                tune.rextureMovingRestore = std::stoi(moving) != 0;
        }
    }
    if (tune.hotPixels) {
        // Sensor hot-pixel map of the reference frame (recorded by newer dumps).
        std::istringstream hot(tsv(bundle.frames[originalRef].metadata, "hotPixelMap"));
        for (std::int32_t v; hot >> v;) merge.hotPixels.push_back(v);
        if (!tune.hotPixelList.empty()) {
            std::ifstream list(tune.hotPixelList);
            if (!list) throw std::invalid_argument("cannot open --hot-pixel-list");
            merge.hotPixels.clear();
            for (std::int32_t v; list >> v;) merge.hotPixels.push_back(v);
        }
        std::cerr << "hot_pixels=" << merge.hotPixels.size() / 2 << '\n';
    }
    // burst: fit the profile from the frames themselves (recorded stays as fallback).
    if (tune.noiseSource == "burst") merge.estimateNoiseFromBurst = true;
    // Frame slicing centered on reference (app uses middle or sharpest).
    // Keeps reference identical, only changes how many companions merge.
    std::vector<rawr::raw_gpu_pipeline::BurstFrame> runFrames = burst;
    std::uint32_t runRef = static_cast<std::uint32_t>(originalRef);
    std::uint32_t metaRef = runRef;
    int useFrames = static_cast<int>(burst.size());
    if (tune.maxFrames >= 4 && tune.maxFrames < static_cast<int>(burst.size())) {
        useFrames = tune.maxFrames;
        const int total = static_cast<int>(burst.size());
        const int refOrig = static_cast<int>(originalRef);
        int start = refOrig - useFrames / 2;
        if (start < 0) start = 0;
        if (start + useFrames > total) start = total - useFrames;
        runFrames.assign(burst.begin() + start, burst.begin() + start + useFrames);
        runRef = static_cast<std::uint32_t>(refOrig - start);
        metaRef = static_cast<std::uint32_t>(refOrig);
    }
    rawr::raw_gpu_pipeline::AndroidBurstCoordinator coordinator;
    if (std::getenv("RAWR_WARMUP") != nullptr) {
        // Exercise the app's pre-warm path: pipelines now, arena in initialize().
        const auto warmBegin = Clock::now();
        coordinator.warmPipelines(context.pd, context.dev, context.qf);
        const double warmMs = std::chrono::duration<double, std::milli>(Clock::now() - warmBegin).count();
        std::cerr << "warmup_ms=" << warmMs << '\n';
    }
    std::unique_ptr<stagedump::StageDump> stageDump;
    if (!tune.dumpStages.empty()) {
        if (tune.mergeAlgorithm != "rexture") throw std::invalid_argument("--dump-stages needs --merge rexture");
        stageDump = std::make_unique<stagedump::StageDump>(
            context, tune.dumpStages, [&](const stagedump::StageDump::Record& record) { commands.submit(context.q, record); });
        if (tune.dumpStagesProbe) coordinator.setRextureProbe(stagedump::makeRextureProbe(*stageDump, tune.injectFlow));
        else coordinator.setRextureObserver(stagedump::makeRextureObserver(*stageDump, tune.injectFlow));
    }
    coordinator.setRextureDetailRestore(tune.rextureDetailRestore);
    coordinator.setRextureMovingRestore(tune.rextureMovingRestore);
    coordinator.initialize(context.pd, context.dev, context.qf,
                           [&](const VkSubmitInfo& info, VkFence fence) {
                               vktest::ck(vkQueueSubmit(context.q, 1, &info, fence), "burst queue submit");
                           },
                           width, height, {}, merge,
                           tune.mergeAlgorithm == "rexture" ? rawr::raw_gpu_pipeline::MergeAlgorithm::Rexture
                                                            : rawr::raw_gpu_pipeline::MergeAlgorithm::HdrPlusFrequency,
                           tune.hdrplus);
    auto result = coordinator.run(runFrames, runRef);
    if (stageDump) stageDump->finish();
    const auto reportRun = [&](int iteration) {
        const auto& t = result.timings;
        std::cerr << "benchmark iteration=" << iteration << " total_ms=" << t.totalMs
                  << " merge_ms=" << t.mergeTotalMs() << " reference_ms=" << t.referencePrepareMs
                  << " prepare_ms=" << t.companionPrepareMs << " alignment_ms=" << t.alignmentMs
                  << " accumulation_ms=" << t.accumulationMs << " finalize_ms=" << t.finalizeMs
                  << " submissions=" << result.submissionCount << '\n';
    };
    reportRun(0);
    for (int iteration = 1; iteration < tune.repeat; ++iteration) {
        result = coordinator.run(runFrames, runRef);
        reportRun(iteration);
    }
    if (!tune.exportMergedDng.empty()) {
        // The app's merged-DNG path: project_cfa_u16 from the R32F CFA plane
        // with the 16-bit code scale, black/white tags scaled to match.
        if (!result.cfaImage) throw std::invalid_argument("--export-merged-dng requires an HDR+ merge");
        rawr::raw_multiframe_output::MultiframeOutputAdapter adapter;
        adapter.initialize(context.pd, context.dev, context.qf,
                           [&](const VkSubmitInfo& info, VkFence fence) {
                               vktest::ck(vkQueueSubmit(context.q, 1, &info, fence), "projection submit");
                           },
                           width, height);
        rawr::raw_multiframe_output::CfaProjectionParameters projection{};
        auto refMeta = metadata[metaRef];
        projection.blackByPhase = rawrcam::geometry::reorderRggbByCode(refMeta.blackLevelPhysicalRggb, bundle.cfa);
        projection.whiteLevel = refMeta.effectiveWhiteLevel;
        projection.cfa = bundle.cfa;
        projection.codeScale = rawr::raw_multiframe_output::sixteenBitCodeScale(projection.whiteLevel);
        projection.sourceIsCfaR32f = true;
        const auto packed = adapter.projectMerged(result.cfaImage, result.cfaView, projection);
        std::vector<std::uint16_t> codes(std::size_t(width) * height);
        for (std::uint32_t y = 0; y < height; ++y)
            std::memcpy(codes.data() + std::size_t(y) * width, packed.pixels.data() + std::size_t(y) * packed.rowStrideBytes,
                        std::size_t(width) * 2u);
        for (auto& black : refMeta.blackLevelPhysicalRggb) black *= projection.codeScale;
        refMeta.effectiveWhiteLevel *= projection.codeScale;
        const float liftEv = 0.0f;
        std::filesystem::path file = tune.exportMergedDng;
        if (file.has_parent_path()) std::filesystem::create_directories(file.parent_path());
        writeFrameDng(file, bundle.cfa, width, height, bundle.frames[metaRef].metadata, refMeta, codes.data(),
                      liftEv);
        std::cerr << "merged_dng=" << file.string() << " scale=" << projection.codeScale << " lift_ev=" << liftEv
                  << '\n';
    }
    if (tune.dumpCfa) {
        std::filesystem::create_directories(outputDir);
        if (!result.cfaImage) throw std::invalid_argument("--dump-cfa requires an HDR+ merge");
        const VkDeviceSize bytes = VkDeviceSize(width) * height * sizeof(float);
        auto buf = vktest::mkBuf(context.pd, context.dev, bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        commands.submit(context.q, [&](VkCommandBuffer command) {
            imageBarrier(command, result.cfaImage, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                         VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         VK_PIPELINE_STAGE_TRANSFER_BIT);
            VkBufferImageCopy copy{};
            copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            copy.imageExtent = {width, height, 1};
            vkCmdCopyImageToBuffer(command, result.cfaImage, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buf.b, 1, &copy);
        });
        void* mapped = nullptr;
        vktest::ck(vkMapMemory(context.dev, buf.m, 0, bytes, 0, &mapped), "map CFA");
        const auto dest = outputDir / (std::filesystem::path(path).stem().string() +
            (tune.suffix.empty() ? "" : "." + tune.suffix) + ".cfa.f32");
        std::ofstream file(dest, std::ios::binary);
        file.write(static_cast<const char*>(mapped), static_cast<std::streamsize>(bytes));
        if (!file) throw std::runtime_error("cannot write " + dest.string());
        std::cerr << "cfa_hash=0x" << std::hex << fnv1a(mapped, static_cast<std::size_t>(bytes)) << std::dec << '\n';
        vkUnmapMemory(context.dev, buf.m);
        vktest::delBuf(context.dev, buf);
    }
    if (result.effectiveFrames > 0.0f) std::cerr << "effective_frames=" << result.effectiveFrames << " of " << result.frameCount << '\n';
    if (merge.estimateNoiseFromBurst) {
        const auto& n = result.estimatedNoise;
        std::cerr << "noise_burst estimated=" << (result.noiseEstimated ? 1 : 0)
                  << " ms=" << result.timings.noiseEstimateMs << " slope=" << n.slopeBySite[0] << ','
                  << n.slopeBySite[1] << ',' << n.slopeBySite[2] << ',' << n.slopeBySite[3]
                  << " offset=" << n.offsetBySite[0] << ',' << n.offsetBySite[1] << ',' << n.offsetBySite[2]
                  << ',' << n.offsetBySite[3] << '\n';
    }

    if (tune.nativeRgb >= 0) {
        // The app's Rexture native-RGB JPEG input: prepareRgb (no lens shading here) with the site-chroma rebuild.
        rawr::raw_multiframe_output::MultiframeOutputAdapter adapter;
        const std::uint32_t ow = result.outputExtent.width, oh = result.outputExtent.height;
        adapter.initialize(context.pd, context.dev, context.qf,
                           [&](const VkSubmitInfo& info, VkFence fence) {
                               vktest::ck(vkQueueSubmit(context.q, 1, &info, fence), "native rgb submit");
                           },
                           ow, oh);
        const auto color = rawrcam::color::deriveFrameColorTransform(metadata[metaRef], rawrcam::color::PreviewColorMode::Auto);
        const auto wb = rawrcam::color::collapseRggbToRgb(color.baselineWbRggb);
        rawr::raw_multiframe_output::SiteChromaParams site{};
        site.enabled = tune.nativeRgb != 0;
        site.cfa = bundle.cfa;
        site.whiteBalanceR = wb[0] / wb[1];
        site.whiteBalanceB = wb[2] / wb[1];
        if (result.noiseEstimated) {   // as the app: burst noise fit / merged frames
            const float frames = result.effectiveFrames > 0.0f ? std::max(result.effectiveFrames, 1.0f)
                                                               : float(std::max<std::uint32_t>(result.frameCount, 1u));
            const auto& n = result.estimatedNoise;
            site.noiseSlope = .25f * (n.slopeBySite[0] + n.slopeBySite[1] + n.slopeBySite[2] + n.slopeBySite[3]) / frames;
            site.noiseOffset = .25f * (n.offsetBySite[0] + n.offsetBySite[1] + n.offsetBySite[2] + n.offsetBySite[3]) / frames;
        }
        const auto t0 = std::chrono::steady_clock::now();
        adapter.prepareRgb(result.outputView, 0, 0, {}, {}, site);
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        const VkDeviceSize bytes = VkDeviceSize(ow) * oh * 8u;
        auto buf = vktest::mkBuf(context.pd, context.dev, bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                 VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        commands.submit(context.q, [&](VkCommandBuffer command) {
            imageBarrier(command, adapter.rgbImage(), VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                         VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         VK_PIPELINE_STAGE_TRANSFER_BIT);
            VkBufferImageCopy copy{};
            copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            copy.imageExtent = {ow, oh, 1};
            vkCmdCopyImageToBuffer(command, adapter.rgbImage(), VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buf.b, 1, &copy);
        });
        void* mapped = nullptr;
        vktest::ck(vkMapMemory(context.dev, buf.m, 0, bytes, 0, &mapped), "map native rgb");
        std::filesystem::create_directories(outputDir);
        const auto dest = outputDir / (std::filesystem::path(path).stem().string() +
                                       (tune.suffix.empty() ? "" : "." + tune.suffix) + ".native.linear.rgba16f");
        std::ofstream file(dest, std::ios::binary | std::ios::trunc);
        file.write(static_cast<const char*>(mapped), static_cast<std::streamsize>(bytes));
        std::cerr << "native_rgb site=" << tune.nativeRgb << " noise=" << site.noiseSlope << ',' << site.noiseOffset << " prepare_ms=" << ms << " hash=0x" << std::hex
                  << fnv1a(mapped, static_cast<std::size_t>(bytes)) << std::dec << '\n';
        vkUnmapMemory(context.dev, buf.m);
        vktest::delBuf(context.dev, buf);
    }
    const VkDeviceSize outputBytes = VkDeviceSize(result.outputExtent.width) * result.outputExtent.height * 8u;
    auto readback = vktest::mkBuf(context.pd, context.dev, outputBytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                 VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    commands.submit(context.q, [&](VkCommandBuffer command) {
        imageBarrier(command, result.output, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                     VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                     VK_PIPELINE_STAGE_TRANSFER_BIT);
        VkBufferImageCopy copy{};
        copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        copy.imageExtent = {result.outputExtent.width, result.outputExtent.height, 1};
        vkCmdCopyImageToBuffer(command, result.output, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, readback.b, 1, &copy);
    });
    void* output = nullptr;
    vktest::ck(vkMapMemory(context.dev, readback.m, 0, outputBytes, 0, &output), "map output");
    const auto hash = fnv1a(output, static_cast<std::size_t>(outputBytes));
    std::size_t nonzero = 0;
    for (std::size_t i = 0; i < static_cast<std::size_t>(outputBytes); ++i)
        nonzero += static_cast<const std::uint8_t*>(output)[i] != 0;
    writeOfflineInput(outputDir, path, bundle.cfa, result.outputExtent.width, result.outputExtent.height,
                      metadata[metaRef], output, tune.suffix);
    if (tune.dumpLinear) {
        const auto linearPath = outputDir / (std::filesystem::path(path).stem().string() +
            (tune.suffix.empty() ? "" : "." + tune.suffix) + ".linear.rgba16f");
        std::ofstream linear(linearPath, std::ios::binary | std::ios::trunc);
        linear.write(static_cast<const char*>(output), static_cast<std::streamsize>(outputBytes));
        if (!linear) throw std::runtime_error("cannot write " + linearPath.string());
    }
    if (isSynthetic && path != "synthetic:dark") {  // synthetic:dark's truth is the constant synthetic::kDarkRgb
        const auto truthPath = outputDir / (std::filesystem::path(path).stem().string() +
            "." + tune.suffix + ".truth.rgb32f");
        std::ofstream truth(truthPath, std::ios::binary);
        for (unsigned y = 0; y < result.outputExtent.height; ++y) for (unsigned x = 0; x < result.outputExtent.width; ++x) {
            const auto rgb = synthetic::sample(float(x),
                float(y), path == "synthetic:flat");
            truth.write(reinterpret_cast<const char*>(rgb.data()), sizeof(rgb));
        }
    }
    vkUnmapMemory(context.dev, readback.m);

    if (tune.dumpBase) {
        // Read back the decoded reference RAW16 for a fair base-vs-merged pair
        // through the identical offline demosaic/tonemap.
        const std::uint32_t baseIdx = metaRef;
        const VkDeviceSize rawBytes = VkDeviceSize(width) * height * 2u;
        auto rawReadback = vktest::mkBuf(context.pd, context.dev, rawBytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                         VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        commands.submit(context.q, [&](VkCommandBuffer command) {
            imageBarrier(command, images[baseIdx].i, VK_IMAGE_LAYOUT_GENERAL,
                         VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_SHADER_WRITE_BIT,
                         VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         VK_PIPELINE_STAGE_TRANSFER_BIT);
            VkBufferImageCopy copy{};
            copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            copy.imageExtent = {width, height, 1};
            vkCmdCopyImageToBuffer(command, images[baseIdx].i, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                   rawReadback.b, 1, &copy);
        });
        void* rawMapped = nullptr;
        vktest::ck(vkMapMemory(context.dev, rawReadback.m, 0, rawBytes, 0, &rawMapped), "map base raw");
        writeBaseOfflineInput(outputDir, path, bundle.cfa, width, height, metadata[baseIdx],
                              static_cast<const std::uint16_t*>(rawMapped));
        vkUnmapMemory(context.dev, rawReadback.m);
        vktest::delBuf(context.dev, rawReadback);
    }

    if (tune.dumpAllSingles) {
        // Dump every decoded frame as a single-frame tagged input (same
        // layout as merged/base) so offline Python can rank per-frame
        // sharpness and the merge can be compared against the sharpest
        // single input. Uses each frame's own metadata for WB/color.
        const VkDeviceSize rawBytes = VkDeviceSize(width) * height * 2u;
        auto rawReadback = vktest::mkBuf(context.pd, context.dev, rawBytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                         VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        for (std::size_t fi = 0; fi < images.size(); ++fi) {
            commands.submit(context.q, [&](VkCommandBuffer command) {
                imageBarrier(command, images[fi].i, VK_IMAGE_LAYOUT_GENERAL,
                             VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_SHADER_WRITE_BIT,
                             VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                             VK_PIPELINE_STAGE_TRANSFER_BIT);
                VkBufferImageCopy copy{};
                copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
                copy.imageExtent = {width, height, 1};
                vkCmdCopyImageToBuffer(command, images[fi].i, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                       rawReadback.b, 1, &copy);
            });
            // After the first copy the image is in TRANSFER_SRC_OPTIMAL; move
            // it back to GENERAL so the next iteration's barrier (which
            // expects GENERAL) and the later merge see a defined layout.
            commands.submit(context.q, [&](VkCommandBuffer command) {
                imageBarrier(command, images[fi].i, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                             VK_IMAGE_LAYOUT_GENERAL, VK_ACCESS_TRANSFER_READ_BIT,
                             VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
            });
            void* rawMapped = nullptr;
            vktest::ck(vkMapMemory(context.dev, rawReadback.m, 0, rawBytes, 0, &rawMapped), "map single raw");
            char stemBuf[32];
            std::snprintf(stemBuf, sizeof(stemBuf), "single%02zu", fi);
            std::string tag = ":single" + std::to_string(fi);
            writeBaseOfflineInput(outputDir, path, bundle.cfa, width, height, metadata[fi],
                                  static_cast<const std::uint16_t*>(rawMapped), stemBuf, tag);
            if (!tune.exportDng.empty()) {
                std::filesystem::path dir = tune.exportDng;
                std::filesystem::create_directories(dir);
                char name[32];
                std::snprintf(name, sizeof(name), "frame_%02zu.dng", fi);
                writeFrameDng(dir / name, bundle.cfa, width, height, bundle.frames[fi].metadata, metadata[fi],
                              static_cast<const std::uint16_t*>(rawMapped));
                if (fi == 0) std::ofstream(dir / "ref.txt") << metaRef << '\n';
            }
            if (tune.dumpRaw16) {
                const auto rawPath = outputDir / (std::filesystem::path(path).stem().string() + "." + stemBuf + ".raw16");
                std::ofstream rawOut(rawPath, std::ios::binary | std::ios::trunc);
                rawOut.write(static_cast<const char*>(rawMapped), static_cast<std::streamsize>(rawBytes));
                if (!rawOut) throw std::runtime_error("cannot write " + rawPath.string());
            }
            vkUnmapMemory(context.dev, rawReadback.m);
        }
        vktest::delBuf(context.dev, rawReadback);
    }

    const auto& t = result.timings;
    std::cout << std::fixed << std::setprecision(3)
              << "RESULT input=" << path << " suffix=" << tune.suffix << " merge=" << tune.mergeAlgorithm
              << " frames=" << result.frameCount << " requested=" << useFrames
              << " load_ms=" << loadMs
              << " decode_ms=" << decodeMs << " init_ms=" << t.initializeMs << " ref_prepare_ms="
              << t.referencePrepareMs << " ref_stats_ms=" << t.referenceStatsMs << " companion_prepare_ms="
              << t.companionPrepareMs << " alignment_ms=" << t.alignmentMs << " kernel_stats_ms="
              << t.kernelStatsMs << " robustness_ms=" << t.robustnessMs << " accumulation_ms="
              << t.accumulationMs << " finalize_ms=" << t.finalizeMs << " merge_total_ms=" << t.mergeTotalMs()
              << " total_ms=" << t.totalMs << " submissions=" << result.submissionCount << " image_mib="
              << (double(result.physicalImageBytes) / 1048576.0) << " buffer_mib="
              << (double(result.physicalBufferBytes) / 1048576.0) << " nonzero_bytes=" << nonzero
              << " hash=0x" << std::hex << hash << std::dec << '\n';

    vktest::delBuf(context.dev, readback);
    coordinator.reset();
    decoder.reset();
    for (auto& image : images) vktest::delImg(context.dev, image);
    vktest::delBuf(context.dev, packetBuffer);
    commands.reset();
    vktest::delCtx(context);
    return nonzero == 0 ? 3 : 0;
}
}  // namespace

int main(int argc, char** argv) {
    const std::string usage =
        std::string("usage: ") + argv[0] +
        " --output-dir DIR"
        " [--dump-linear] [--native-rgb 0|1] [--dump-cfa] [--repeat N] [--noise-source recorded|camera2|legacy|calibrated|burst]"
        " [--cal-profile FILE]"
         " [--max-frames I] [--rexture-detail-restore 0|1] [--rexture-moving 0|1] [--hybrid-no-transfer] [--hybrid-no-luma] [--dump-donor] [--suffix STR] [--dump-base] [--dump-all-singles] [--dump-raw16] [--export-dng DIR] [--export-merged-dng FILE] [--merge rexture|hdrplus-freq] [--rexture-strip-rows N] [--hdrplus-strength F] [--hdrplus-tile 16|32] [--hdrplus-search 32|64|128] [--hdrplus-faithful] [--affine-deadzone F] [--affine-softness F] [--affine-isotropic] [--fallback-chroma GAIN] [--fallback-luma GAIN] [--fallback-max-sigma PX] [--no-hot-pixels] [--hot-pixel-list FILE]"
         " [--reference recorded|middle|sharpest|darkest] INPUT [INPUT2 ...]\n"
         "  INPUT: FILE.rzsl | DNG_DIR or dng:DNG_DIR (every *.dng, name-sorted, is one burst)"
         " | rawburst:DIR | synthetic:{shifted,static,flat,motion,dark}";
    try {
        std::filesystem::path outputDir;
        for (int i = 1; i < argc; ++i) {
            const std::string a = argv[i];
            if (a == "--output-dir" && i + 1 < argc) outputDir = argv[++i];
        }
        if (outputDir.empty()) {
            std::cerr << usage << '\n';
            return 2;
        }
        TuneOpts tune;
        std::vector<std::string> inputs;
        for (int i = 1; i < argc; ++i) {
            const std::string a = argv[i];
            auto need = [&](const char* what) {
                if (i + 1 >= argc) throw std::invalid_argument(std::string("missing value for ") + what);
                return std::string(argv[++i]);
            };
            if (a == "--output-dir") {
                (void)need(a.c_str());  // already consumed in the pre-scan
            } else if (a == "--noise-source") tune.noiseSource = need(a.c_str());
            else if (a == "--cal-profile") tune.calProfile = need(a.c_str());
            else if (a == "--dump-linear") tune.dumpLinear = true;
            else if (a == "--native-rgb") tune.nativeRgb = std::stoi(need(a.c_str()));
            else if (a == "--dump-cfa") tune.dumpCfa = true;
            else if (a == "--repeat") tune.repeat = std::stoi(need(a.c_str()));
            else if (a == "--max-frames") tune.maxFrames = std::stoi(need(a.c_str()));
            else if (a == "--rexture-detail-restore") {
                tune.rextureDetailRestoreFlag = std::stoi(need(a.c_str()));
                tune.rextureDetailRestore = tune.rextureDetailRestoreFlag != 0;
            }
            else if (a == "--rexture-moving") {
                tune.rextureMovingRestoreFlag = std::stoi(need(a.c_str()));
                tune.rextureMovingRestore = tune.rextureMovingRestoreFlag != 0;
            }
            else if (a == "--hybrid-no-transfer") tune.hybridNoTransfer = true;
            else if (a == "--hybrid-no-luma") tune.hybridNoLuma = true;
            else if (a == "--dump-donor") tune.dumpDonor = true;
            else if (a == "--hybrid-detail-restore") tune.hybridDetailRestore = std::stoi(need(a.c_str()));
            else if (a == "--hybrid-moving-restore") tune.hybridMovingRestore = std::stoi(need(a.c_str()));
            else if (a == "--hybrid-luma-band0") tune.hybridLumaBand0 = std::stof(need(a.c_str()));
            else if (a == "--hybrid-luma-demosaic") tune.hybridLumaDemosaic = std::stoi(need(a.c_str())) != 0;
            else if (a == "--suffix") tune.suffix = need(a.c_str());
            else if (a == "--dump-base") tune.dumpBase = true;
            else if (a == "--dump-all-singles") tune.dumpAllSingles = true;
            else if (a == "--no-hot-pixels") tune.hotPixels = false;
            else if (a == "--hot-pixel-list") tune.hotPixelList = need(a.c_str());
            else if (a == "--duplicate-middle") tune.duplicateMiddle = true;
            else if (a == "--dump-raw16") tune.dumpAllSingles = tune.dumpRaw16 = true;
            else if (a == "--export-merged-dng") tune.exportMergedDng = need(a.c_str());
            else if (a == "--export-dng") { tune.exportDng = need(a.c_str()); tune.dumpAllSingles = true; }
            else if (a == "--reference") tune.reference = need(a.c_str());
            else if (a == "--merge") tune.mergeAlgorithm = need(a.c_str());
            else if (a == "--dump-stages") tune.dumpStages = need(a.c_str());
            else if (a == "--dump-stages-probe") {
                tune.dumpStages = need(a.c_str());
                tune.dumpStagesProbe = true;
            }
            else if (a == "--rexture-strip-rows")   // test: the output must not depend on the grain pass's strip height
                rawr::raw_gpu_pipeline::RextureRecorder::setStripRowsForTesting(std::uint32_t(std::stoul(need(a.c_str()))));
            else if (a == "--noise-ab") tune.noiseAb = need(a.c_str());
            else if (a == "--inject-flow") tune.injectFlow = need(a.c_str());
            else if (a == "--hdrplus-strength") tune.hdrplus.strength = std::stof(need(a.c_str()));
            else if (a == "--hdrplus-tile") tune.hdrplus.tileSize = std::uint32_t(std::stoul(need(a.c_str())));
            else if (a == "--hdrplus-search") tune.hdrplus.searchDistance = std::uint32_t(std::stoul(need(a.c_str())));
            else if (a == "--hdrplus-faithful") tune.hdrplus.frequencyAlignOnce = false;
            else if (a.rfind("--", 0) == 0) throw std::invalid_argument("unknown flag " + a);
            else if (a.rfind("dng:", 0) != 0 && a.find(':') == std::string::npos && std::filesystem::is_directory(a))
                inputs.push_back("dng:" + std::filesystem::path(a).lexically_normal().string());
            else inputs.push_back(a);
        }
        // Strip trailing separators so the output stem is the directory name.
        for (auto& in : inputs)
            while (in.rfind("dng:", 0) == 0 && in.size() > 5 && (in.back() == '/' || in.back() == '\\')) in.pop_back();
        if (tune.noiseSource != "recorded" && tune.noiseSource != "camera2" && tune.noiseSource != "legacy" &&
            tune.noiseSource != "calibrated" && tune.noiseSource != "burst")
            throw std::invalid_argument("noise-source must be recorded, camera2, legacy, calibrated, or burst");
        if (inputs.empty()) throw std::invalid_argument("no INPUT given");
        if (tune.reference != "recorded" && tune.reference != "middle" && tune.reference != "sharpest" &&
            tune.reference != "darkest")
            throw std::invalid_argument("reference must be recorded, middle, sharpest, or darkest");
        if (tune.repeat < 1 || tune.repeat > 100) throw std::invalid_argument("repeat must be 1..100");
        if (tune.maxFrames != 0 && (tune.maxFrames < 4 || tune.maxFrames > 30))
            throw std::invalid_argument("max-frames must be 4..30");
        for (const auto& in : inputs) replay(in, outputDir, tune);
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "ERROR " << e.what() << '\n';
        return 1;
    }
}
