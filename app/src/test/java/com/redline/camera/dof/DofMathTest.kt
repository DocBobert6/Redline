package com.redline.camera.dof

import org.junit.Assert.assertEquals
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

/** B31: phone-equivalent aperture, focus distance, the dial, focus-point mapping and the DOF report. */
class DofMathTest {
    @Test
    fun phoneEquivalentApertureFromSensorAndCrop() {
        // A full-frame 36 mm wide sensor at f/2.8, uncropped: the equivalent is the f-number itself.
        assertEquals(2.8, DofMath.phoneEquivalentAperture(2.8, 36.0, 1.0)!!, 1e-9)
        // A 6.4 mm wide phone sensor at f/1.7: 1.7 x 36 / 6.4 = 9.5625; a 1.4x crop (35 mm stop from a 25 mm main)
        // narrows the sensor area used to 6.4 / 1.4 mm, so the equivalent grows by 1.4.
        assertEquals(9.5625, DofMath.phoneEquivalentAperture(1.7, 6.4, 1.0)!!, 1e-9)
        assertEquals(9.5625 * 1.4, DofMath.phoneEquivalentAperture(1.7, 6.4, 1.0 / 1.4)!!, 1e-9)
        assertNull(DofMath.phoneEquivalentAperture(null, 6.4, 1.0))
        assertNull(DofMath.phoneEquivalentAperture(1.7, 0.0, 1.0))
        // Physical active width: sensor width x active / pixel array.
        assertEquals(6.0, DofMath.activeWidthMm(6.4, 3750, 4000)!!, 1e-9)
        assertEquals(6.4, DofMath.activeWidthMm(6.4, 0, 0)!!, 1e-9)
        assertNull(DofMath.activeWidthMm(null, 4000, 4000))
    }

    @Test
    fun cropFractionFollowsTheRawCrop() {
        // 4:3 active array: the 3:2 crop keeps the full width at 1x, 1/z of it at z.
        assertEquals(1.0, DofMath.cropWidthFraction(4000, 3000, 1.0), 1e-3)
        assertEquals(1 / 1.4, DofMath.cropWidthFraction(4000, 3000, 1.4), 2e-3)
        // 16:9: the 3:2 crop is height-limited (1.5 x 2250 / 4000).
        assertEquals(1.5 * 2250 / 4000, DofMath.cropWidthFraction(4000, 2250, 1.0), 2e-3)
        // Combined: 24 mm-class phone at the 35 stop.
        val n = DofMath.phoneEquivalentAperture(1.7, 6.4, DofMath.cropWidthFraction(4000, 3000, 35.0 / 25.0))!!
        assertEquals(1.7 * 36 / 6.4 * 1.4, n, 0.05)
    }

    @Test
    fun focusDistanceFromDiopters() {
        val af = DofMath.focusDistance(0.5f, 2, 35.0, 2.8)
        assertEquals(2.0, af.metres, 1e-9)
        assertEquals(DofMath.SOURCE_AF, af.source)
        assertEquals(0.5, af.diopters!!, 1e-9)
        assertEquals(0.25, DofMath.focusDistance(4f, 1, 35.0, 2.8).metres, 1e-9)
        assertEquals(DofMath.SOURCE_AF_UNCALIBRATED, DofMath.focusDistance(4f, DofMath.CALIBRATION_UNCALIBRATED, 35.0, 2.8).source)
        // Macro values clamp at the closest accepted distance.
        assertEquals(DofMath.MIN_FOCUS_M, DofMath.focusDistance(50f, 2, 35.0, 2.8).metres, 1e-9)
        // 0 (infinity) or missing: the hyperfocal distance of the virtual lens, f^2 / (N c) + f.
        val h = DofMath.focusDistance(0f, 2, 35.0, 2.8)
        assertEquals(DofMath.SOURCE_HYPERFOCAL, h.source)
        assertEquals((35.0 * 35.0 / (2.8 * 0.03) + 35.0) / 1000.0, h.metres, 1e-9)
        assertEquals(14.618, h.metres, 1e-3)
        assertEquals(DofMath.SOURCE_HYPERFOCAL, DofMath.focusDistance(null, null, 50.0, 4.0).source)
        assertEquals(DofMath.SOURCE_HYPERFOCAL, DofMath.focusDistance(Float.NaN, null, 50.0, 4.0).source)
    }

