#include <cassert>
#include <cstdio>
#include <string>

#include "encoding/jpeg/JpegPublicDescription.h"
#include "encoding/jpeg/JpegTimingsDescription.h"

using namespace rawrcam;
using namespace rawrcam::encoding;

namespace {
bool contains(const std::string& text, const std::string& needle) { return text.find(needle) != std::string::npos; }
}  // namespace

int main() {
    develop::DevelopSettings develop;
    develop.demosaicAlgorithm = develop::DemosaicAlgorithm::DualAmazeVng4;
    develop.dualAutoContrast = false;
    develop.dualContrastPercent = 25.0f;
    develop.fccSteps = 3;
    develop.lensShadingCorrectionEnabled = true;
    develop.highlightReconstructionMethod = 1;
    tonemap::TonemapParams tone{};
    tone.shadowLiftEV = 38.0f;

    const std::string neutral = jpeg::buildPublicDescription(develop, tone, "RAWR NTRL", 98,
                                                             jpeg::ChromaSubsampling::Yuv420, false, "");
    assert(neutral.rfind(std::string(kCapturedWith) + "\nSingle frame\n\nPARAMETERS\nJPEG output parameters:\n", 0) == 0);
    assert(contains(neutral, "Captured with Rawr v"));
    assert(contains(neutral, "- Demosaic: AMaZE+VNG4\n- Dual auto contrast: 25.0%\n"));
    assert(contains(neutral, "- FCC steps: 3\n- Vignette correction (LSC): on\n"));
    assert(contains(neutral, "- Highlight reconstruction: on (Inpaint Opposed)\n"));
    assert(contains(neutral, "- Capture sharpening: off\n"));
    for (bool rendererExport : {false, true}) {
        for (const auto iterations : {2u, 3u, 4u, 6u}) {
            develop.captureSharpenIterations = iterations;
            const auto description = jpeg::buildPublicDescription(
                develop, tone, "RAWR NTRL", 98, jpeg::ChromaSubsampling::Yuv420, false, "",
                0.0f, 0.0f, 0.0f, rendererExport);
            const char* level = iterations == 2 ? "Low" : iterations == 3 ? "Medium" :
                                iterations == 4 ? "Sharp" : "Sharpest";
            assert(contains(description, std::string("- Capture sharpening: ") + level +
                                         " (" + std::to_string(iterations) + " iterations)\n"));
        }
    }
    develop.captureSharpenIterations = 0;
    assert(contains(neutral, "- JPEG quality: 98, 4:2:0\n- Color profile: RAWR NTRL\n"));
    assert(!contains(neutral, "Chroma denoise"));
    // Same slider format as the multiframe section.
    assert(contains(neutral, "Tonemap parameters:\n- Exposure: +0.00 EV\n- Blacks: +0.0\n- Shadows: +38.0\n"));
    assert(contains(neutral, "- AE post-gain: 1.00x\n"));
    assert(!contains(neutral, "AgX parameters"));
    assert(contains(neutral, "- Color profile: RAWR NTRL\n\nAdaptive tone:\n- Shadow lift: off\n\nLocal tone:\n"
                              "- Exposure fusion: off\nLocal contrast:\n- Clarity (Detail): 0 (1.000) off\nDehaze:\n- Strength: off\n\n"
                              "Tonemap parameters:\n"));
    assert(!contains(neutral, "Denoise"));

    // AgX profiles list every control before the shared sliders; the
    // profile is resolved from the develop settings, not the tone.
    develop.colorRenderProfile = tonemap_integration::ColorRenderProfile::AgX;
    tone.agx = tonemap::agxPreset(tonemap::AgxPreset::Sigmoid);
    tone.agx.primaries.rotation[0] = -0.1f;
    const std::string agx = jpeg::buildPublicDescription(develop, tone, "AgX Sigmoid", 98,
                                                         jpeg::ChromaSubsampling::Yuv420, false, "");
    assert(contains(agx, "- Color profile: AgX Sigmoid\n\nAdaptive tone:\n- Shadow lift: off\n\nLocal tone:\n"
                           "- Exposure fusion: off\nLocal contrast:\n- Clarity (Detail): 0 (1.000) off\nDehaze:\n- Strength: off\n\nAgX parameters:\n"
                           "- White Relative Exposure: 6.5 EV\n"));
    assert(contains(agx, "- Black Relative Exposure: -10.0 EV\n"));
    assert(contains(agx, "- Contrast: 3.07\n"));
    assert(contains(agx, "- Shoulder Power: 3.71\n"));
    assert(contains(agx, "- Pivot Relative Exposure: +0.00 EV\n"));
    assert(contains(agx, "- Pivot Target Output: 18.0%\n"));
    assert(contains(agx, "- Preserve Hue: 100%\n"));
    assert(contains(agx, "- Red Rotation: -5.7 deg\n"));
    assert(contains(agx, "- Blue Reverse Rotation: -3.6 deg\n\nTonemap parameters:\n"));

    // controls -> params -> controls round-trips every AgX control.
    const auto controls = tonemap::agxToControls(tone.agx);
    const auto back = tonemap::agxToControls(tonemap::agxFromControls(controls.data()));
    for (size_t i = 0; i < controls.size(); ++i) assert(controls[i] == back[i]);

    // The adaptive shadow lift feeds tone and film, so both print it.
    tone.adaptiveTone = {0.42f, -3.1f, 1.2f};
    const std::string lifted = jpeg::buildPublicDescription(develop, tone, "AgX Sigmoid", 98,
                                                            jpeg::ChromaSubsampling::Yuv420, false, "");
    assert(contains(lifted, "Adaptive tone:\n- Shadow lift: +0.42 EV\n- Scene key: -3.10 EV\n"
                            "- Highlight anchor: +1.20 EV\n\nLocal tone:\n- Exposure fusion: off\n"
                            "Local contrast:\n- Clarity (Detail): 0 (1.000) off\nDehaze:\n- Strength: off\n\nAgX parameters:\n"));

    // Local tone (fusion) and local contrast print their own sections; both
    // are independent of the adaptive curve above and report their controls.
    tone.localTone.shadowsEv = 2.0f;
    tone.localTone.highlightsEv = 1.5f;
    tone.localTone.sigma = 4.0f;
    tone.localTone.coarsestMip = 7u;
    tone.localTone.boostLocalContrast = 1u;
    tone.localTone.localContrastDetail = 2.25f;
    tone.localTone.localContrastRadius = 0.015f;
    tone.localTone.localContrastEdges = 0.04f;
    tone.localTone.localContrastThrs = 0.002f;
    const std::string withLocal = jpeg::buildPublicDescription(develop, tone, "AgX Sigmoid", 98,
                                                                jpeg::ChromaSubsampling::Yuv420, false, "");
    assert(contains(withLocal, "Local tone:\n- Exposure fusion: on\n- Strength: 2.00 EV\n"
                               "- Highlight protection: 1.50 EV\n- Exposure selectivity: 4.00\n"
                               "- Blend scale: 7\n- Local contrast boost: on\n"
                               "Local contrast:\n- Clarity (Detail): 83 (2.250)\n- Radius: 0.015\n"
                               "- Threshold: 0.0020\n- Edge protection: 0.040\nDehaze:\n- Strength: off\n"));
    tone.localTone.dehazeStrength = 0.75f;
    tone.localTone.dehazeT0 = 0.2f;
    tone.localTone.dehazeRadius = 0.03f;
    tone.localTone.dehazeEdges = 0.05f;
    tone.localTone.dehazeHaze[0] = 0.9f;
    tone.localTone.dehazeHaze[1] = 0.92f;
    tone.localTone.dehazeHaze[2] = 0.95f;
    const std::string dehazed = jpeg::buildPublicDescription(develop, tone, "AgX Sigmoid", 98,
                                                             jpeg::ChromaSubsampling::Yuv420, false, "");
    assert(contains(dehazed, "Dehaze:\n- Strength: 0.75\n- Minimum transmission: 0.20\n"
                             "- Radius: 0.030\n- Edge protection: 0.050\n"
                             "- Airlight: 0.90, 0.92, 0.95\n"));
    tone.localTone = {};
    // Film renders keep the output block and replace the tonemap with film.
    const std::string film = jpeg::buildPublicDescription(develop, tone, "AgX Sigmoid", 98,
                                                          jpeg::ChromaSubsampling::Yuv420, true,
                                                          "Film simulation:\n- Stock: Gold 200");
    assert(contains(film, "- Highlight anchor: +1.20 EV\n\nLocal tone:\n- Exposure fusion: off\n"
                           "Local contrast:\n- Clarity (Detail): 0 (1.000) off\nDehaze:\n- Strength: off\n\nFilm simulation:\n- Stock: Gold 200\n"));
    assert(!contains(film, "AgX parameters") && !contains(film, "Tonemap parameters"));

    // The denoise section prints only when the stage ran.
    const std::string denoised = jpeg::buildPublicDescription(develop, tone, "AgX Sigmoid", 98,
                                                              jpeg::ChromaSubsampling::Yuv420, false, "", 1.5f,
                                                              1e-4f, 2e-6f);
    assert(contains(denoised, "\nDenoise parameters:\n- Strength: 1.50\n- Detail: 1.00\n"));
    // Pipeline order: the denoise section precedes the AgX section.
    assert(denoised.find("Denoise parameters:") < denoised.find("AgX parameters:"));

    // Renderer exports swap the verb and the mode line, nothing else.
    const std::string rendered = jpeg::buildPublicDescription(develop, tone, "AgX Sigmoid", 98,
                                                              jpeg::ChromaSubsampling::Yuv420, false, "", 1.5f,
                                                              1e-4f, 2e-6f, /*rendererExport=*/true);
    assert(rendered.rfind(std::string(kRenderedWith) + "\nDNG re-render\n\nPARAMETERS\n", 0) == 0);
    assert(rendered.substr(rendered.find("\n\nPARAMETERS")) == denoised.substr(denoised.find("\n\nPARAMETERS")));

    // The sharpening wall time appears once in both section and overall totals.
    jpeg::JpegCaptureContext timings;
    timings.demosaicMs = 100.0;
    timings.renderSetupMs = 10.0;
    timings.captureSharpenMs = 25.0;
    const auto timed = jpeg::appendProcessingTimes(timings, 5.0);
    assert(contains(timed, "TIMINGS: 140.0 ms"));
    assert(contains(timed, "Image Processing: 135.0 ms"));
    assert(contains(timed, "- Capture sharpening (wall): 25.0 ms\n"));
    timings.hasMultiframeTimings = true;
    timings.multiframeTotalMs = 200.0;
    assert(contains(jpeg::appendProcessingTimes(timings, 5.0), "TIMINGS: 340.0 ms"));
    timings.hasMultiframeTimings = false;
    timings.captureSharpenMs = 0.0;
    timings.captureSharpenCached = true;
    const auto cached = jpeg::appendProcessingTimes(timings, 5.0);
    assert(contains(cached, "TIMINGS: 115.0 ms"));
    assert(contains(cached, "Image Processing: 110.0 ms"));
    assert(contains(cached, "- Capture sharpening: 0.0 ms (cached result reused)\n"));
    timings.captureSharpenCached = false;
    assert(!contains(jpeg::appendProcessingTimes(timings, 5.0), "Capture sharpening"));
    std::puts("public_description_test ok");
    return 0;
}
