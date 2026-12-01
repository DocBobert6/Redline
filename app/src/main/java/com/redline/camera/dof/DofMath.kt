package com.redline.camera.dof

import com.redline.camera.colour.ColourMath
import kotlin.math.abs
import kotlin.math.ln
import kotlin.math.max

/**
 * B31: the simulated depth-of-field maths around the bokeh core (pure JVM, host-tested): the aperture dial, the focus
 * distance from the capture result, the phone's full-frame-equivalent f-number for the crop being rendered, and the focus
 * point in the still.
 */
object DofMath {
    /** The dial: f/2.8 to f/22 in 1/3 stops (the marked values of a full-frame zoom). */
    val APERTURES = listOf(2.8f, 3.2f, 3.5f, 4f, 4.5f, 5f, 5.6f, 6.3f, 7.1f, 8f, 9f, 10f, 11f, 13f, 14f, 16f, 18f, 20f, 22f)
    const val DEFAULT_APERTURE = 2.8f

    /** Full-frame width (mm) and the circle of confusion the hyperfocal default uses (0.03 mm, the full-frame convention). */
    const val FF_WIDTH_MM = 36.0
    const val COC_FF_MM = 0.03

    /** Closest focus distance accepted from the AF (a phone reports up to ~10-20 diopters at macro). */
    const val MIN_FOCUS_M = 0.08

    /** CameraCharacteristics.LENS_INFO_FOCUS_DISTANCE_CALIBRATION_UNCALIBRATED (diopters not in physical units). */
    const val CALIBRATION_UNCALIBRATED = 0

    const val SOURCE_AF = "af"
    const val SOURCE_AF_UNCALIBRATED = "af_uncalibrated"
    const val SOURCE_HYPERFOCAL = "hyperfocal_default"

    const val POINT_TAP = "tap"
    const val POINT_PERSON = "person_centroid"
    const val POINT_CENTRE = "centre"

    /** B40: a tap just beside a person while the AF distance matches the person: the person region is the focus plane. */
    const val POINT_TAP_SNAPPED = "tap_snapped_person"

    /** B40: a tap older than the current AF scene, not reused: the person region instead. */
    const val POINT_TAP_STALE_PERSON = "tap_stale_person"

    /**
     * B40: a person region whose nearest pixel is within this share of the frame diagonal of the tap can take it. B33: the
     * outer limit, where only an AF reading that clearly confirms the person snaps ([SNAP_CONFIRM_LN]).
     */
    const val SNAP_RADIUS_DIAG = 0.06

    /**
     * B33: the person's edge band (the dilated mask), as a share of the frame diagonal: about half the tap's AF window
     * (TouchFocus DEFAULT_REGION_SHORT_SIDE 0.11 of the short side is 3.05 % of a 3:2 diagonal), so a tap this close had the
     * person inside its AF window. Inside it, a tap at the person's own depth (within the AF's depth of field) snaps.
     */
    const val SNAP_BAND_DIAG = 0.03

    /**
     * B33: the margin (log diopters, a factor of 2) by which the AF reading must be nearer the person's nominal depth than
     * the tap's for the AF to confirm the person. The relative depth has no metric scale, so the bare "nearer" of B40
     * snapped a deliberate tap on a near wall beside a close person (person 0.6 m, wall 1.5 m: the nominal 1 D scale put
     * the wall's reading closer to the person); a factor of 2 survives the scale being wrong by about that much.
     */
    val SNAP_CONFIRM_LN: Double = ln(2.0)

    /** B33: the AF depth-of-field tolerance (diopters) when the caller has no lens to derive it from (50 mm, f/18.7). */
    const val SNAP_AF_TOL_DIOPTERS = 0.22

    /** B40: the person's anchored depth is the median depth of its region's pixels within this share of the diagonal. */
    const val SNAP_ANCHOR_DIAG = 0.12

    /** B40: a region smaller than this share of the frame is mask noise, never a snap target. */
    const val SNAP_MIN_REGION = 0.002

    /**
     * B40: the nominal depth scale for the AF comparison: diopters at the frame's nearest depth (the far end, the 2 %
     * percentile, is infinity, as in the bokeh's anchoring). The relative depth has no metric scale of its own, so the
     * comparison is in log diopters, where the scale only shifts both candidates alike except near the far end.
     */
    const val SNAP_NEAR_DIOPTERS = 1.0

    /** B40: the floor (diopters, 50 m) of the comparison, so the far end and an infinity AF reading stay finite. */
    const val SNAP_FLOOR_DIOPTERS = 0.02

    /** The bokeh's far anchor percentile and focus window (bokeh.cpp kBgPct, kFocusWin). */
    const val BG_PCT = 0.02
    const val FOCUS_WIN = 0.02

    /** B40: a plain tap older than this at the press is stale for DOF (the AF scene has moved on). */
    const val TAP_STALE_MS = 8000L

    /** B40: a plain tap is stale once the camera has panned this share of the scene-change reset threshold. */
    const val TAP_STALE_PAN_SHARE = 0.5

    /** B40: at most this many candidate pixels (nearest first) get the focus-window check. */
    const val SNAP_MAX_CHECKS = 4000

    /** A person mask must cover at least this share of the frame for its centroid to be the focus point. */
    const val MIN_PERSON_COVERAGE = 0.02