    @Test
    fun dialIsThirdStopsFrom28To22() {
        val a = DofMath.APERTURES
        assertEquals(2.8f, a.first())
        assertEquals(22f, a.last())
        assertEquals(19, a.size) // 6 stops x 3 + 1
        // f-number x 2^(1/6) per third of a stop (the marked values are rounded, so each step is 0.5-1.5 thirds)
        fun thirds(x: Float, y: Float) = 6 * Math.log(y.toDouble() / x) / Math.log(2.0)
        for (i in 1 until a.size) assertEquals("step ${a[i - 1]} -> ${a[i]}", 1.0, thirds(a[i - 1], a[i]), 0.5)
        assertEquals(18.0, thirds(a.first(), a.last()), 0.3)
        assertEquals(4f, DofMath.snap(4.1f))
        assertEquals(2.8f, DofMath.snap(1.4f))
        assertEquals(22f, DofMath.snap(32f))
        assertEquals(2.8f, DofMath.snap(Float.NaN))
        assertEquals(3.2f, DofMath.step(2.8f, 1))
        assertEquals(2.8f, DofMath.step(2.8f, -1))
        assertEquals(22f, DofMath.step(20f, 5))
        assertEquals("f/2.8", DofMath.label(2.8f))
        assertEquals("f/4", DofMath.label(4f))
        assertEquals("f/11", DofMath.label(11f))
    }

    @Test
    fun virtualFocalHonestStopsKeepTheirLabel() {
        assertEquals(70.0, DofMath.virtualFocalMm(70, 69.5f), 1e-9)
        assertEquals(25.5, DofMath.virtualFocalMm(24, 25.5f), 1e-6)
        assertEquals(35.0, DofMath.virtualFocalMm(35, null), 1e-9)
    }

    @Test
    fun focusPointMapping() {
        // B31.1: the tap is a frame region (normalised in the stop's 3:2 frame = the still), so it maps as is at every
        // zoom (alpha.1 pushed it through the zoomed RAW crop again: a tap at 0.25 landed at 0 at 50 mm).
        assertEquals(0.25 to 0.4, DofMath.tapInStill(0.25, 0.4))
        assertEquals(0.5 to 0.5, DofMath.tapInStill(0.5, 0.5))
        assertEquals(0.0 to 1.0, DofMath.tapInStill(-0.1, 1.3))
        // Upright <-> still for every rotation.
        for (rot in listOf(0, 90, 180, 270, -90, 450)) {
            val (x, y) = DofMath.uprightToStill(0.2, 0.7, rot)
            val (u, v) = DofMath.stillToUpright(x, y, rot)
            assertEquals(0.2, u, 1e-12)
            assertEquals(0.7, v, 1e-12)
        }
        // 90 degrees clockwise to upright: the still's top-left is the upright top-right.
        assertEquals(1.0 to 0.0, DofMath.stillToUpright(0.0, 0.0, 90))
    }

