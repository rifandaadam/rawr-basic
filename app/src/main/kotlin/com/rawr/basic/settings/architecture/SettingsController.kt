package com.rawr.basic.settings.architecture

import com.rawr.basic.settings.model.SettingsUiState
import kotlinx.coroutines.flow.StateFlow

fun interface SettingsDispatch {
    fun invoke(action: SettingsAction)
}

interface SettingsController {
    val state: StateFlow<SettingsUiState>

    fun dispatch(action: SettingsAction)
}
