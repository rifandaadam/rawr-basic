package com.rawr.camera.settings.ui

import androidx.compose.foundation.layout.*
import androidx.compose.runtime.Composable
import androidx.compose.ui.Modifier
import com.rawr.camera.settings.architecture.*
import com.rawr.camera.settings.model.*

@Composable
internal fun MultiframeSettings(state: SettingsUiState, dispatch: SettingsDispatch) {
    val tuning = state.values.activeMultiframeTuning
    val lensId = state.values.lastLensId
    val ownTuning = state.values.activeLensHasOwnMultiframeTuning
    val lensFrameLimit = state.values.activeLensMergeFrameLimit(LocalLensHardware.current.deviceDefaults)
    val spec = { parameter: MultiframeNumericParameter -> MultiframeSpecs.forParameter(parameter) }
    // A lens whose route forces a merge (the hybrid HDR-Q route) shows only that merge: the others cannot run it. Its
    // route also turns multiframe on by itself, so the switch shows on and cannot be turned off while that lens is live.
    val forcedMerge = state.values.activeLensForcedMergeAlgorithm(LocalLensHardware.current.deviceDefaults)
    // The Hybrid Rexture route fixes Rexturation itself: the 50 MP merge always restores detail and the DCG chroma donor
    // never does (MergeProcessor / MfsrCaptureJob), so the switch below has nothing to change there.
    val hybridRexture =
        state.values.activeLensMergeRoute(LocalLensHardware.current.deviceDefaults) == StillMergeRoute.HybridRexture
    val enabled = state.values.experimentalMultiframeEnabled || forcedMerge != null
    // The merge that actually runs. Everything below follows it, not the stored setting: with the route forcing HDR+
    // Quality the Rexture-only switches have nothing to configure and must not be shown.
    val effectiveMerge = forcedMerge ?: tuning.mergeAlgorithm
    val rexture = effectiveMerge == MultiframeMergeAlgorithm.Rexture
    val mergeChoices = forcedMerge?.let { listOf(it) } ?: MultiframeMergeAlgorithm.entries.toList()
    SettingsPageContainer {
        SettingsGroup(
            description = if (forcedMerge != null)
                "Multiframe still pipeline. Forced on by this lens's still merge route."
            else "Multiframe still pipeline. Off leaves the existing single-frame capture path untouched."
        ) {
            SettingsSwitchRow(
                title = "Multiframe",
                checked = enabled,
                enabled = forcedMerge == null
            ) { dispatch.invoke(SetExperimentalMultiframeEnabled(it)) }
        }
        if (lensId != null) {
            SettingsGroup(
                title = "Lens",
                description = "Off: this lens uses the shared settings below, like every lens without its own. " +
                    "On: the algorithm and sliders below apply to $lensId only (starting from the shared values). " +
                    "Switch lenses on the capture screen to set up another one."
            ) {
                SettingsSwitchRow(
                    title = "Own settings for $lensId",
                    checked = ownTuning,
                    enabled = enabled
                ) { dispatch.invoke(SetMultiframeLensOverride(it)) }
            }
        }
        SettingsGroup {
            SettingsSwitchRow(
                title = "Save Base DNG",
                checked = state.values.saveBaseDng,
                enabled = enabled && state.values.dngEnabled
            ) { dispatch.invoke(SetSaveBaseDng(it)) }
        }
        SettingsGroup(
            title = "Merge Algorithm",
            description = if (forcedMerge != null)
                "This lens's still merge route sets the algorithm, so it is the only one offered here. " +
                    "Change the lens's merge route in Settings → Lens to use another merge."
            else "Both merges use the sharpest frame of the last quarter second before the shutter as the base. " +
                "HDR+ Quality: per-frequency merge, cleaner with mild sharpening; a frame is left out of the tiles where it moved, so moving subjects stay sharp. " +
                "Rexture: kernel-regression merge of the whole burst at native resolution, aligned and weighted per pixel. Equal-exposure bursts. Up to about 56 MP it merges the whole frame; above that it merges in overlapping strips and the JPEG is developed at half size. " +
                "(Native resolution only.)"
        ) {
            mergeChoices.forEachIndexed { index, candidate ->
                if (index > 0) SettingDivider()
                SettingsSelectionRow(
                    title = candidate.label,
                    selected = effectiveMerge == candidate,
                    enabled = enabled && forcedMerge == null
                ) { dispatch.invoke(SetMultiframeMergeAlgorithm(candidate)) }
            }
        }
        SettingsGroup(
            title = "Output",
            description = "Double-tap any parameter label to restore its default."
        ) {
            // Needs the burst noise fit, which both merges run; JPEG only: the merged DNG is written before rendering.
            SettingsSwitchRow(
                title = "Chroma Denoise",
                checked = state.values.multiframeChromaDenoise,
                supportingText =
                    "JPEG only. Removes leftover colour blotches from the merged image (chroma only, luma untouched) using the noise measured from the burst. Separate from Image > Denoise, which applies to single frames.",
                enabled = enabled
            ) { dispatch.invoke(SetMultiframeChromaDenoise(it)) }
            SettingDivider()
            if (rexture) {
                SettingsSwitchRow(
                    title = "Rexture Native RGB",
                    checked = state.values.multiframeRextureNativeRgb,
                    supportingText = "JPEG only. Renders the JPEG from Rexture's own merged colour instead of re-mosaicking it and running the Demosaic setting. The DNG is unaffected.",
                    enabled = enabled
                ) { dispatch.invoke(SetMultiframeRextureNativeRgb(it)) }
                SettingDivider()
                SettingsSwitchRow(
                    title = "Rexturation",
                    checked = if (hybridRexture) true else state.values.multiframeRextureDetailRestore,
                    supportingText = if (hybridRexture)
                        "Fixed by this lens's Hybrid Rexture route: detail restoration is always on for the 50 MP " +
                            "detail merge and always off for the DCG chroma donor. This switch does not change it."
                    else "Recovers fine detail the merge softens. Slightly more grain.",
                    enabled = enabled && !hybridRexture,
                    testTag = SettingsTestTags.row("Multiframe", "rexturation")
                ) { dispatch.invoke(SetMultiframeRextureDetailRestore(it)) }
            }
            SettingDivider()
            MultiframeSlider(spec(MultiframeNumericParameter.MaxFrames), tuning, enabled, dispatch)
            if (lensFrameLimit in 1 until tuning.maxFrames) {
                androidx.compose.material3.Text(
                    if (lensFrameLimit == 1) "Limited to 1 frame by this lens profile (single photo)."
                    else "Limited to $lensFrameLimit frames by this lens profile.",
                    style = androidx.compose.material3.MaterialTheme.typography.bodySmall,
                    color = androidx.compose.material3.MaterialTheme.colorScheme.onSurfaceVariant,
                    modifier = Modifier.padding(horizontal = SettingsRowHorizontalPadding, vertical = SettingsSliderVerticalPadding)
                )
            }
        }
    }
}

@Composable
private fun MultiframeSlider(
    spec: MultiframeNumericSpec,
    tuning: MultiframeTuning,
    enabled: Boolean,
    dispatch: SettingsDispatch
) {
    StandaloneNumericSliderRow(
        identity = "mf_${spec.parameter.name}",
        label = spec.label,
        supportingText = spec.supportingText,
        minimum = spec.minimum,
        maximum = spec.maximum,
        step = spec.step,
        decimals = spec.decimals,
        value = tuning.value(spec.parameter).coerceIn(spec.minimum, spec.maximum),
        enabled = enabled,
        defaultValue = spec.defaultValue,
        unit = spec.unit,
        valueFormatter = null
    ) { dispatch.invoke(SetMultiframeNumericValue(spec.parameter, it)) }
}