    /**
     * B31.1: a re-edit tap on the upright picture lands on the same scene point in the still (and so in the depth map,
     * which depth_post rotates back to the still's orientation: x = v, y = H - 1 - u at 90, etc.) for 90/180/270. A
     * marker at still (0.1, 0.2) (a face near the still's top-left) is found where the upright picture shows it.
     */
    @Test
    fun reeditTapFollowsTheRotation() {
        val still = 0.1 to 0.2
        val upright = mapOf(
            90 to (0.8 to 0.1), // the still's left edge is the upright top (turned clockwise)
            180 to (0.9 to 0.8),
            270 to (0.2 to 0.9),
            0 to (0.1 to 0.2)
        )
        for ((rot, uv) in upright) {
            val (u, v) = DofMath.stillToUpright(still.first, still.second, rot)
            assertEquals("rot $rot u", uv.first, u, 1e-12)
            assertEquals("rot $rot v", uv.second, v, 1e-12)
            val (x, y) = DofMath.uprightToStill(uv.first, uv.second, rot)
            assertEquals("rot $rot x", still.first, x, 1e-12)
            assertEquals("rot $rot y", still.second, y, 1e-12)
        }
        // The same convention as depth_post's uprightToSensor on a W x H still (pixel centres): upright (u, v) of the
        // rotated picture -> still pixel.
        val w = 30
        val h = 20
        for (rot in listOf(90, 180, 270)) {
            val uw = if (rot == 180) w else h
            val uh = if (rot == 180) h else w
            for ((pu, pv) in listOf(3 to 4, 0 to 0, uw - 1 to uh - 1)) {
                val (sx, sy) = when (rot) {
                    90 -> pv to h - 1 - pu
                    180 -> w - 1 - pu to h - 1 - pv
                    else -> w - 1 - pv to pu
                }
                val (x, y) = DofMath.uprightToStill((pu + 0.5) / uw, (pv + 0.5) / uh, rot)
                assertEquals("rot $rot x", (sx + 0.5) / w, x, 1e-9)
                assertEquals("rot $rot y", (sy + 0.5) / h, y, 1e-9)
            }
        }
    }

    /** B31.1: no tap: the focus lands on the main person, never between two masked regions. */
    @Test
    fun personFocusPointStaysOnThePerson() {
        val w = 60
        val h = 40
        val m = FloatArray(w * h)
        // a child in the middle-left and a near adult leg along the right edge, both masked
        for (y in 12 until 30) for (x in 14 until 30) m[y * w + x] = 1f
        for (y in 0 until 40) for (x in 50 until 60) m[y * w + x] = 1f
        val c = DofMath.maskCentroid(m, w, h)!!
        val cx = (c.first * w).toInt()
        val cy = (c.second * h).toInt()
        assertTrue("the plain centroid falls between them", m[cy * w + cx] < 0.5f)
        val p = DofMath.personFocusPoint(m, w, h)!!
        val px = (p.first * w).toInt()
        val py = (p.second * h).toInt()
        assertTrue("on the mask", m[py * w + px] >= 0.5f)
        assertTrue("on the central person", px in 14 until 30 && py in 12 until 30)
        assertNull(DofMath.personFocusPoint(FloatArray(w * h), w, h))
    }

    @Test
    fun personCentroid() {
        val w = 40
        val h = 20
        val m = FloatArray(w * h)
        for (y in 5 until 15) for (x in 10 until 20) m[y * w + x] = 1f
        val c = DofMath.maskCentroid(m, w, h)
        assertNotNull(c)
        assertEquals(15.0 / w, c!!.first, 1e-9)
        assertEquals(10.0 / h, c.second, 1e-9)
        assertNull(DofMath.maskCentroid(FloatArray(w * h), w, h))
        val tiny = FloatArray(w * h).also { it[0] = 1f }
        assertNull(DofMath.maskCentroid(tiny, w, h))
    }

    @Test
    fun reportRecordsAppliedAndSkips() {
        var r = DofReport()
        assertTrue(r.statusLine().contains("no shots yet"))
        r = r.record(
            DofShot(
                base = "a",
                applied = true,
                aperture = 2.8f,
                depthMs = 160,
                bokehMs = 900,
                confidence = 0.8,
                shutterToSavedMs = 2600
            )
        )
        r = r.record(DofShot(base = "b", applied = false, reason = "rapid fire (2 queued)", aperture = 2.8f))
        r = r.record(DofShot(base = "c", applied = false, reason = "low confidence (0.20 < 0.35)", aperture = 2.8f))
        r = r.fps(29.5).fps(27.0).fps(30.0)
        assertEquals(3, r.shots)
        assertEquals(1, r.applied)
        assertEquals(mapOf("rapid fire" to 1, "low confidence" to 1), r.skips)
        assertEquals(27.0, r.previewFpsMin!!, 1e-9)
        val m = r.toMap()
        assertEquals(900L, m["max_bokeh_ms"])
        assertEquals(2600L, m["max_shutter_to_saved_ms_applied"])
        assertTrue(r.statusLine().contains("last saved sharp: low confidence"))
        assertTrue(DofReport(enabled = false).statusLine().startsWith("Off"))
        assertEquals("depth engine not ready", DofReport.skipKey("depth engine not ready (warming up)"))
        assertEquals("bokeh error", DofReport.skipKey("bokeh error: IllegalStateException: x"))
    }