    /** The dial value nearest [n] (log distance), so a stored value from another build still lands on a mark. */
    fun snap(n: Float): Float = if (!n.isFinite() || n <= 0f) DEFAULT_APERTURE else APERTURES.minBy { abs(ln(it / n)) }

    /** [delta] 1/3 stops from [n], clamped to the dial. */
    fun step(n: Float, delta: Int): Float {
        val i = APERTURES.indexOf(snap(n))
        return APERTURES[(i + delta).coerceIn(0, APERTURES.size - 1)]
    }

    /** "f/2.8", "f/11". */
    fun label(n: Float): String = if (n >= 10f || n == n.toInt().toFloat()) "f/${n.toInt()}" else "f/$n"

    /** Hyperfocal distance (m) of the full-frame lens: f^2 / (N c) + f. */
    fun hyperfocalM(focalMm: Double, n: Double): Double = (focalMm * focalMm / (n * COC_FF_MM) + focalMm) / 1000.0

    data class FocusDistance(val metres: Double, val source: String, val diopters: Double?)

    /**
     * The focus distance from LENS_FOCUS_DISTANCE ([diopters], 1/m). 0 (infinity), missing or not finite: the virtual
     * lens's hyperfocal distance (everything from half of it to infinity stays sharp, so a wrong guess never blurs a far
     * subject), recorded as [SOURCE_HYPERFOCAL]. An uncalibrated lens's value is still used, and marked.
     */
    fun focusDistance(diopters: Float?, calibration: Int?, focalMm: Double, aperture: Double): FocusDistance {
        if (diopters == null || !diopters.isFinite() || diopters <= 0f) {
            return FocusDistance(hyperfocalM(focalMm, aperture), SOURCE_HYPERFOCAL, diopters?.toDouble())
        }
        val m = max(1.0 / diopters, MIN_FOCUS_M)
        val src = if (calibration == CALIBRATION_UNCALIBRATED) SOURCE_AF_UNCALIBRATED else SOURCE_AF
        return FocusDistance(m, src, diopters.toDouble())
    }

    /** Share of the active array's width the stop's 3:2 crop at [zoom] keeps (the RAW render's crop, [ColourMath.rawCrop]). */
    fun cropWidthFraction(activeW: Int, activeH: Int, zoom: Double): Double {
        if (activeW <= 0 || activeH <= 0) return 1.0 / max(zoom, 1.0)
        return ColourMath.rawCrop(activeW, activeH, zoom)[2].toDouble() / activeW
    }

    /**
     * The phone's full-frame-equivalent f-number for the crop rendered: N x 36 mm / (the crop's width on the sensor), the
     * crop's width = the active area's physical width x [cropFraction]. Null without the physical data.
     */
    fun phoneEquivalentAperture(fNumber: Double?, activeWidthMm: Double?, cropFraction: Double): Double? {
        if (fNumber == null || activeWidthMm == null || fNumber <= 0 || activeWidthMm <= 0 || cropFraction <= 0) return null
        return fNumber * FF_WIDTH_MM / (activeWidthMm * cropFraction)
    }

    /** The physical width of the active array: sensor width x active / pixel array width. */
    fun activeWidthMm(sensorWidthMm: Double?, activeW: Int, pixelArrayW: Int): Double? {
        if (sensorWidthMm == null || sensorWidthMm <= 0) return null
        return if (pixelArrayW > 0 && activeW > 0) sensorWidthMm * activeW / pixelArrayW else sensorWidthMm
    }

    /** The virtual lens: the stop's focal when it is honest (within 2 %), else the field of view it really frames. */
    fun virtualFocalMm(stopTargetMm: Int, trueEquivalentMm: Float?): Double {
        val t = stopTargetMm.toDouble()
        val e = trueEquivalentMm?.toDouble() ?: return t
        return if (abs(e - t) <= t * 0.02) t else e
    }

    /**
     * B31.1: the touch-focus point in the still (0..1). The tap is stored as a frame region (TouchMapping: normalised in
     * the stop's 3:2 frame, sensor orientation), and that frame is the still (the RAW crop at the stop's zoom, or the
     * super-resolution output grid), so its centre is the still point as is, clamped. (alpha.1 mapped it through the
     * zoomed RAW crop a second time, which pushed every tap toward the edges at 35-70 mm: the wrong focus plane.)
     */
    fun tapInStill(frameX: Double, frameY: Double): Pair<Double, Double> = frameX.coerceIn(0.0, 1.0) to frameY.coerceIn(0.0, 1.0)

    /**
     * A point on the upright picture ([u], [v], 0..1) to the still's own pixel orientation, the still being turned
     * [rotation] degrees clockwise to upright (the JPEG orientation).
     */
    fun uprightToStill(u: Double, v: Double, rotation: Int): Pair<Double, Double> = when (((rotation % 360) + 360) % 360) {
        90 -> v to (1 - u)
        180 -> (1 - u) to (1 - v)
        270 -> (1 - v) to u
        else -> u to v
    }

    /** The inverse of [uprightToStill]. */
    fun stillToUpright(x: Double, y: Double, rotation: Int): Pair<Double, Double> = when (((rotation % 360) + 360) % 360) {
        90 -> (1 - y) to x
        180 -> (1 - x) to (1 - y)
        270 -> y to (1 - x)
        else -> x to y
    }

