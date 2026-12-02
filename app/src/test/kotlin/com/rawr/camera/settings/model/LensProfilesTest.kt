package com.rawr.camera.settings.model

import kotlin.test.Test
import kotlin.test.assertEquals
import kotlin.test.assertNull
import kotlin.test.assertTrue

class LensProfilesTest {
    private val lens = LensProfile(name = "35", cameraId = "3")

    @Test
    fun photoCfaChangesKeepOnlyValidReducedOptionsAndInvalidDraftsAreRejected() {
        val reduced = LensSensorLayout(photoBlock = 4, photoOutput = "reduced", photoPhaseFit = true)
        assertEquals(reduced, reduced.withPhotoBlock(4))
        // Bayer keeps the reduced output (natural bin) but not the 4x4 phase fit.
        val bayer = reduced.withPhotoBlock(1)
        assertEquals("reduced", bayer.photoOutput)
        assertEquals(false, bayer.photoPhaseFit)
        assertEquals(emptyList(), validateLensProfile(lens.image { copy(sensorLayout = bayer) }, emptyList()))
        val bayer25 = LensSensorLayout(photoOutput = "reduced25")
        assertEquals(emptyList(), validateLensProfile(lens.image { copy(sensorLayout = bayer25) }, emptyList()))
        // Quad has no reduced output, but keeps the per-position correction (its gain field).
        val quad = reduced.withPhotoBlock(2)
        assertEquals("full", quad.photoOutput)
        assertEquals(true, quad.photoPhaseFit)
        assertEquals(emptyList(), validateLensProfile(lens.image { copy(sensorLayout = quad) }, emptyList()))
        val invalid = lens.image { copy(sensorLayout = reduced.copy(photoBlock = 2)) }
        assertTrue(validateLensProfile(invalid, emptyList()).contains("Reduced photo output needs a Bayer or 4×4 photo CFA"))
    }

    @Test
    fun rawEdgeCropsMustKeepTheColourOrderAndLeaveImage() {
        // Padded edges are multiples of the CFA period (2 for Bayer, 4 for a quad layout).
        val padded = lens.image { copy(cropEdges = LensCropEdges(bottom = 512), cropEdgesHighFps = LensCropEdges(bottom = 768)) }
        assertEquals(emptyList(), validateLensProfile(padded, emptyList()))
        assertTrue(validateLensProfile(lens.image { copy(cropEdges = LensCropEdges(bottom = 3)) }, emptyList())
            .contains("Bottom raw edge crop must be a multiple of 2"))
        assertTrue(validateLensProfile(lens.image { copy(cropEdgesHighFps = LensCropEdges(top = 6),
            sensorLayout = LensSensorLayout(block = 2)) }, emptyList())
            .contains("High-fps top raw edge crop must be a multiple of 4"))
        assertTrue(validateLensProfile(lens.image { copy(cropEdges = LensCropEdges(left = -2)) }, emptyList())
            .contains("Left raw edge crop can't be negative"))
    }

    @Test
    fun validLensHasNoProblems() {
        assertEquals(emptyList(), validateLensProfile(lens, emptyList()))
    }

    @Test
    fun parentButtonMustBeAnotherTopLevelButton() {
        val root = LensProfile("A", "2")
        val child = LensProfile("B", "2").copy(parentButton = "A")
        assertEquals(emptyList(), validateLensProfile(child, listOf(root)))
        assertTrue(validateLensProfile(LensProfile("B", "2").copy(parentButton = "X"), listOf(root))
            .contains("Parent button X is not another lens"))
        // A mode cannot take modes of its own.
        assertTrue(validateLensProfile(LensProfile("C", "2").copy(parentButton = "B"), listOf(root, child))
            .contains("Parent button B is not a top-level button"))
    }

    @Test
    fun aLensThatBecomesAModeTakesItsChildrenAlong() {
        val lenses = listOf(
            LensProfile("A", "2"),
            LensProfile("A1", "2").copy(parentButton = "A"),
            LensProfile("B", "2"),
            LensProfile("C", "2")
        )
        val next = lenses.saveLens("A", lenses.first().copy(parentButton = "B"))
        assertEquals("B", next.first { it.name == "A" }.parentButton)
        assertEquals("B", next.first { it.name == "A1" }.parentButton)
        // Renaming a button moves its children with it.
        val renamed = lenses.saveLens("A", lenses.first().copy(name = "Z"))
        assertEquals("Z", renamed.first { it.name == "A1" }.parentButton)
    }