    // B40: a 60 x 40 scene: background at relative depth 0.05, a person (mask 1) at 0.8 in columns 30..44.
    private val sw = 60
    private val sh = 40
    private val sceneDepth = FloatArray(sw * sh) { i -> if (i % sw in 30..44) 0.8f else 0.05f }
    private val sceneMask = FloatArray(sw * sh) { i -> if (i % sw in 30..44) 1f else 0f }

    private fun af(diopters: Float) = DofMath.focusDistance(diopters, 2, 50.0, 2.8)

    @Test
    fun tapOnPersonIsKept() {
        val c = DofMath.chooseFocus(0.6 to 0.5, false, sceneDepth, sceneMask, sw, sh, af(0.8f))
        assertEquals(DofMath.POINT_TAP, c.point)
        assertEquals(0.6, c.x, 1e-9)
        assertEquals(0.5, c.y, 1e-9)
    }

    @Test
    fun tapJustBesidePersonSnapsWhenAfMatchesPerson() {
        // tap 2 px left of the person (2 / 72 of the diagonal), on the background; AF at 1.25 m, the person's distance
        val c = DofMath.chooseFocus(28.5 / sw to 0.5, false, sceneDepth, sceneMask, sw, sh, af(0.8f))
        assertEquals(DofMath.POINT_TAP_SNAPPED, c.point)
        assertTrue(c.x * sw >= 30 && c.x * sw <= 45)
        assertEquals(0.5, c.y, 0.05)
        assertEquals(0.8, c.personDepth!!, 1e-6)
        assertEquals(0.05, c.tapDepth!!, 1e-6)
        assertEquals(DofMath.SNAP_CHECK_AF, c.snapCheck)
        // the bokeh's own sample at the snapped point is on the person and at its depth
        assertEquals(1.0, DofMath.windowMedian(sceneMask, sw, sh, c.x, c.y), 1e-9)
        assertEquals(0.8, DofMath.windowMedian(sceneDepth, sw, sh, c.x, c.y), 1e-6)
    }

    @Test
    fun tapOnBackgroundWithAfOnBackgroundIsKept() {
        // far from the person: never a snap candidate
        val far = DofMath.chooseFocus(0.1 to 0.5, false, sceneDepth, sceneMask, sw, sh, af(0.03f))
        assertEquals(DofMath.POINT_TAP, far.point)
        assertEquals(0.1, far.x, 1e-9)
        // just beside the person, but the AF reads the background's distance (33 m): the tap was meant
        val beside = DofMath.chooseFocus(28.5 / sw to 0.5, false, sceneDepth, sceneMask, sw, sh, af(0.03f))
        assertEquals(DofMath.POINT_TAP, beside.point)
        assertEquals(28.5 / sw, beside.x, 1e-9)
        // beside the person without an AF distance (hyperfocal default): kept
        val noAf = DofMath.chooseFocus(28.5 / sw to 0.5, false, sceneDepth, sceneMask, sw, sh, af(0f))
        assertEquals(DofMath.POINT_TAP, noAf.point)
        // just outside the snap radius (6 % of the diagonal = 4.3 px): kept even with AF on the person
        val wide = DofMath.chooseFocus(25.0 / sw to 0.5, false, sceneDepth, sceneMask, sw, sh, af(0.8f))
        assertEquals(DofMath.POINT_TAP, wide.point)
    }

