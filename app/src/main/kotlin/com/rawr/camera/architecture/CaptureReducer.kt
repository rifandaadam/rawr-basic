package com.rawr.camera.architecture

import com.rawr.camera.model.*

/** Pure reducer for presentation-only capture-screen state. */
object CaptureReducer {
    fun reduce(state: CaptureUiState, action: PresentationCaptureAction): CaptureUiState = when (action) {
        is RestoreCapturePreferences -> {
            state.copy(
                jpegEnabled = action.jpegEnabled,
                dngEnabled = action.dngEnabled,
                grid = action.grid,
                armedOverlays = action.armedOverlays,
                falseColorManual = action.falseColorManual,
                activeScopes = action.activeScopes.distinct().take(3),
                expandedScope = state.expandedScope.takeIf(action.activeScopes::contains),
                waveformMode = action.waveformMode,
                filmSimEnabled = action.filmSimEnabled,
                experimentalMultiframeEnabled = action.experimentalMultiframeEnabled,
                multiframeForced = action.multiframeForced,
                multiframeAlgorithm = action.multiframeAlgorithm,
                multiframeFrames = action.multiframeFrames,
                captureLayout = action.captureLayout,
                captureMode = action.captureMode,
                videoResolution = action.videoResolution,
                videoFps = action.videoFps.coerceVideoFps(),
                videoLogEnabled = action.videoLogEnabled,
                videoAspect = action.videoAspect,
                photoAspect = action.photoAspect,
                selfTimer = action.selfTimer,
                // A restored preference never resumes a mid-flight countdown.
                selfTimerRemainingMs = null
            )
        }

        is SetOrientation -> {
            state.copy(orientation = action.value)
        }

        CycleOutputFormat -> {
            // A DNG-only lens shows DNG; the saved choice returns on other lenses.
            if (state.capabilities.dngOnly) state
            else CaptureOutputFormat.from(state.dngEnabled, state.jpegEnabled).next().let {
                state.copy(dngEnabled = it.dng, jpegEnabled = it.jpeg)
            }
        }

        ToggleMonitorPanel -> {
            state.copy(
                monitorPanelOpen = !state.monitorPanelOpen,
                whiteBalancePanelOpen = false,
                focus = state.focus.copy(selectorOpen = false)
            )
        }

        ToggleWhiteBalancePanel -> {
            state.copy(
                whiteBalancePanelOpen = !state.whiteBalancePanelOpen,
                monitorPanelOpen = false,
                focus = state.focus.copy(selectorOpen = false)
            )
        }

        ToggleWhiteBalancePick -> {
            state.copy(
                whiteBalancePickArmed = !state.whiteBalancePickArmed,
                whiteBalancePanelOpen = false,
                monitorPanelOpen = false,
                focus = state.focus.copy(selectorOpen = false)
            )
        }

        CloseTopBarPanels -> {
            state.copy(monitorPanelOpen = false, whiteBalancePanelOpen = false)
        }

        is SetControlSurfaceStyle -> {
            state.copy(controlSurfaceStyle = action.style)
        }

        is SetLensBarGrouping -> {
            state.copy(lensBarGrouping = action.value)
        }

        is SetLensBarSize -> {
            state.copy(lensBarSize = action.value)
        }

        is SetCaptureLayout -> {
            state.copy(captureLayout = action.layout)
        }

        is SetCaptureMode -> {
            if (action.mode == state.captureMode) {
                state
            } else {
                state.copy(
                    captureMode = action.mode,
                    selfTimerRemainingMs = null,
                    selfTimerRunId = state.selfTimerRunId + 1L
                )
            }
        }

        CycleVideoResolution -> {
            state.copy(videoResolution = state.videoResolution.next())
        }

        is SetPhotoAspect -> state.copy(photoAspect = action.value)
        is SetVideoAspect -> if (state.captureMode == CaptureMode.Video) state.copy(videoAspect = action.value) else state
        ToggleVideoLog -> if (state.captureMode == CaptureMode.Video) state.copy(videoLogEnabled = !state.videoLogEnabled) else state

        CycleVideoFps -> {
            val next = VIDEO_FPS_CHOICES.getOrNull(VIDEO_FPS_CHOICES.indexOf(state.videoFps) + 1)
            state.copy(videoFps = next ?: VIDEO_FPS_CHOICES.first())
        }

        CycleSelfTimer -> {
            state.copy(
                selfTimer = com.rawr.camera.settings.model.SelfTimer.nextCaptureOption(state.selfTimer),
                selfTimerRemainingMs = null,
                selfTimerRunId = state.selfTimerRunId + 1L
            )
        }

        is SetCaptureSelfTimer -> {
            if (action.value == state.selfTimer) {
                state
            } else {
                state.copy(
                    selfTimer = action.value,
                    selfTimerRemainingMs = null,
                    selfTimerRunId = state.selfTimerRunId + 1L
                )
            }
        }

        CancelSelfTimer -> {
            if (state.selfTimerRemainingMs == null) {
                state
            } else {
                state.copy(
                    selfTimerRemainingMs = null,
                    selfTimerRunId = state.selfTimerRunId + 1L
                )
            }
        }

        StartSelfTimerCountdown -> {
            val seconds = state.selfTimer.seconds
            if (seconds <= 0 || state.selfTimerRemainingMs != null) {
                state
            } else {
                state.copy(
                    selfTimerRemainingMs = seconds * 1000L,
                    selfTimerRunId = state.selfTimerRunId + 1L
                )
            }
        }

        is TickSelfTimer -> {
            val remaining = state.selfTimerRemainingMs ?: return state
            if (action.runId != state.selfTimerRunId) {
                state
            } else if (action.remainingMs <= 0L || remaining <= 0L) {
                state.copy(selfTimerRemainingMs = null)
            } else {
                state.copy(selfTimerRemainingMs = action.remainingMs)
            }
        }

        ToggleFilmSim -> {
            state.copy(filmSimEnabled = !state.filmSimEnabled)
        }

        ToggleMultiframe -> {
            // A lens whose still route forces multiframe keeps it on: the toggle would otherwise turn the burst off under
            // a route that cannot run without it (the next preferences push would flip it back anyway).
            if (state.multiframeForced) state
            else state.copy(experimentalMultiframeEnabled = !state.experimentalMultiframeEnabled)
        }

        is ToggleOverlayArmed -> {
            state.copy(
                armedOverlays =
                    if (action.overlay in state.armedOverlays) state.armedOverlays - action.overlay
                    else state.armedOverlays + action.overlay
            )
        }

        is ToggleFalseColor -> {
            state.copy(falseColorManual = !state.falseColorManual)
        }

        is ToggleScope -> {
            state.toggleScope(action.scope)
        }

        ToggleWaveformMode -> {
            // Rawr 17U fork: luma -> RGB -> parade -> luma
            state.copy(
                waveformMode =
                    when (state.waveformMode) {
                        WaveformMode.Luma -> WaveformMode.RgbOverlay
                        WaveformMode.RgbOverlay -> WaveformMode.RgbParade
                        WaveformMode.RgbParade -> WaveformMode.Luma
                    }
            )
        }

        is ToggleScopeExpanded -> {
            if (action.scope in state.activeScopes) {
                state.copy(expandedScope = if (state.expandedScope == action.scope) null else action.scope)
            } else {
                state
            }
        }

        OpenFocusSelector -> {
            state.copy(
                focus = state.focus.copy(selectorOpen = true),
                monitorPanelOpen = false,
                whiteBalancePanelOpen = false
            )
        }

        CloseFocusSelector -> {
            state.copy(focus = state.focus.copy(selectorOpen = false))
        }
    }

    private fun Int.coerceVideoFps(): Int = if (this in VIDEO_FPS_CHOICES) this else 30

    private fun CaptureUiState.toggleScope(scope: ScopeType): CaptureUiState {
        val active = if (scope in activeScopes) activeScopes - scope else activeScopes + scope
        return copy(
            activeScopes = active,
            expandedScope = expandedScope.takeIf(active::contains)
        )
    }
}
