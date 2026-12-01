package com.rawr.basic.model

import com.rawr.basic.architecture.CaptureReducer
import com.rawr.basic.architecture.CycleOutputFormat
import com.rawr.basic.fixtures.CaptureFixtures
import kotlin.test.*

class CaptureOutputFormatTest {
    @Test fun cycleAlwaysSavesAnOutputAndReturnsToDefault() {
        var state = CaptureUiState(CaptureFixtures.baseline())
        for (expected in listOf(CaptureOutputFormat.Jpeg, CaptureOutputFormat.Dng, CaptureOutputFormat.DngAndJpeg)) {
            state = CaptureReducer.reduce(state, CycleOutputFormat)
            assertEquals(expected, CaptureOutputFormat.from(state.dngEnabled, state.jpegEnabled))
            assertTrue(state.dngEnabled || state.jpegEnabled)
        }
    }
    @Test fun legacyDefaultsAndInvalidEmptyChoicePreserveDng() {
        assertEquals(CaptureOutputFormat.DngAndJpeg, CaptureOutputFormat.from(true, true))
        assertEquals(CaptureOutputFormat.Dng, CaptureOutputFormat.from(true, false))
        assertEquals(CaptureOutputFormat.Dng, CaptureOutputFormat.from(false, false))
    }
}