    // B33: a near wall beside a close person, with farther background: a window at relative depth 0 (columns 0..9, the
    // far anchor), the wall at 0.35 (columns 10..29 and 45..59), the person (mask 1) at 1.0 (columns 30..44). Person
    // 0.6 m (1.67 D), wall 1.5 m (0.67 D). [hair]: columns 28..29 at the person's depth but outside the mask.
    private fun wallScene(hair: Boolean): Pair<FloatArray, FloatArray> {
        val d = FloatArray(sw * sh) { i ->
            when (i % sw) {
                in 0..9 -> 0f
                in 30..44 -> 1f
                in 28..29 -> if (hair) 1f else 0.35f
                else -> 0.35f
            }
        }
        return d to FloatArray(sw * sh) { i -> if (i % sw in 30..44) 1f else 0f }
    }

    @Test
    fun tapJustOffMovingChildSnapsWhenAfConfirmsPerson() {
        // the child moved after the AF locked at 0.6 m; the tap (3 px = 4.2 % of the diagonal, outside the edge band) now
        // lands on the wall behind him: the AF reading is nearer the person by more than a factor of 2 -> snap
        val (d, m) = wallScene(hair = false)
        val c = DofMath.chooseFocus(27.5 / sw to 0.5, false, d, m, sw, sh, af(1f / 0.6f), 0.22)
        assertEquals(DofMath.POINT_TAP_SNAPPED, c.point)
        assertEquals(DofMath.SNAP_CHECK_AF, c.snapCheck)
        assertTrue(c.x * sw >= 30 && c.x * sw <= 45)
        assertEquals(0.35, c.tapDepth!!, 1e-6)
        assertEquals(1.0, c.personDepth!!, 1e-6)
        assertTrue(c.personGapDiag!! > DofMath.SNAP_BAND_DIAG && c.personGapDiag!! < DofMath.SNAP_RADIUS_DIAG)
    }

    @Test
    fun deliberateTapOnWallBehindCloseNearPersonIsKept() {
        // B40 false positive: the AF read the wall (1.5 m) and the nominal 1 D scale put that reading nearer the person
        // than the wall, so B40 snapped. B33: not by a factor of 2, and the wall is not at the person's depth -> kept,
        // just outside the edge band and inside it alike
        val (d, m) = wallScene(hair = false)
        for (tx in listOf(27.5, 28.5)) {
            val c = DofMath.chooseFocus(tx / sw to 0.5, false, d, m, sw, sh, af(1f / 1.5f), 0.22)
            assertEquals("tap at column $tx", DofMath.POINT_TAP, c.point)
            assertEquals(tx / sw, c.x, 1e-9)
            assertEquals(DofMath.SNAP_CHECK_REFUSED, c.snapCheck)
        }
        assertTrue(DofMath.chooseFocus(28.5 / sw to 0.5, false, d, m, sw, sh, af(1f / 1.5f)).personGapDiag!! <= DofMath.SNAP_BAND_DIAG)
    }

    @Test
    fun edgeBandTapAtPersonDepthSnaps() {
        // a tap on the person's hair just outside the mask (2 px = 2.8 % of the diagonal), at the person's depth: the edge
        // band snaps it whatever the nominal comparison says (the AF and the tap agree)
        val (d, m) = wallScene(hair = true)
        val c = DofMath.chooseFocus(28.5 / sw to 0.5, false, d, m, sw, sh, af(1f / 0.6f), 0.22)
        assertEquals(DofMath.POINT_TAP_SNAPPED, c.point)
        assertEquals(DofMath.SNAP_CHECK_BAND, c.snapCheck)
        // the same tap 2 px further out (outside the band, its window on the wall) with the AF on the wall: kept
        val far = DofMath.chooseFocus(26.5 / sw to 0.5, false, d, m, sw, sh, af(1f / 1.5f), 0.22)
        assertEquals(DofMath.POINT_TAP, far.point)
    }