    @Test
    fun deletingAButtonHandsItsModesToTheFirstModeInProfileOrder() {
        val lenses = listOf(
            LensProfile("A", "2"),
            LensProfile("A1", "2").copy(parentButton = "A"),
            LensProfile("A2", "2").copy(parentButton = "A"),
            LensProfile("B", "2")
        )
        val next = lenses.removeLens("A")
        assertEquals(listOf("A1", "A2", "B"), next.map { it.name })
        assertEquals("none", next.first { it.name == "A1" }.parentButton)
        assertEquals("A1", next.first { it.name == "A2" }.parentButton)
    }

    @Test
    fun nameIsRequiredShortAndUnique() {
        assertEquals(listOf("Name is required"), validateLensProfile(lens.copy(name = " "), emptyList()))
        assertEquals(
            listOf("Name must be at most $LENS_NAME_MAX_LENGTH characters"),
            validateLensProfile(lens.copy(name = "1".repeat(LENS_NAME_MAX_LENGTH + 1)), emptyList())
        )
        assertEquals(
            listOf("Another lens is named Tele"),
            validateLensProfile(lens.copy(name = "Tele"), listOf(lens.copy(name = "tele")))
        )
    }

    @Test
    fun staticLevelsNeedWhiteAboveBlack() {
        val bad = lens.image { copy(levels = LensLevels(isStatic = true, blackRggb = listOf(64f, 64f, 64f, 64f), white = 64f)) }
        assertEquals(listOf("White level must be above the black levels"), validateLensProfile(bad, emptyList()))
        val dynamic = lens.image { copy(levels = LensLevels(isStatic = false, white = 0f)) }
        assertEquals(emptyList(), validateLensProfile(dynamic, emptyList()))
    }

    @Test
    fun fixedFrameRateStaysWithinWhatNativeAccepts() {
        assertEquals(emptyList(), validateLensProfile(lens.session { copy(frameRate = MAX_FRAME_RATE) }, emptyList()))
        assertEquals(
            listOf("Fixed frame rate must be 0 to $MAX_FRAME_RATE"),
            validateLensProfile(lens.session { copy(frameRate = MAX_FRAME_RATE + 1) }, emptyList())
        )
    }

    @Test
    fun photoBufferCountIsValidatedBeforeSaving() {
        val photo = PhotoStreamSettings(RawStreamChoice(RawStreamFormat.Raw10, 8192, 6144))
        for (count in listOf(0, 2, 16)) {
            assertEquals(emptyList(), validateLensProfile(lens.streams { copy(photo = photo.copy(bufferCount = count)) }, emptyList()))
        }
        for (count in listOf(-1, 1, 17)) {
            assertEquals(listOf("Photo stream buffer count must be 2 to 16"),
                validateLensProfile(lens.streams { copy(photo = photo.copy(bufferCount = count)) }, emptyList()))
        }
    }

    @Test
    fun vendorKeysCheckValuesAgainstType() {
        assertNull(validateVendorKey(VendorKey("a", values = listOf(31.0))))
        assertEquals("a: enter at least one value", validateVendorKey(VendorKey("a")))
        assertEquals("a: Int32 needs whole numbers", validateVendorKey(VendorKey("a", values = listOf(1.5))))
        assertEquals(
            "a: value out of Byte range",
            validateVendorKey(VendorKey("a", type = VendorKeyType.Byte, values = listOf(256.0)))
        )
        assertNull(validateVendorKey(VendorKey("a", type = VendorKeyType.Float, values = listOf(1.5))))
        val badKey = lens.copy(vendorKeys = listOf(VendorKey("")))
        assertEquals(listOf("Key name is required"), validateLensProfile(badKey, emptyList()))
    }

    @Test
    fun vendorKeyNamesTrimEdgesButRejectPastedTypeAndValue() {
        assertNull(validateVendorKey(VendorKey(" \tvendor.mode\n", values = listOf(7.0))))
        for (name in listOf("vendor.mode\nInt32\n7", "vendor. mode", "vendor.\tmode")) {
            assertEquals(
                "Key name cannot contain whitespace; enter type and value in their separate fields",
                validateVendorKey(VendorKey(name, values = listOf(7.0)))
            )
        }
    }

    @Test
    fun listNeedsAnEnabledLens() {
        val problems = validateLensProfiles(listOf(lens.copy(enabled = false)))
        assertTrue("At least one lens must be enabled" in problems)
    }

    @Test
    fun valuesParseAndFormat() {
        assertEquals(listOf(1.0, 2.0, 3.0), parseVendorKeyValues("1, 2 3"))
        assertNull(parseVendorKeyValues("1, x"))
        assertEquals(emptyList(), parseVendorKeyValues(" "))
        assertEquals("1, 2", formatVendorKeyValues(listOf(1.0, 2.0), VendorKeyType.Int32))
        assertEquals("1.5", formatVendorKeyValues(listOf(1.5), VendorKeyType.Float))
    }
}
