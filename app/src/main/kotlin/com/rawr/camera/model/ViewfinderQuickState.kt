package com.rawr.camera.model

import com.rawr.camera.settings.model.CaptureSharpeningLevel
import com.rawr.camera.settings.model.DenoiseConfig
import com.rawr.camera.settings.model.DynamicRangeMethod
import com.rawr.camera.settings.model.LocalToneTuning
import com.rawr.camera.settings.model.RawrMaxShutter
import com.rawr.camera.settings.model.RawrMetering
import com.rawr.camera.settings.model.SettingsValues
import com.rawr.camera.settings.model.activeLensHasOwnLook
import com.rawr.camera.settings.model.activeLensHasOwnMultiframeTuning
import com.rawr.camera.settings.model.activeLensForcedMergeAlgorithm
import com.rawr.camera.settings.model.activeLensMergeFrameLimit
import com.rawr.camera.settings.model.activeMultiframeTuning
import com.rawr.camera.settings.model.photoDynamicRange

/** Highlight reconstruction as the viewfinder rail presents it: off, or one of the two methods. */
enum class HighlightQuickMode { Off, Propagation, Opposed }

/** Photo or video highlight reconstruction, whichever the current capture mode renders with. */
data class HighlightQuickState(
    val mode: HighlightQuickMode = HighlightQuickMode.Off,
    val threshold: Float = HIGHLIGHT_THRESHOLD_DEFAULT,
    val compression: Float = PHOTO_HIGHLIGHT_COMPRESSION_DEFAULT,
    val compressionDefault: Float = PHOTO_HIGHLIGHT_COMPRESSION_DEFAULT
)

data class DcpQuickState(
    val lensId: String,
    val profiles: List<com.rawr.camera.settings.model.LensDcp>,
    val selectedFile: String?
)

/** Capture-screen projection of the settings the compact viewfinder rail edits. */
data class ViewfinderQuickState(
    val rawrAeEnabled: Boolean = false,
    val metering: RawrMetering = RawrMetering.Matrix,
    val highlight: HighlightQuickState = HighlightQuickState(),
    val dcps: List<DcpQuickState> = emptyList(),
    val levelMeterEnabled: Boolean = false,
    /** Rear light sensor readout (shown only on phones that have the sensors). */
    val lightMeterEnabled: Boolean = false,
    /** Recording locks the rail like it locks the render profile. */
    val locked: Boolean = false,
    // Quick panel, second row (photo only): frames of the lens in use and its per-lens switches.
    val isVideo: Boolean = false,
    val lensId: String? = null,
    val multiframeEnabled: Boolean = false,
    val frames: Int = 17,
    /** Profile cap for the lens in use (0 = none). */
    val frameLimit: Int = 0,
    val ownMultiframe: Boolean = false,
    val ownLook: Boolean = false,
    /** Rawr AE's slowest auto shutter. */
    val maxShutter: RawrMaxShutter = RawrMaxShutter.Auto,
    /** Photo capture sharpening (photo only). */
    val sharpeningEnabled: Boolean = true,
    val sharpeningLevel: CaptureSharpeningLevel = CaptureSharpeningLevel.Low,
    /** Denoise master switch of the current capture mode. */
    val denoiseEnabled: Boolean = false,
    /** Viewfinder control groups shown, and whether the eye panel offers VF CONTROLS. */
    val showLook: Boolean = true,
    val showExposure: Boolean = true,
    val showInfoBar: Boolean = true,
    val eyeControls: Boolean = true,
    /** Lens bar layout, so the eye panel can show which option is live. */
    val lensBarGrouping: com.rawr.camera.settings.model.LensBarGrouping =
        com.rawr.camera.settings.model.LensBarGrouping.Auto,
    val lensBarSize: com.rawr.camera.settings.model.LensBarSize =
        com.rawr.camera.settings.model.LensBarSize.Normal,
    /** Photo Dynamic Range method (Off / Global / Local), the look sheet's RANGE tab. */
    val dynamicRange: DynamicRangeMethod = DynamicRangeMethod.Off,
    /** Photo Dynamic Range Global strength (Low / Medium / Strong). */
    val dynamicRangeStrength: com.rawr.camera.settings.model.AutoKeyExposure =
        com.rawr.camera.settings.model.AutoKeyExposure.Off,
    /** Photo Dynamic Range local switch (exposure fusion), independent from the global curve. */
    val dynamicRangeLocal: Boolean = false,
    /** Local tonemapping strength (EV), 1..3. */
    val localToneShadowsEv: Float = com.rawr.camera.settings.model.LocalToneLimits.DEFAULT_SHADOWS_EV,
    /** vkdt local contrast (guided-filter clarity) tuning; detail 1 = identity. */
    val localToneTuning: LocalToneTuning = LocalToneTuning()
) {
    // Rawr 17U fork: LOOK is no longer a viewfinder control (LookSheet.kt), so a saved hidden LOOK does not count.
    val anyVfControlHidden: Boolean get() = !showExposure || !showInfoBar
}