    @Test
    fun afToleranceFromThePhoneDepthOfField() {
        assertEquals(18.7 * 0.03 / 2500.0 * 1000.0, DofMath.afToleranceDiopters(50.0, 18.7), 1e-9)
        assertTrue(DofMath.afToleranceDiopters(24.0, 9.0) > DofMath.afToleranceDiopters(70.0, 26.2))
        assertEquals(DofMath.SNAP_AF_TOL_DIOPTERS, DofMath.afToleranceDiopters(50.0, null), 1e-12)
    }

    @Test
    fun viewfinderThreadsFollowThePreviewHeadroom() {
        assertEquals(3, DofMath.viewfinderThreads(null, 3, 3, 4))
        // B33.2: the viewfinder budget is capped at 3 (one big core left to the camera): never 4
        assertEquals(3, DofMath.viewfinderThreads(30.0, 3, DofStage.VF_THREADS, DofStage.VF_MAX_THREADS))
        assertEquals(4, DofMath.viewfinderThreads(29.9, 3, 3, 4))
        assertEquals(4, DofMath.viewfinderThreads(30.0, 4, 3, 4))
        assertEquals(4, DofMath.viewfinderThreads(29.6, 4, 3, 4))
        assertEquals(3, DofMath.viewfinderThreads(29.0, 4, 3, 4))
        assertEquals(3, DofMath.viewfinderThreads(Double.NaN, 3, 3, 4))
    }

    @Test
    fun staleTapFallsBackToPerson() {
        val c = DofMath.chooseFocus(0.1 to 0.5, true, sceneDepth, sceneMask, sw, sh, af(0.03f))
        assertEquals(DofMath.POINT_TAP_STALE_PERSON, c.point)
        assertTrue(c.x * sw >= 30 && c.x * sw <= 45)
        // no person: the stale tap is still better than the centre
        val none = DofMath.chooseFocus(0.1 to 0.5, true, sceneDepth, FloatArray(sw * sh), sw, sh, af(0.03f))
        assertEquals(DofMath.POINT_TAP, none.point)
        // no tap: the person, as before
        assertEquals(DofMath.POINT_PERSON, DofMath.chooseFocus(null, false, sceneDepth, sceneMask, sw, sh, af(0.8f)).point)
    }

    @Test
    fun tapStaleness() {
        assertTrue(!DofMath.tapStale(2000L, locked = false))
        assertTrue(DofMath.tapStale(DofMath.TAP_STALE_MS + 1, locked = false))
        assertTrue(!DofMath.tapStale(60_000L, locked = true))
        assertTrue(DofMath.tapStale(500L, locked = false, afRescanned = true))
        assertTrue(DofMath.tapStale(500L, locked = false, panShare = 0.6))
        assertTrue(!DofMath.tapStale(500L, locked = false, panShare = 0.3))
    }

    // B33.1: a close object (depth 0.8) on a background (0.1), no person; 60 x 40 depth grid.
    private val cw = 60
    private val ch = 40
    private val closeDepth = FloatArray(cw * ch) { i -> if (i % cw in 20..39 && i / cw in 10..34) 0.8f else 0.1f }

    private fun closeAf(m: Double) = DofMath.FocusDistance(m, DofMath.SOURCE_AF, 1.0 / m)