    /**
     * B31.1: the default focus point when there is no tap: on the main person. The person mask's pixels >= 0.5 are split
     * into connected regions (4-neighbour); the region with the largest area x centrality (1 - distance of its centroid
     * from the frame centre / half-diagonal, at least 0.2) is the subject, and the point is its pixel nearest its own
     * centroid, so it is always on the person (a plain centroid of two people, or of a person with a near arm or leg in
     * the frame, can land on the background between them). Null below [MIN_PERSON_COVERAGE] of the frame.
     */
    fun personFocusPoint(mask: FloatArray?, w: Int, h: Int): Pair<Double, Double>? {
        if (mask == null || w <= 0 || h <= 0 || mask.size < w * h) return null
        val label = IntArray(w * h) { -1 }
        var total = 0
        var best: Pair<Double, Double>? = null
        var bestScore = -1.0
        val stack = IntArray(w * h)
        var next = 0
        for (start in 0 until w * h) {
            if (mask[start] < 0.5f || label[start] >= 0) continue
            val id = next++
            var top = 0
            stack[top++] = start
            label[start] = id
            val members = ArrayList<Int>()
            var sx = 0.0
            var sy = 0.0
            while (top > 0) {
                val i = stack[--top]
                members.add(i)
                val x = i % w
                val y = i / w
                sx += x + 0.5
                sy += y + 0.5
                for (k in 0 until 4) {
                    val nx = x + if (k == 0) {
                        -1
                    } else if (k == 1) {
                        1
                    } else {
                        0
                    }
                    val ny = y + if (k == 2) {
                        -1
                    } else if (k == 3) {
                        1
                    } else {
                        0
                    }
                    if (nx < 0 || ny < 0 || nx >= w || ny >= h) continue
                    val j = ny * w + nx
                    if (label[j] < 0 && mask[j] >= 0.5f) {
                        label[j] = id
                        stack[top++] = j
                    }
                }
            }
            total += members.size
            val cx = sx / members.size
            val cy = sy / members.size
            val d = Math.hypot(cx / w - 0.5, cy / h - 0.5) / Math.hypot(0.5, 0.5)
            val score = members.size * maxOf(0.2, 1.0 - d)
            if (score > bestScore) {
                bestScore = score
                var bi = members[0]
                var bd = Double.MAX_VALUE
                for (i in members) {
                    val dd = Math.hypot(i % w + 0.5 - cx, i / w + 0.5 - cy)
                    if (dd < bd) {
                        bd = dd
                        bi = i
                    }
                }
                best = (bi % w + 0.5) / w to (bi / w + 0.5) / h
            }
        }
        if (total < MIN_PERSON_COVERAGE * w * h || total == 0) return null
        return best
    }

    /** Centroid (0..1) of the person mask's pixels >= 0.5, or null below [MIN_PERSON_COVERAGE]. */
    fun maskCentroid(mask: FloatArray?, w: Int, h: Int): Pair<Double, Double>? {
        if (mask == null || w <= 0 || h <= 0 || mask.size < w * h) return null
        var n = 0L
        var sx = 0.0
        var sy = 0.0
        for (y in 0 until h) {
            for (x in 0 until w) {
                if (mask[y * w + x] >= 0.5f) {
                    n++
                    sx += x + 0.5
                    sy += y + 0.5
                }
            }
        }
        if (n < MIN_PERSON_COVERAGE * w * h || n == 0L) return null
        return (sx / n / w) to (sy / n / h)
    }

    /**
     * B40: whether a tap is older than the current AF scene and must not be reused for DOF. A long-press ([locked], the
     * photographer's AF lock) is never stale; a plain tap is stale when [ageMs] (press minus its AF cycle start) is over
     * [TAP_STALE_MS], when the AF went back to scanning after the tap's cycle finished ([afRescanned]), or when the camera
     * panned [TAP_STALE_PAN_SHARE] of the way to the scene_pan reset ([panShare]). A tap the scene_pan / scene_ev reset
     * already cleared never reaches the still.
     */
    fun tapStale(ageMs: Long?, locked: Boolean, afRescanned: Boolean = false, panShare: Double = 0.0): Boolean {
        if (locked) return false
        if (afRescanned) return true
        if (ageMs != null && ageMs > TAP_STALE_MS) return true
        return panShare.isFinite() && panShare >= TAP_STALE_PAN_SHARE
    }

    /** B40: the focus point chosen for a still, with what the tap snap compared (null where it did not get that far). */
    data class FocusChoice(
        val point: String,
        val x: Double,
        val y: Double,
        /** Relative depth (0..1, nearer is larger) at the tap and the person's anchored depth near it. */
        val tapDepth: Double? = null,
        val personDepth: Double? = null,
        /** Nearest person pixel to the tap, as a share of the frame diagonal. */
        val personGapDiag: Double? = null,
        /** B33: why a snap candidate (AF nearer the person) snapped or not: [SNAP_CHECK_BAND], [SNAP_CHECK_AF], [SNAP_CHECK_REFUSED]. */
        val snapCheck: String? = null
    )

    const val SNAP_CHECK_BAND = "edge_band_same_depth"
    const val SNAP_CHECK_AF = "af_confirms_person"
    const val SNAP_CHECK_REFUSED = "af_not_conclusive"