internal const val HIGHLIGHT_THRESHOLD_DEFAULT = 1f
internal const val PHOTO_HIGHLIGHT_COMPRESSION_DEFAULT = 45f
internal const val VIDEO_HIGHLIGHT_COMPRESSION_DEFAULT = 100f

internal fun SettingsValues.toViewfinderQuickState(
    deviceDefaults: List<com.rawr.camera.settings.model.LensProfile> = emptyList()
): ViewfinderQuickState {
    val enabled = if (isVideo) videoHighlightEnabled else photoHighlightEnabled
    val method = if (isVideo) videoHighlightMethod else photoHighlightMethod
    val compressionDefault =
        if (isVideo) VIDEO_HIGHLIGHT_COMPRESSION_DEFAULT else PHOTO_HIGHLIGHT_COMPRESSION_DEFAULT
    return ViewfinderQuickState(
        dcps = if (!showDcpQuickSelect) emptyList() else (lensProfiles ?: deviceDefaults).map { DcpQuickState(it.name, it.image.availableDcps, it.image.dcp?.file) },
        levelMeterEnabled = levelMeterEnabled,
        lightMeterEnabled = lightMeterEnabled,
        rawrAeEnabled = rawrAe.enabled,
        metering = rawrAe.metering,
        highlight = HighlightQuickState(
            mode = when {
                !enabled -> HighlightQuickMode.Off
                method == 1 -> HighlightQuickMode.Opposed
                else -> HighlightQuickMode.Propagation
            },
            threshold = if (isVideo) videoHighlightThreshold else photoHighlightThreshold,
            compression = if (isVideo) videoHighlightCompression else photoHighlightCompression,
            compressionDefault = compressionDefault
        ),
        isVideo = isVideo,
        lensId = lastLensId,
        // A lens whose still merge route forces a merge counts as multiframe on, whatever the switch says.
        multiframeEnabled = experimentalMultiframeEnabled || activeLensForcedMergeAlgorithm(deviceDefaults) != null,
        frames = activeMultiframeTuning.maxFrames,
        frameLimit = activeLensMergeFrameLimit(deviceDefaults),
        ownMultiframe = activeLensHasOwnMultiframeTuning,
        ownLook = activeLensHasOwnLook,
        maxShutter = rawrAe.maxShutter,
        sharpeningEnabled = photoCaptureSharpeningEnabled,
        sharpeningLevel = photoCaptureSharpeningLevel,
        denoiseEnabled = if (isVideo) videoDenoiseEnabled else photoDenoise is DenoiseConfig.Wavelet,
        showLook = vfShowLook,
        showExposure = vfShowExposure,
        showInfoBar = vfShowInfoBar,
        eyeControls = vfEyeControls,
        lensBarGrouping = lensBarGrouping,
        lensBarSize = lensBarSize,
        dynamicRange = photoDynamicRange(),
        dynamicRangeStrength = autoKeyExposure,
        dynamicRangeLocal = dynamicRangeLocal,
        localToneShadowsEv = localToneShadowsEv,
        localToneTuning = localToneTuning
    )
}