    @Test
    fun closeRangeBandAndChecks() {
        val tol = DofMath.afToleranceDiopters(28.0, 13.1)
        // beyond close range: nothing to do
        val far = DofMath.closeRange(closeDepth, null, cw, ch, 0.5, 0.5, closeAf(1.0), 0.9, tol)
        assertEquals(0.0, far.bandDiopters, 0.0)
        assertNull(far.skip)
        // on the object at 0.19 m: the band is the phone's depth of field, no skip
        val on = DofMath.closeRange(closeDepth, null, cw, ch, 0.5, 0.5, closeAf(0.19), 0.6, tol)
        assertEquals(tol, on.bandDiopters, 1e-12)
        assertNull(on.skip)
        assertEquals(0.0, on.mismatchDiopters!!, 1e-9)
        // a non-person subject with the device run's confidence (0.47): saved sharp
        val low = DofMath.closeRange(closeDepth, null, cw, ch, 0.5, 0.5, closeAf(0.19), 0.47, tol)
        assertTrue(low.skip!!.startsWith(DofMath.SKIP_CLOSE_CONFIDENCE))
        // a tap just off the object's top edge: the point's depth is the background, the AF window holds the object
        val edge = DofMath.closeRange(closeDepth, null, cw, ch, 0.5, 9.0 / ch, closeAf(0.187), 0.6, tol)
        assertTrue("skip: ${edge.skip}", edge.skip?.startsWith(DofMath.SKIP_CLOSE_MISMATCH) == true)
        assertTrue(edge.mismatchDiopters!! > tol)
        assertEquals("close-range focus depth mismatch", DofReport.skipKey(edge.skip!!))
        // on a person (mask at the point): the matte handles the edges, only the band
        val mask = FloatArray(cw * ch) { i -> if (closeDepth[i] > 0.5f) 1f else 0f }
        val person = DofMath.closeRange(closeDepth, mask, cw, ch, 0.5, 0.5, closeAf(0.3), 0.4, tol)
        assertNull(person.skip)
        assertEquals(tol, person.bandDiopters, 1e-12)
        // no AF reading: nothing
        assertEquals(0.0, DofMath.closeRange(closeDepth, null, cw, ch, 0.5, 0.5, null, 0.9, tol).bandDiopters, 0.0)
    }

    /** B33.2: a small object read as a person (device run 2026-12-01) vs a real close person and a far one. */
    @Test
    fun personCheckNeedsAPlausiblePerson() {
        val w = 144
        val h = 96
        fun box(x0: Int, x1: Int, y0: Int, y1: Int, p: Float) = FloatArray(w * h) { i ->
            val x = i % w
            val y = i / w
            if (x in x0 until x1 && y in y0 until y1) p else 0.02f
        }
        fun af(m: Double) = DofMath.FocusDistance(m, DofMath.SOURCE_AF, 1.0 / m)
        // the object: half the frame's long side at 0.19 m, 35 mm: 0.5 x 0.19 x 36 / 35 = 0.098 m, confident mask
        val obj = box(40, 112, 20, 80, 0.95f)
        // B33.3: with a face (else under 0.3 m nothing is a person); the extent between the 5 % percentiles: 66 px of 144
        val small = DofMath.personCheck(obj, w, h, af(0.19), 35.0, faces = 1)
        assertTrue(!small.person)
        assertTrue(small.reason, small.reason.startsWith("too small for a person"))
        assertEquals(0.0896, small.extentM!!, 0.002)
        // the same mask at 0.45 m (0.23 m): a face fills it
        assertTrue(DofMath.personCheck(obj, w, h, af(0.45), 35.0).person)
        // beyond close range the size is not judged (the AF may be on something else)
        assertTrue(DofMath.personCheck(obj, w, h, af(1.5), 35.0).person)
        // an uncalibrated or default focus distance: size not judged
        assertTrue(DofMath.personCheck(obj, w, h, DofMath.FocusDistance(0.19, DofMath.SOURCE_AF_UNCALIBRATED, 5.0), 35.0).person)
        // a lukewarm mask (segmenter unsure) is not a person at any distance
        val unsure = DofMath.personCheck(box(40, 112, 20, 80, 0.6f), w, h, af(1.5), 35.0)
        assertTrue(!unsure.person)
        assertTrue(unsure.reason, unsure.reason.startsWith("low person probability"))
        // nothing (or too little) above 0.5
        assertEquals(DofMath.PERSON_NONE, DofMath.personCheck(box(0, 3, 0, 3, 0.9f), w, h, af(1.5), 35.0).reason)
        assertEquals(DofMath.PERSON_NONE, DofMath.personCheck(null, w, h, af(1.5), 35.0).reason)
        assertEquals("person (p 0.95)", DofMath.personCheck(obj, w, h, af(1.5), 35.0).reason)
    }