    /** The person mask's 4-connected regions of pixels >= 0.5 (pixel indices), in scan order. */
    fun personRegions(mask: FloatArray, w: Int, h: Int): List<IntArray> {
        val out = ArrayList<IntArray>()
        val seen = BooleanArray(w * h)
        val stack = IntArray(w * h)
        for (start in 0 until w * h) {
            if (mask[start] < 0.5f || seen[start]) continue
            var top = 0
            stack[top++] = start
            seen[start] = true
            val members = ArrayList<Int>()
            while (top > 0) {
                val i = stack[--top]
                members.add(i)
                val x = i % w
                val y = i / w
                if (x > 0 && !seen[i - 1] && mask[i - 1] >= 0.5f) {
                    seen[i - 1] = true
                    stack[top++] = i - 1
                }
                if (x < w - 1 && !seen[i + 1] && mask[i + 1] >= 0.5f) {
                    seen[i + 1] = true
                    stack[top++] = i + 1
                }
                if (y > 0 && !seen[i - w] && mask[i - w] >= 0.5f) {
                    seen[i - w] = true
                    stack[top++] = i - w
                }
                if (y < h - 1 && !seen[i + w] && mask[i + w] >= 0.5f) {
                    seen[i + w] = true
                    stack[top++] = i + w
                }
            }
            out.add(members.toIntArray())
        }
        return out
    }

    /** Median of a window of [FOCUS_WIN] x the long side around ([fx], [fy]), as the bokeh samples its focus depth. */
    fun windowMedian(m: FloatArray, w: Int, h: Int, fx: Double, fy: Double): Double {
        var r = max(1, Math.round(FOCUS_WIN * max(w, h)).toInt())
        r = minOf(r, (w - 1) / 2, (h - 1) / 2)
        val cx = Math.floor(fx * w).toInt().coerceIn(r, w - 1 - r)
        val cy = Math.floor(fy * h).toInt().coerceIn(r, h - 1 - r)
        val win = ArrayList<Float>()
        for (y in cy - r..cy + r) for (x in cx - r..cx + r) win.add(m[y * w + x])
        win.sort()
        return win[(win.size - 1) / 2].toDouble()
    }

    private fun percentile(v: FloatArray, n: Int, q: Double): Double {
        val c = v.copyOf(n)
        c.sort()
        return c[(q * (n - 1)).toInt().coerceIn(0, n - 1)].toDouble()
    }

    /**
     * B33: the phone's own depth of field around its focus plane, half-depth in diopters: N c / f^2 on the full-frame
     * equivalent ([phoneN] the phone's equivalent f-number for the crop, [focalMm] the virtual focal length, [COC_FF_MM]).
     * Two depths closer than this in front of the camera's AF are both sharp in the phone's own capture.
     */
    fun afToleranceDiopters(focalMm: Double, phoneN: Double?): Double {
        if (phoneN == null || !phoneN.isFinite() || phoneN <= 0.0 || !focalMm.isFinite() || focalMm <= 1.0) return SNAP_AF_TOL_DIOPTERS
        return phoneN * COC_FF_MM / (focalMm * focalMm) * 1000.0
    }

    /** B33.2: a segmenter region whose mean person probability (over its pixels >= 0.5) is under this is not a person. */
    const val PERSON_MIN_MEAN_PROB = 0.7

    /**
     * B33.2: at close range (calibrated AF at or under [CLOSE_RANGE_M]) a region whose longest extent at the AF distance
     * is under this (metres) is not a person: a face alone is ~0.2 m chin to crown, a hand ~0.18 m.
     */
    const val PERSON_MIN_EXTENT_M = 0.12

    const val PERSON_OK = "person"
    const val PERSON_NONE = "no person region"

    /**
     * B33.3: at a calibrated AF distance at or under this (metres) a segmenter region counts as a person only with a face
     * detected (device run 2026-12-01 12:33: a small object at 0.19 m passed the B33.2 check and its plane came out wrong).
     */
    const val PERSON_FACE_ONLY_M = 0.3

    /** B33.3: a region under this mean probability is ambiguous and needs a head-and-shoulders outline. */
    const val PERSON_CLEAR_PROB = 0.85

    /** B33.3: the region's extent is taken between these percentiles of its pixel coordinates (not its bounding box). */
    const val PERSON_EXTENT_PCT = 0.05

    /** B33.3: head and shoulders: the top [HEAD_ROWS] of the region at most [HEAD_MAX_WIDTH] of its widest row in the top [SHOULDER_ROWS]. */
    const val HEAD_ROWS = 0.1
    const val SHOULDER_ROWS = 0.4
    const val HEAD_MAX_WIDTH = 0.7

    /** B33.2: [person] true when a segmenter region counts as a person; [reason] is [PERSON_OK] or why not. */
    data class PersonCheck(val person: Boolean, val reason: String, val meanProb: Double? = null, val extentM: Double? = null)

