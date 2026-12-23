#pragma once

#include <cstdint>
#include <iomanip>
#include <sstream>
#include <string>

// ImageDescription sections shared by single-frame, multiframe and Renderer
// outputs, so every file names the same settings the same way. Engine-free:
// callers map their develop settings and tonemap values into these.
namespace rawrcam::encoding {

// "JPEG output parameters:" block. Empty labels omit their line.
struct OutputParameters {
    std::string demosaicLabel = "n/a";
    std::string dualLabel = "n/a";
    std::string chromaDenoiseLabel;  // multiframe burst chroma denoise only
    std::uint32_t fccSteps = 1;
    std::uint32_t captureSharpenIterations = 0;
    bool lscEnabled = false;
    bool highlightReconstructionEnabled = true;
    std::string highlightMethodLabel;  // "Inpaint Opposed", "color propagation"
    int jpegQuality = 98;
    std::string subsampling = "4:2:2";
    std::string colorProfile = "RAWR NTRL";
};

// Tonemap slider values plus the pre-formatted AgX block.
struct ToneParameters {
    float exposureEV = 0.0f;
    float blacks = 0.0f;
    float shadows = 0.0f;
    float midtones = 0.0f;
    float contrast = 0.0f;
    float whites = 0.0f;
    float highlights = 0.0f;
    float saturation = 0.0f;
    float vibrance = 0.0f;
    float aePostGain = 1.0f;
    // Capture-time adaptive shadow lift (tonemap::AdaptiveToneParams, log2
    // luminance); feeds tone and film alike. liftEv 0 = off.
    float adaptiveLiftEv = 0.0f;
    float adaptiveKeyEv = -4.0f;
    float adaptiveHighlightEv = 0.0f;
    // Local tone mapping (exposure fusion, localTone::LocalToneParams). shadowsEv 0 = off.
    float localToneShadowsEv = 0.0f;
    float localToneHighlightsEv = 2.0f;
    float localToneSigma = 5.0f;
    unsigned localToneCoarsestMip = 6;
    bool localToneBoost = false;
    // vkdt local contrast (guided clarity): detail 1 = identity, below 1 smooths, above 1 adds.
    float localContrastDetail = 1.0f;
    float localContrastRadius = 0.02f;
    float localContrastEdges = 0.03f;
    float localContrastThrs = 0.0f;
    // Dehaze (dark channel + two-input WGIF): strength 0 = off.
    float dehazeStrength = 0.0f;
    float dehazeT0 = 0.1f;
    float dehazeRadius = 0.02f;
    float dehazeEdges = 0.03f;
    float dehazeHazeR = 1.0f, dehazeHazeG = 1.0f, dehazeHazeB = 1.0f;
    // "- Label: value" AgX lines; empty unless the colour render profile is AgX.
    std::string agxControls;
};

inline std::string highlightMethodLabel(std::uint32_t method) {
    return method == 1u ? "Inpaint Opposed" : "color propagation";
}

inline std::string formatOutputParameters(const OutputParameters& output) {
    std::ostringstream out;
    out << "JPEG output parameters:\n"
        << "- Demosaic: " << output.demosaicLabel << '\n'
        << "- Dual auto contrast: " << output.dualLabel << '\n';
    if (!output.chromaDenoiseLabel.empty()) out << "- Chroma denoise: " << output.chromaDenoiseLabel << '\n';
    out << "- FCC steps: " << output.fccSteps << '\n'
        << "- Vignette correction (LSC): " << (output.lscEnabled ? "on" : "off") << '\n'
        << "- Highlight reconstruction: " << (output.highlightReconstructionEnabled ? "on" : "off");
    if (output.highlightReconstructionEnabled && !output.highlightMethodLabel.empty())
        out << " (" << output.highlightMethodLabel << ')';
    out << '\n' << "- Capture sharpening: ";
    const auto iterations = output.captureSharpenIterations;
    if (iterations == 0) {
        out << "off";
    } else {
        const char* level = iterations == 2 ? "Low" : iterations == 3 ? "Medium" :
                            iterations == 4 ? "Sharp" : iterations == 6 ? "Sharpest" : "Custom";
        out << level << " (" << iterations << " iterations)";
    }
    out << '\n'
        << "- JPEG quality: " << output.jpegQuality << ", " << output.subsampling << '\n'
        << "- Color profile: " << output.colorProfile << '\n';
    return out.str();
}

// "Adaptive tone:" section, printed before tone or film (it feeds both).
inline std::string formatAdaptiveTone(const ToneParameters& tone) {
    std::ostringstream out;
    out << std::showpos << std::fixed << std::setprecision(2) << "Adaptive tone:\n";
    if (!(tone.adaptiveLiftEv > 0.0f)) {
        out << "- Shadow lift: off\n";
    } else {
        out << "- Shadow lift: " << tone.adaptiveLiftEv << " EV\n"
            << "- Scene key: " << tone.adaptiveKeyEv << " EV\n"
            << "- Highlight anchor: " << tone.adaptiveHighlightEv << " EV\n";
    }
    return out.str();
}

// "Local tone:" (exposure fusion) and "Local contrast:" (vkdt guided clarity) sections.
// Both are independent of the adaptive curve above; the sections are always printed
// so the file states whether each was off or which strength it ran with.
inline std::string formatLocalTone(const ToneParameters& tone) {
    std::ostringstream out;
    out << std::fixed << std::setprecision(2) << "Local tone:\n";
    if (!(tone.localToneShadowsEv > 0.0f)) {
        out << "- Exposure fusion: off\n";
    } else {
        out << "- Exposure fusion: on\n"
            << "- Strength: " << tone.localToneShadowsEv << " EV\n"
            << "- Highlight protection: " << tone.localToneHighlightsEv << " EV\n"
            << "- Exposure selectivity: " << tone.localToneSigma << '\n'
            << "- Blend scale: " << tone.localToneCoarsestMip << '\n'
            << "- Local contrast boost: " << (tone.localToneBoost ? "on" : "off") << '\n';
    }
    out << "Local contrast:\n";
    // Clarity (UI 0..100) and Detail (vkdt detail 1..2.5) are the same control:
    // detail = 1 + clarity * 0.015. Print both on one line so the file names
    // the same value both ways.
    const float clarity = (tone.localContrastDetail - 1.0f) / 0.015f;
    const bool off = tone.localContrastDetail == 1.0f && !(tone.localContrastThrs > 0.0f);
    out << std::setprecision(0) << "- Clarity (Detail): " << clarity << " (" << std::setprecision(3)
        << tone.localContrastDetail << ")" << (off ? " off" : "") << '\n';
    if (!off) {
        out << "- Radius: " << std::setprecision(3) << tone.localContrastRadius << '\n'
            << "- Threshold: " << std::setprecision(4) << tone.localContrastThrs << '\n'
            << std::setprecision(3) << "- Edge protection: " << tone.localContrastEdges << '\n';
    }
    out << "Dehaze:\n";
    if (!(tone.dehazeStrength > 0.0f)) {
        out << "- Strength: off\n";
    } else {
        out << "- Strength: " << std::setprecision(2) << tone.dehazeStrength << '\n'
            << "- Minimum transmission: " << std::setprecision(2) << tone.dehazeT0 << '\n'
            << "- Radius: " << std::setprecision(3) << tone.dehazeRadius << '\n'
            << "- Edge protection: " << std::setprecision(3) << tone.dehazeEdges << '\n'
            << "- Airlight: " << std::setprecision(2) << tone.dehazeHazeR << ", " << tone.dehazeHazeG << ", "
            << tone.dehazeHazeB << '\n';
    }
    return out.str();
}

// "AgX parameters:" (when present) then "Tonemap parameters:".
inline std::string formatToneParameters(const ToneParameters& tone) {
    const auto signed1 = [](float value) {
        std::ostringstream out;
        out << std::showpos << std::fixed << std::setprecision(1) << value;
        return out.str();
    };
    std::ostringstream out;
    if (!tone.agxControls.empty()) out << "AgX parameters:\n" << tone.agxControls << '\n';
    out << "Tonemap parameters:\n"
        << "- Exposure: " << std::showpos << std::fixed << std::setprecision(2) << tone.exposureEV << std::noshowpos
        << " EV\n"
        << "- Blacks: " << signed1(tone.blacks) << '\n'
        << "- Shadows: " << signed1(tone.shadows) << '\n'
        << "- Midtones: " << signed1(tone.midtones) << '\n'
        << "- Contrast: " << signed1(tone.contrast) << '\n'
        << "- Whites: " << signed1(tone.whites) << '\n'
        << "- Highlights: " << signed1(tone.highlights) << '\n'
        << "- Saturation: " << signed1(tone.saturation) << '\n'
        << "- Vibrance: " << signed1(tone.vibrance) << '\n'
        << "- AE post-gain: " << std::fixed << std::setprecision(2) << tone.aePostGain << "x\n"
        << "- Shoulder anchor (internal): 2.0 EV\n";
    return out.str();
}

}  // namespace rawrcam::encoding
