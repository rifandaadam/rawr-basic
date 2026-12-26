#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

#include <vulkan/vulkan.h>

#include "rawr/vk/GpuContext.h"

// Raw hot-pixel suppression for Bayer CFAs, adapted from vkdt's hotpx module
// after PR #329 (outliers against the noise profile, trimmed per-block
// statistics, cross-colour neighbour confirmation). GLSL mirror:
// native/shader_common/shaders/raw_hotpx.glsl. Runs on normalized sensor
// values (black subtracted, range normalized) before lens shading and white
// balance.
namespace rawr::raw_hotpx {

// vkdt hotpx defaults (params file after PR #329).
constexpr float kDefaultNoise = 0.012f;
constexpr float kDefaultSigma = 4.0f;
// Internal constants of the algorithm (vkdt defaults, not exposed in the UI).
constexpr float kRaised = 4.0f;
constexpr float kSpill = 0.25f;

constexpr float kMinNoise = 0.0005f;
constexpr float kMaxNoise = 0.05f;
constexpr float kMinSigma = 1.0f;
constexpr float kMaxSigma = 20.0f;

struct Params {
    bool enabled = false;
    // Flat noise (standard deviation, relative to the black..white range) used
    // when no valid noise profile is available.
    float noise = kDefaultNoise;
    // Outlier threshold in standard deviations of the noise (or of the local
    // spread, whichever is larger).
    float sigma = kDefaultSigma;
};

// Normalized-domain per-colour-class noise model: variance = a * x + b on
// x in [0, 1] (black subtracted, range normalized). Colour classes are
// 0 = red, 1 = green (both CFA greens averaged), 2 = blue.
struct Profile {
    std::array<float, 3> a{0.0f, 0.0f, 0.0f};
    std::array<float, 3> b{0.0f, 0.0f, 0.0f};
    bool valid = false;
};

bool validParams(const Params& p) noexcept;
bool validProfile(const Profile& p) noexcept;

// Colour class (0 R, 1 G, 2 B) for a row-major 2x2 CFA phase
// (phase = (x & 1) | ((y & 1) << 1)).
int phaseClass(uint32_t cfa, int phase) noexcept;
// Pipeline channel label (0 R, 1 G1, 2 G2, 3 B) for a row-major 2x2 phase.
int phaseLabel(uint32_t cfa, int phase) noexcept;

// Builds the per-class noise model from a Camera2 SENSOR_NOISE_PROFILE /
// DNG NoiseProfile laid out per site in row-major 2x2 order ([S, O] each),
// with the pipeline's channel black levels in logical order (R, G1, G2, B) and
// the white level. Returns false when the profile is absent or invalid (out
// left untouched).
bool buildProfile(const double* profile, size_t count, uint32_t cfa,
                  const std::array<float, 4>& blackLogical, float white, Profile& out) noexcept;

// Same as buildProfile for a DNG source whose black levels are per site in
// row-major 2x2 order (the DngSource convention).
bool buildProfilePerSite(const double* profile, size_t count, uint32_t cfa,
                         const std::array<double, 4>& blackPerSite, double white, Profile& out) noexcept;

// CPU reference implementation: repairs hot pixels on a normalized
// (black-subtracted, range-normalized) Bayer raster. input and output may
// alias (in-place); reads always come from the input. Returns the number of
// replaced pixels.
size_t suppressCpu(const float* input, float* output, uint32_t width, uint32_t height, uint32_t cfa,
                   const Params& params, const Profile& profile) noexcept;

// Standalone Vulkan pass: r16ui raw input -> r16ui repaired raw output (same
// black/invRange normalization as the still pipeline's sensor_clip_pack).
struct RecordInfo {
    VkCommandBuffer commandBuffer = VK_NULL_HANDLE;
    VkImageView inputView = VK_NULL_HANDLE;   // VK_FORMAT_R16_UINT, GENERAL, storage
    VkImageView outputView = VK_NULL_HANDLE;  // VK_FORMAT_R16_UINT, GENERAL, storage
    VkImage outputImage = VK_NULL_HANDLE;     // optional: barrier target (defaults to none)
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t cfa = 0;
    std::array<float, 4> black{0.0f, 0.0f, 0.0f, 0.0f};      // logical R, G1, G2, B
    std::array<float, 4> invRange{1.0f, 1.0f, 1.0f, 1.0f};   // 1 / (white - black[channel])
    Params params{};
    Profile profile{};
};

class HotPixelProcessor final {
   public:
    explicit HotPixelProcessor(const rawr::vk::GpuContext& gpu, std::uint32_t slots = 1);
    ~HotPixelProcessor();
    HotPixelProcessor(const HotPixelProcessor&) = delete;
    HotPixelProcessor& operator=(const HotPixelProcessor&) = delete;

    // Returns false (records nothing) for invalid input or a disabled pass.
    bool record(const RecordInfo& info);

   private:
    struct Impl;
    Impl* impl_ = nullptr;
};

}  // namespace rawr::raw_hotpx