    /**
     * B33.2 (device run 2026-12-01: a small blue object at 0.18 m on a counter came out as "person_centroid", so the
     * bokeh took the person path, blurred by the segmenter's coarse mask, and the non-person close-range rules never ran):
     * the selfie segmenter's regions (pixels >= 0.5, at least [MIN_PERSON_COVERAGE] of the frame in all, a region at least
     * [SNAP_MIN_REGION]) count as a person only when one of them has a mean probability of at least [PERSON_MIN_MEAN_PROB]
     * and, at close range with a calibrated AF distance, a longest extent of at least [PERSON_MIN_EXTENT_M] at that
     * distance (the frame's long side spans focus x 36 mm / [focalMm], full-frame equivalent). Otherwise the mask is not
     * used at all (focus point, snap, close-range rules and the bokeh all take the non-person path).
     *
     * B33.3 (12:33 run: the B33.2 check still passed a small object at 0.19 m, and the plane landed behind it):
     * - the extent is between the [PERSON_EXTENT_PCT] percentiles of the region's columns and rows, so a ragged region's
     *   stray arm (an object and a screen behind it joined) does not make it person-sized;
     * - at a calibrated AF at or under [PERSON_FACE_ONLY_M] no region is a person unless [faces] > 0 (null: no face
     *   detection, so none);
     * - a region under [PERSON_CLEAR_PROB] mean probability needs a head-and-shoulders outline upright ([rotation]: clockwise
     *   degrees to upright): its top [HEAD_ROWS] rows at most [HEAD_MAX_WIDTH] of its widest row in the top [SHOULDER_ROWS].
     * A person's reason carries its numbers: "person (p 0.91, 0.42 m)".
     */
    fun personCheck(
        mask: FloatArray?,
        w: Int,
        h: Int,
        focus: FocusDistance?,
        focalMm: Double,
        rotation: Int = 0,
        faces: Int? = null
    ): PersonCheck {
        if (mask == null || w <= 0 || h <= 0 || mask.size < w * h) return PersonCheck(false, PERSON_NONE)
        val regions = personRegions(mask, w, h).filter { it.size >= SNAP_MIN_REGION * w * h }.sortedByDescending { it.size }
        if (regions.isEmpty() || regions.sumOf { it.size } < MIN_PERSON_COVERAGE * w * h) return PersonCheck(false, PERSON_NONE)
        val calibrated = focus != null && focus.source == SOURCE_AF && focalMm > 1.0
        if (calibrated && focus!!.metres <= PERSON_FACE_ONLY_M && !(faces != null && faces > 0)) {
            return PersonCheck(
                false,
                "too close for a person without a face (AF %.2f m <= %.2f m)".format(focus.metres, PERSON_FACE_ONLY_M)
            )
        }
        val physical = calibrated && focus!!.metres <= CLOSE_RANGE_M
        val frameLongM = if (physical) focus!!.metres * FF_WIDTH_MM / focalMm else 0.0
        var best: PersonCheck? = null
        for (reg in regions) {
            var sum = 0.0
            val xs = IntArray(reg.size)
            val ys = IntArray(reg.size)
            for ((k, i) in reg.withIndex()) {
                sum += mask[i]
                xs[k] = i % w
                ys[k] = i / w
            }
            val mean = sum / reg.size
            xs.sort()
            ys.sort()
            val lo = (PERSON_EXTENT_PCT * (reg.size - 1)).toInt()
            val hi = ((1.0 - PERSON_EXTENT_PCT) * (reg.size - 1)).toInt()
            val span = max(xs[hi] - xs[lo] + 1, ys[hi] - ys[lo] + 1)
            val extent = if (physical) span.toDouble() / max(w, h) * frameLongM else null
            val c = when {
                mean < PERSON_MIN_MEAN_PROB ->
                    PersonCheck(false, "low person probability (%.2f < %.2f)".format(mean, PERSON_MIN_MEAN_PROB), mean, extent)
                extent != null && extent < PERSON_MIN_EXTENT_M ->
                    PersonCheck(
                        false,
                        "too small for a person at %.2f m (%.3f m < %.2f m)".format(focus!!.metres, extent, PERSON_MIN_EXTENT_M),
                        mean,
                        extent
                    )
                mean < PERSON_CLEAR_PROB && !headAndShoulders(reg, w, h, rotation) ->
                    PersonCheck(false, "ambiguous region without a head-and-shoulders outline (p %.2f)".format(mean), mean, extent)
                else -> PersonCheck(
                    true,
                    if (extent != null) "$PERSON_OK (p %.2f, %.2f m)".format(mean, extent) else "$PERSON_OK (p %.2f)".format(mean),
                    mean,
                    extent
                )
            }
            if (c.person) return c
            if (best == null) best = c
        }
        return best ?: PersonCheck(false, PERSON_NONE)
    }

    /** B33.3: the region (still pixel indices of a w x h map) upright has a head narrower than its shoulders (see [personCheck]). */
    fun headAndShoulders(reg: IntArray, w: Int, h: Int, rotation: Int): Boolean {
        val rot = ((rotation % 360) + 360) % 360
        val uw = if (rot == 90 || rot == 270) h else w
        val uh = if (rot == 90 || rot == 270) w else h
        val minU = IntArray(uh) { Int.MAX_VALUE }
        val maxU = IntArray(uh) { -1 }
        var top = uh
        var bottom = -1
        for (i in reg) {
            val (fu, fv) = stillToUpright((i % w + 0.5) / w, (i / w + 0.5) / h, rot)
            val u = Math.floor(fu * uw).toInt().coerceIn(0, uw - 1)
            val v = Math.floor(fv * uh).toInt().coerceIn(0, uh - 1)
            if (u < minU[v]) minU[v] = u
            if (u > maxU[v]) maxU[v] = u
            if (v < top) top = v
            if (v > bottom) bottom = v
        }
        val rows = bottom - top + 1
        if (rows < 10) return false
        val width = { v: Int -> if (maxU[v] < 0) 0 else maxU[v] - minU[v] + 1 }
        val headEnd = top + max(1, Math.round(HEAD_ROWS * rows).toInt())
        val shoulderEnd = top + max(2, Math.round(SHOULDER_ROWS * rows).toInt())
        val head = (top until headEnd).maxOf(width)
        val shoulders = (top until shoulderEnd).maxOf(width)
        return shoulders > 0 && head <= HEAD_MAX_WIDTH * shoulders
    }

