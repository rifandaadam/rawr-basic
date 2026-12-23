package com.rawr.camera.architecture

import com.rawr.camera.model.HighlightQuickMode
import com.rawr.camera.settings.model.CaptureSharpeningLevel
import com.rawr.camera.settings.model.DynamicRangeMethod
import com.rawr.camera.settings.model.LocalToneTuning
import com.rawr.camera.settings.model.RawrMaxShutter
import com.rawr.camera.settings.model.RawrMetering

/**
 * Typed commands for the compact viewfinder rail. Highlight events edit the
 * photo or video set, whichever the current capture mode renders with.
 */
sealed interface CaptureQuickEvent {
    data class SelectDcp(val lensId: String, val file: String?) : CaptureQuickEvent
    data object ToggleRawrAe : CaptureQuickEvent
    data class SetMetering(val metering: RawrMetering) : CaptureQuickEvent
    data class SetHighlightMode(val mode: HighlightQuickMode) : CaptureQuickEvent
    data class SetHighlightThreshold(val value: Float) : CaptureQuickEvent
    data class SetHighlightCompression(val value: Float) : CaptureQuickEvent
    /** Frames for the lens in use (its own multiframe tuning when it has one, else the shared one). */
    data class SetMultiframeFrames(val frames: Int) : CaptureQuickEvent
    data object ToggleOwnMultiframe : CaptureQuickEvent
    data object ToggleOwnLook : CaptureQuickEvent
    data class SetMaxShutter(val value: RawrMaxShutter) : CaptureQuickEvent
    /** Photo sharpening: off, or on at [level]. */
    data class SetSharpening(val enabled: Boolean, val level: CaptureSharpeningLevel) : CaptureQuickEvent
    /** Denoise master switch of the current capture mode. */
    data object ToggleDenoise : CaptureQuickEvent
    /** Exposure mode, ISO, shutter, EV, WB and focus back to automatic: the open camera, or every camera. */
    data class ResetCameraControls(val allCameras: Boolean) : CaptureQuickEvent
    data object UndoCameraControlsReset : CaptureQuickEvent
    data class SetVfControlVisible(val control: com.rawr.camera.settings.model.VfControl, val visible: Boolean) :
        CaptureQuickEvent
    data object ShowAllVfControls : CaptureQuickEvent
    /** Lens bar layout, edited from the eye panel so the bar itself is visible while choosing. */
    data class SetLensBarGrouping(val value: com.rawr.camera.settings.model.LensBarGrouping) :
        CaptureQuickEvent
    data class SetLensBarSize(val value: com.rawr.camera.settings.model.LensBarSize) : CaptureQuickEvent
    /** Photo Dynamic Range method (Off / Global / Local), as the look sheet's RANGE tab offers it. */
    data class SetDynamicRangeMethod(val method: DynamicRangeMethod) : CaptureQuickEvent
    /** Photo Dynamic Range Global strength (Low / Medium / Strong = AutoKeyExposure). */
    data class SetDynamicRangeStrength(val strength: com.rawr.camera.settings.model.AutoKeyExposure) : CaptureQuickEvent
    /** Photo Dynamic Range local switch (exposure fusion), independent from the global curve. */
    data class SetDynamicRangeLocal(val enabled: Boolean) : CaptureQuickEvent
    /** Local tonemapping strength: how far shadows may be brightened (EV), 1..3. */
    data class SetLocalToneShadowsEv(val shadowsEv: Float) : CaptureQuickEvent
    /** Local tonemapping (exposure fusion) tuning: highlights, sigma, blend scale, contrast boost. */
    data class SetLocalToneTuning(val tuning: LocalToneTuning) : CaptureQuickEvent
    /** vkdt local contrast (guided-filter clarity): the tuning this changes rides in LocalToneTuning. */
    data class SetLocalContrastTuning(val tuning: LocalToneTuning) : CaptureQuickEvent
    /** Dehaze (dark channel + two-input WGIF): strength/t0/radius/edges ride in LocalToneTuning. */
    data class SetDehazeTuning(val tuning: LocalToneTuning) : CaptureQuickEvent
}
