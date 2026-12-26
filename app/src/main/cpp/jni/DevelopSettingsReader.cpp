#include "jni/DevelopSettingsReader.h"

#include <android/log.h>

#include <algorithm>
#include <cmath>

#include "raw_hotpx/HotPixel.h"
namespace rawrcam::jni {
namespace {
void applyDenoise(develop::DevelopSettings& out, const DenoiseIntent& denoise) {
    out.denoiseDetail = denoise.waveletDetail;
    out.denoiseForceY = denoise.waveletForceY;
    out.denoiseMaxScale = denoise.waveletMaxScale;
    // The intent arrives pre-arbitrated from DenoiseConfig.resolve(); the
    // master toggle stays as backstop.
    out.denoiseStrength = denoise.master ? denoise.waveletStrength : 0.0f;
}
}  // namespace
DenoiseIntent parseDenoiseSpec(JNIEnv* env, jintArray modes, jfloatArray strengths) {
    DenoiseIntent out{};
    const jsize modeLen = modes ? env->GetArrayLength(modes) : 0;
    const jsize strengthLen = strengths ? env->GetArrayLength(strengths) : 0;
    if (modeLen != 2 || strengthLen != 3) {
        __android_log_print(ANDROID_LOG_ERROR, "RawrCamNative",
                            "DENOISE_SPEC_INVALID modes=%d strengths=%d (want 2/3); denoise off",
                            static_cast<int>(modeLen), static_cast<int>(strengthLen));
        return out;
    }
    jint m[2]{};
    jfloat s[3]{};
    env->GetIntArrayRegion(modes, 0, modeLen, m);
    env->GetFloatArrayRegion(strengths, 0, strengthLen, s);
    out.master = m[0] != 0;
    out.waveletMaxScale = std::clamp(static_cast<int>(m[1]), 1, 7);
    out.waveletStrength = std::clamp(static_cast<float>(s[0]), 0.0f, 8.0f);
    out.waveletDetail = std::clamp(static_cast<float>(s[1]), 0.0f, 1.8f);
    out.waveletForceY = std::isfinite(static_cast<float>(s[2])) ? std::clamp(static_cast<float>(s[2]), 0.0f, 1.0f)
                                                                 : 0.25f;
    return out;
}

develop::DevelopSettings readCaptureDevelopSettings(const CaptureDevelopInput& input) {
    develop::DevelopSettings out{};
    out.pipelineDiagnosticsEnabled = input.pipelineDiagnosticsEnabled == JNI_TRUE;
    rawrcam::tonemap_integration::ColorRenderProfile profile{};
    if (rawrcam::tonemap_integration::colorRenderProfileFromId(
            static_cast<uint32_t>(std::max(input.colorRenderProfile, 0)), &profile))
        out.colorRenderProfile = profile;
    out.importedLutProfileId = input.importedLutProfileId;
    out.dualAutoContrast = input.dualAutoContrast == JNI_TRUE;
    out.dualContrastPercent = std::clamp(static_cast<float>(input.dualContrastPercent), 0.0f, 100.0f);
    out.fccSteps = static_cast<std::uint32_t>(std::clamp(static_cast<int>(input.fccSteps), 1, 8));
    out.defringeStrength =
        (input.defringeEnabled == JNI_TRUE) ? std::clamp(static_cast<float>(input.defringeStrength), 0.0f, 1.0f) : 0.0f;
    out.defringeEdgeThreshold = std::clamp(static_cast<float>(input.defringeEdgeThreshold), 0.005f, 0.2f);
    out.defringeLumaFloor = std::clamp(static_cast<float>(input.defringeLumaFloor), 0.0f, 0.5f);
    applyDenoise(out, input.denoise);
    out.lensShadingCorrectionEnabled = input.lensShadingCorrectionEnabled == JNI_TRUE;
    out.highlightReconstructionEnabled = input.highlightReconstructionEnabled == JNI_TRUE;
    out.distortionCorrectionEnabled = input.distortionCorrectionEnabled == JNI_TRUE;
    switch (input.demosaicAlgorithm) {
        case 2:
            out.demosaicAlgorithm = rawrcam::develop::DemosaicAlgorithm::Vng4;
            break;
        case 3:
            out.demosaicAlgorithm = rawrcam::develop::DemosaicAlgorithm::DualRcdVng4;
            break;
        case 4:
            out.demosaicAlgorithm = rawrcam::develop::DemosaicAlgorithm::Amaze;
            break;
        case 5:
            out.demosaicAlgorithm = rawrcam::develop::DemosaicAlgorithm::DualAmazeVng4;
            break;
        default:
            out.demosaicAlgorithm = rawrcam::develop::DemosaicAlgorithm::Rcd;
            break;
    }
    return out;
}
std::uint32_t captureSharpenIterations(Json& recipe) {
    if (!recipe.flag("captureSharpeningEnabled", false)) return 0;
    const std::string level = recipe.text("captureSharpeningLevel");
    return level == "Sharpest" ? 6u : level == "Sharp" ? 4u : level == "Medium" ? 3u : 2u;
}
// Raw hot-pixel suppression recipe keys: hotPixelSuppressionEnabled,
// hotPixelNoise (flat noise relative to black..white), hotPixelSigma
// (outlier threshold in noise deviations). Absent keys keep it off.
void readHotPixelSettings(develop::DevelopSettings& out, Json& recipe) {
    out.hotPixelSuppressionEnabled = recipe.flag("hotPixelSuppressionEnabled", false);
    const float noise = float(recipe.number("hotPixelNoise", rawr::raw_hotpx::kDefaultNoise));
    const float sigma = float(recipe.number("hotPixelSigma", rawr::raw_hotpx::kDefaultSigma));
    out.hotPixelNoise = std::isfinite(noise)
                            ? std::clamp(noise, rawr::raw_hotpx::kMinNoise, rawr::raw_hotpx::kMaxNoise)
                            : rawr::raw_hotpx::kDefaultNoise;
    out.hotPixelSigma = std::isfinite(sigma)
                            ? std::clamp(sigma, rawr::raw_hotpx::kMinSigma, rawr::raw_hotpx::kMaxSigma)
                            : rawr::raw_hotpx::kDefaultSigma;
}
develop::DevelopSettings readRendererDevelopSettings(Json& json) {
    develop::DevelopSettings out{};
    out.importedLutProfileId = json.text("importedProfileId");
    if (out.importedLutProfileId == "null") out.importedLutProfileId.clear();
    out.colorRenderProfile = out.importedLutProfileId.empty()
                                 ? rawrcam::tonemap_integration::ColorRenderProfile::RawrBase
                                 : rawrcam::tonemap_integration::ColorRenderProfile::UserLut;
    if (json.text("colorRenderProfile") == "SRgb") {
        out.colorRenderProfile = rawrcam::tonemap_integration::ColorRenderProfile::SRgb;
        out.importedLutProfileId.clear();
    } else if (json.text("colorRenderProfile") == "Rec709") {
        out.colorRenderProfile = rawrcam::tonemap_integration::ColorRenderProfile::Rec709;
        out.importedLutProfileId.clear();
    } else if (json.text("colorRenderProfile") == "AgX") {
        out.colorRenderProfile = rawrcam::tonemap_integration::ColorRenderProfile::AgX;
        out.importedLutProfileId.clear();
    }
    // Demosaic and LSC run in the Renderer's own prepare step (RenderOptions);
    // read them here too so the export describes what actually ran.
    const std::string demosaic = json.text("demosaicAlgorithm");
    out.demosaicAlgorithm = demosaic == "Amaze"           ? rawrcam::develop::DemosaicAlgorithm::Amaze
                            : demosaic == "Vng4"          ? rawrcam::develop::DemosaicAlgorithm::Vng4
                            : demosaic == "DualRcdVng4"   ? rawrcam::develop::DemosaicAlgorithm::DualRcdVng4
                            : demosaic == "DualAmazeVng4" ? rawrcam::develop::DemosaicAlgorithm::DualAmazeVng4
                                                          : rawrcam::develop::DemosaicAlgorithm::Rcd;
    out.dualAutoContrast = json.flag("dualAutoContrast", true);
    out.dualContrastPercent = std::clamp(float(json.number("dualContrastPercent", 20)), 0.0f, 100.0f);
    out.lensShadingCorrectionEnabled = json.flag("lensShadingCorrectionEnabled", true);
    out.fccSteps = uint32_t(json.number("fccSteps", 2));
    out.fccEdgeSigma = 0;
    out.fccChromaBound = 0;
    out.defringeStrength = json.flag("defringeEnabled", true) ? float(json.number("defringeStrength", 1)) : 0;
    out.defringeEdgeThreshold = float(json.number("defringeEdgeThreshold", .02));
    out.defringeLumaFloor = float(json.number("defringeLumaFloor", .08));
    out.denoiseStrength =
        json.flag("denoiseEnabled", false) ? std::clamp(float(json.number("denoiseStrength", 1)), 0.f, 8.f) : 0;
    out.denoiseDetail = std::clamp(float(json.number("denoiseDetail", 1)), 0.f, 1.8f);
    out.denoiseForceY = std::clamp(float(json.number("denoiseLuma", 0.25)), 0.f, 1.f);
    out.denoiseMaxScale = std::clamp(static_cast<int>(json.number("denoiseScales", 7)), 1, 7);
    DenoiseIntent denoise{};
    denoise.master = json.flag("denoiseEnabled", false);
    denoise.waveletStrength = out.denoiseStrength;
    denoise.waveletDetail = out.denoiseDetail;
    denoise.waveletForceY = out.denoiseForceY;
    denoise.waveletMaxScale = out.denoiseMaxScale;
    applyDenoise(out, denoise);
    out.highlightReconstructionEnabled = json.flag("highlightReconstructionEnabled", true);
    out.highlightReconstructionMethod = std::clamp(uint32_t(json.number("highlightReconstructionMethod", 0)), 0u, 1u);
    out.highlightThreshold = std::clamp(float(json.number("highlightThreshold", 1)), 0.5f, 2.0f);
    out.highlightCompression = std::clamp(float(json.number("highlightCompression", 45)), 0.0f, 300.0f);
    out.captureSharpenIterations = captureSharpenIterations(json);
    readHotPixelSettings(out, json);

    return out;
}
}  // namespace rawrcam::jni