    /**
     * B33.3: the focus guard's windows (still 0..1) for a focus choice: the subject the camera focused on, which must not
     * come out blurred. That is the focus point itself: a fresh tap kept as it is; a tap snapped to a person, the snapped
     * point (the AF confirmed the person, the tap beside them is meant to blur); no tap, the person or the frame centre
     * the AF region sits on without a tap; a stale tap, the person (else the tap).
     */
    fun guardPoints(choice: FocusChoice): List<Pair<Float, Float>> = listOf(choice.x.toFloat() to choice.y.toFloat())

    /** B33.3: the separation (share of the depth range) at which the object term reaches 0 and 1. */
    const val OBJECT_SEP_LO = 0.12
    const val OBJECT_SEP_HI = 0.35

    /** B33.3: the object confidence and its terms (see [objectConfidence]). */
    data class ObjectConfidence(val confidence: Double, val separation: Double, val rangeScore: Double, val edgeScore: Double) {
        val basis: String get() = "object (separation %.2f, range %.2f, edges %.2f)".format(separation, rangeScore, edgeScore)
    }

    /**
     * B33.3: the depth confidence of a still whose subject is not a person, from the depth map alone (device run
     * 2026-12-01 12:33: an object on a laptop scored 0.00-0.31 because the B31.1 confidence multiplies in the person term,
     * computed from whatever the segmenter marked, so a spurious "person" behind the object zeroed it). The focus
     * region's depth (the bokeh's own window median at ([fx], [fy])) against the bulk of the frame on its other side: its
     * separation is max(r - p25, p75 - r) / (p98 - p2), scored smoothstep([OBJECT_SEP_LO], [OBJECT_SEP_HI]); times the
     * analysis' mask-free terms: the depth range ([rangeScore]) and the depth edges agreeing with the image
     * (0.4 + 0.6 x [edgeScore]).
     */
    fun objectConfidence(
        depth: FloatArray,
        w: Int,
        h: Int,
        fx: Double,
        fy: Double,
        rangeScore: Double,
        edgeScore: Double
    ): ObjectConfidence {
        if (w < 3 || h < 3 || depth.size < w * h) return ObjectConfidence(0.0, 0.0, rangeScore, edgeScore)
        val n = w * h
        val sorted = depth.copyOf(n)
        sorted.sort()
        val q = { p: Double -> sorted[(p * (n - 1)).toInt().coerceIn(0, n - 1)].toDouble() }
        val span = max(q(0.98) - q(0.02), 1e-6)
        val r = windowMedian(depth, w, h, fx, fy)
        val sep = (max(r - q(0.25), q(0.75) - r) / span).coerceIn(0.0, 1.0)
        val t = ((sep - OBJECT_SEP_LO) / (OBJECT_SEP_HI - OBJECT_SEP_LO)).coerceIn(0.0, 1.0)
        val sepScore = t * t * (3 - 2 * t)
        val range = rangeScore.coerceIn(0.0, 1.0)
        val edge = edgeScore.coerceIn(0.0, 1.0)
        return ObjectConfidence(sepScore * range * (0.4 + 0.6 * edge), sep, range, edge)
    }

    /** B33.1: AF distance at or below which a still counts as close range (the in-focus band and the checks below). */
    const val CLOSE_RANGE_M = 0.5

    /** B33.1: a close-range subject that is not a person needs at least this depth confidence (else saved sharp). */
    const val CLOSE_MIN_CONFIDENCE = 0.5

    /** B33.1: the AF window's half side as a share of the frame diagonal (the camera's own AF region, about). */
    const val CLOSE_AF_WINDOW_DIAG = SNAP_BAND_DIAG

    /** B33.1: the share of the AF window's depths below the content the close-range AF is taken to lock on (its nearest). */
    const val CLOSE_NEAR_PCT = 0.9

    const val SKIP_CLOSE_CONFIDENCE = "close-range depth not reliable"
    const val SKIP_CLOSE_MISMATCH = "close-range focus depth mismatch"

    /**
     * B33.1: what a close-range still (AF at or under [CLOSE_RANGE_M]) needs before the bokeh. [bandDiopters]: the in-focus
     * band handed to the bokeh (the phone's own depth of field, [afTolDiopters]: the depth within it of the focus plane
     * stays sharp; 0 beyond close range). [skip]: the still is saved sharp, for a subject that is not a person (the
     * focus point off the person mask) when the depth confidence is under [CLOSE_MIN_CONFIDENCE], or when the depth at
     * the focus point disagrees with the AF: the AF at close range locks on the nearest content of its window (the
     * [CLOSE_NEAR_PCT] depth within [CLOSE_AF_WINDOW_DIAG] of the point), and on the bokeh's affine scale (far 2 %
     * percentile at infinity, that content at the AF distance) the focus point's own depth lies AF x |1 - (r_point - far)
     * / (r_near - far)| diopters away from it; over [afTolDiopters] the plane the bokeh keeps sharp is not what the camera
     * focused on (device run 2026-11-29: a tap on a close object's edge kept only a sliver of it sharp, the rest blurred).
     */
    data class CloseRange(val bandDiopters: Double, val skip: String? = null, val mismatchDiopters: Double? = null)