    /** B33.3: the 12:33 run: a small object at 0.19 m still passed, its "person" region joined with the screen behind. */
    @Test
    fun personCheckB333() {
        val w = 144
        val h = 96
        fun af(m: Double) = DofMath.FocusDistance(m, DofMath.SOURCE_AF, 1.0 / m)
        fun region(p: Float, inside: (Int, Int) -> Boolean) = FloatArray(w * h) { i -> if (inside(i % w, i / w)) p else 0.02f }
        val big = region(0.95f) { x, y -> x in 10 until 134 && y in 5 until 90 }
        // at or under 0.3 m: no face, no person, whatever the mask
        val close = DofMath.personCheck(big, w, h, af(0.187), 35.0)
        assertTrue(!close.person)
        assertTrue(close.reason, close.reason.startsWith("too close for a person without a face"))
        assertTrue(DofMath.personCheck(big, w, h, af(0.187), 35.0, faces = 1).person)
        // a face-sized object with a thin stray arm (bounding box 0.35 m, the body of the region 0.11 m) at 0.4 m
        val ragged = region(0.95f) { x, y -> (x in 60 until 90 && y in 30 until 70) || (y == 50 && x in 20 until 144) }
        val r = DofMath.personCheck(ragged, w, h, af(0.4), 35.0)
        assertTrue(r.reason, !r.person && r.reason.startsWith("too small for a person"))
        // an ambiguous (p 0.75) plain box is not a person; with a head on shoulders it is
        val boxy = region(0.75f) { x, y -> x in 40 until 104 && y in 10 until 96 }
        val b = DofMath.personCheck(boxy, w, h, af(1.5), 35.0)
        assertTrue(b.reason, !b.person && b.reason.startsWith("ambiguous region"))
        val bust = region(0.75f) { x, y -> (y in 10 until 40 && x in 60 until 84) || (y in 40 until 96 && x in 30 until 114) }
        assertTrue(DofMath.personCheck(bust, w, h, af(1.5), 35.0).person)
        // upright matters: a bust lying on its side in the still, head at the right (rotation 270 puts it on top, 90 under)
        val side = region(0.75f) { x, y -> (x in 104 until 134 && y in 36 until 60) || (x in 48 until 104 && y in 6 until 90) }
        assertTrue(DofMath.headAndShoulders(DofMath.personRegions(side, w, h).first(), w, h, 270))
        assertTrue(!DofMath.headAndShoulders(DofMath.personRegions(side, w, h).first(), w, h, 90))
    }

    /** B33.3: the object confidence from the depth map alone (no person term). */
    @Test
    fun objectConfidenceFromDepth() {
        val w = 120
        val h = 80
        // a near object in the middle, the background receding behind it
        val depth = FloatArray(w * h) { i ->
            val x = i % w
            val y = i / w
            if (x in 40 until 80 && y in 15 until 75) 0.9f else 0.2f + 0.2f * y / h
        }
        val on = DofMath.objectConfidence(depth, w, h, 0.5, 0.5, 1.0, 0.6)
        assertTrue("on the object: $on", on.confidence >= DofMath.CLOSE_MIN_CONFIDENCE)
        assertTrue(on.separation > 0.6)
        assertTrue(on.basis, on.basis.startsWith("object (separation"))
        // a flat depth map: no separation
        val flat = DofMath.objectConfidence(FloatArray(w * h) { 0.5f }, w, h, 0.5, 0.5, 1.0, 0.6)
        assertEquals(0.0, flat.confidence, 1e-9)
        // the range and edge terms scale it
        assertTrue(DofMath.objectConfidence(depth, w, h, 0.5, 0.5, 0.3, 0.6).confidence < on.confidence)
        assertTrue(DofMath.objectConfidence(depth, w, h, 0.5, 0.5, 1.0, 0.0).confidence < on.confidence)
    }
}