    fun closeRange(
        depth: FloatArray,
        mask: FloatArray?,
        w: Int,
        h: Int,
        fx: Double,
        fy: Double,
        focus: FocusDistance?,
        confidence: Double,
        afTolDiopters: Double
    ): CloseRange {
        val af = focus?.diopters
        if (focus == null ||
            focus.source == SOURCE_HYPERFOCAL ||
            af == null ||
            !af.isFinite() ||
            af <= 0.0 ||
            focus.metres > CLOSE_RANGE_M ||
            w < 3 ||
            h < 3 ||
            depth.size < w * h
        ) {
            return CloseRange(0.0)
        }
        val onPerson = mask != null && mask.size >= w * h && windowMedian(mask, w, h, fx, fy) >= 0.5
        if (onPerson) return CloseRange(afTolDiopters)
        if (!(confidence >= CLOSE_MIN_CONFIDENCE)) {
            return CloseRange(afTolDiopters, "$SKIP_CLOSE_CONFIDENCE (confidence %.2f < %.2f)".format(confidence, CLOSE_MIN_CONFIDENCE))
        }
        val rPoint = windowMedian(depth, w, h, fx, fy)
        val far = percentile(depth, w * h, BG_PCT)
        val diag = Math.hypot(w.toDouble(), h.toDouble())
        val r = max(1, Math.round(CLOSE_AF_WINDOW_DIAG * diag).toInt())
        val cx = Math.floor(fx * w).toInt().coerceIn(0, w - 1)
        val cy = Math.floor(fy * h).toInt().coerceIn(0, h - 1)
        val win = ArrayList<Float>()
        for (y in max(0, cy - r)..minOf(h - 1, cy + r)) for (x in max(0, cx - r)..minOf(w - 1, cx + r)) win.add(depth[y * w + x])
        win.sort()
        val rNear = win[(CLOSE_NEAR_PCT * (win.size - 1)).toInt()].toDouble()
        val ratio = max(rPoint - far, 0.0) / max(rNear - far, 1e-3)
        val mismatch = af * abs(1.0 - ratio)
        if (mismatch > afTolDiopters) {
            return CloseRange(
                afTolDiopters,
                "$SKIP_CLOSE_MISMATCH (%.2f D > %.2f D)".format(mismatch, afTolDiopters),
                mismatch
            )
        }
        return CloseRange(afTolDiopters, mismatchDiopters = mismatch)
    }

    /** B33: the preview fps minimum during a DOF job at or above which the next viewfinder job may take one more thread. */
    const val VF_FPS_HEADROOM = 29.7

    /** B33: below this preview fps minimum during a DOF job (the B33 gate), the viewfinder budget drops back to [base]. */
    const val VF_FPS_FLOOR = 29.5

    /**
     * B33: the bokeh's thread count for the next job while the viewfinder shows. It starts at [base] (the B31.1 budget)
     * and takes one more thread (up to [max]) after a job whose preview fps minimum [lastFpsMin] kept the headroom; it
     * falls back to [base] after one that dipped below the floor; no reading (no fps sample during the job) keeps it.
     */
    fun viewfinderThreads(lastFpsMin: Double?, current: Int, base: Int, max: Int): Int = when {
        lastFpsMin == null || !lastFpsMin.isFinite() -> current.coerceIn(base, max)
        lastFpsMin >= VF_FPS_HEADROOM -> (current + 1).coerceIn(base, max)
        lastFpsMin < VF_FPS_FLOOR -> base
        else -> current.coerceIn(base, max)
    }

    /** Relative depth (nearer larger) to the nominal diopters of the AF comparison ([SNAP_NEAR_DIOPTERS] at [near]). */
    private fun nominalDiopters(r: Double, far: Double, near: Double): Double =
        max((r - far) / max(near - far, 1e-3), 0.0) * SNAP_NEAR_DIOPTERS

    /**
     * B40: the focus point for a still. No tap: the person ([personFocusPoint]), else the centre. A [stale] tap is not
     * reused: the person, else the tap after all (it still anchors the AF distance better than the centre).
     *
     * A fresh tap off the person can snap to the nearest person region (B40: the AF followed the person and the tap landed
     * beside them, a moving subject or a near miss, and anchoring the AF distance at the tap would put the plane on the
     * background). B33 tightened it after a deliberate tap on a near wall beside a close person snapped. It weighs the AF
     * distance ([focus], LENS_FOCUS_DISTANCE; never the hyperfocal default) against the person's anchored depth (the
     * median depth of the region's pixels within [SNAP_ANCHOR_DIAG] of the tap) and the tap's (the bokeh's own window
     * median), compared in log diopters on the bokeh's own anchoring (the 2 % far percentile at infinity, nominal scale
     * [SNAP_NEAR_DIOPTERS]), in one of two ways:
     * - edge band: the region is within [SNAP_BAND_DIAG] of the tap (the person was inside its AF window), the AF reading
     *   is no nearer the tap's depth than the person's, and the tap's depth is the person's within the AF's depth of
     *   field: |D_tap - D_person| <= [afTolDiopters] with the depths scaled so the person sits at the AF distance
     *   (scale-free: AF x |1 - (r_tap - far) / (r_person - far)|); or
     * - AF confirms: the region is within [SNAP_RADIUS_DIAG] and the AF reading is nearer the person by at least
     *   [SNAP_CONFIRM_LN] (log diopters).
     * The snapped point is
     * the region pixel nearest the tap whose focus window is on the person and whose depth is the anchored depth, so the
     * bokeh's own sample (and its person protection) lands on the person.
     */
    fun chooseFocus(
        tap: Pair<Double, Double>?,
        stale: Boolean,
        depth: FloatArray?,
        mask: FloatArray?,
        w: Int,
        h: Int,
        focus: FocusDistance?,
        afTolDiopters: Double = SNAP_AF_TOL_DIOPTERS
    ): FocusChoice {
        val person = personFocusPoint(mask, w, h)
        if (tap == null || stale) {
            if (person != null) return FocusChoice(if (tap == null) POINT_PERSON else POINT_TAP_STALE_PERSON, person.first, person.second)
            if (tap != null) return FocusChoice(POINT_TAP, tap.first, tap.second)
            return FocusChoice(POINT_CENTRE, 0.5, 0.5)
        }
        val keep = FocusChoice(POINT_TAP, tap.first, tap.second)
        if (depth == null || mask == null || w < 3 || h < 3 || depth.size < w * h || mask.size < w * h) return keep
        val tx = Math.floor(tap.first * w).toInt().coerceIn(0, w - 1)
        val ty = Math.floor(tap.second * h).toInt().coerceIn(0, h - 1)
        val diag = Math.hypot(w.toDouble(), h.toDouble())
        val rTap = windowMedian(depth, w, h, tap.first, tap.second)
        if (mask[ty * w + tx] >= 0.5f) return keep.copy(tapDepth = rTap, personGapDiag = 0.0)
        var region: IntArray? = null
        var gap = Double.MAX_VALUE
        for (reg in personRegions(mask, w, h)) {
            if (reg.size < SNAP_MIN_REGION * w * h) continue
            for (i in reg) {
                val d = Math.hypot(i % w - tx.toDouble(), i / w - ty.toDouble())
                if (d < gap) {
                    gap = d
                    region = reg
                }
            }
        }
        val reg = region ?: return keep.copy(tapDepth = rTap)
        val gapDiag = gap / diag
        if (gapDiag > SNAP_RADIUS_DIAG) return keep.copy(tapDepth = rTap, personGapDiag = gapDiag)
        val near = reg.filter { Math.hypot(it % w - tx.toDouble(), it / w - ty.toDouble()) <= SNAP_ANCHOR_DIAG * diag }
        val vals = near.map { depth[it] }.sorted()
        val rPerson = vals[(vals.size - 1) / 2].toDouble()
        val compared = keep.copy(tapDepth = rTap, personDepth = rPerson, personGapDiag = gapDiag)
        val af = focus?.diopters
        if (focus == null || focus.source == SOURCE_HYPERFOCAL || af == null || !af.isFinite() || af <= 0.0) return compared
        val n = w * h
        val far = percentile(depth, n, BG_PCT)
        val nearest = percentile(depth, n, 1.0 - BG_PCT)
        val lnAf = ln(max(af, SNAP_FLOOR_DIOPTERS))
        val dPerson = abs(lnAf - ln(max(nominalDiopters(rPerson, far, nearest), SNAP_FLOOR_DIOPTERS)))
        val dTap = abs(lnAf - ln(max(nominalDiopters(rTap, far, nearest), SNAP_FLOOR_DIOPTERS)))
        // B33: the edge band at the person's own depth, or an AF reading that clearly confirms the person
        val ratio = max(rTap - far, 0.0) / max(rPerson - far, 1e-3)
        val sameDepth = af * abs(1.0 - ratio) <= afTolDiopters
        val band = gapDiag <= SNAP_BAND_DIAG && sameDepth && dPerson <= dTap + 1e-9
        val confirmed = dTap - dPerson >= SNAP_CONFIRM_LN
        if (!band && !confirmed) return if (dPerson < dTap) compared.copy(snapCheck = SNAP_CHECK_REFUSED) else compared
        val why = if (band) SNAP_CHECK_BAND else SNAP_CHECK_AF
        // the snapped point: on the person (its focus window's mask median), at the anchored depth, nearest the tap
        val tol = 0.05
        val dist = { i: Int -> Math.hypot(i % w - tx.toDouble(), i / w - ty.toDouble()) }
        val cands = reg.filter { abs(depth[it] - rPerson) <= tol }.sortedBy(dist)
        val pick = cands.asSequence().take(SNAP_MAX_CHECKS).firstOrNull { i ->
            val px = (i % w + 0.5) / w
            val py = (i / w + 0.5) / h
            windowMedian(mask, w, h, px, py) >= 0.5 && abs(windowMedian(depth, w, h, px, py) - rPerson) <= tol
        } ?: cands.firstOrNull() ?: near.minBy(dist)
        return compared.copy(point = POINT_TAP_SNAPPED, x = (pick % w + 0.5) / w, y = (pick / w + 0.5) / h, snapCheck = why)
    }
}
