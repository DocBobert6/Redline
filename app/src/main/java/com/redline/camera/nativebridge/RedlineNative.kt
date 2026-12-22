package com.redline.camera.nativebridge

import android.graphics.Bitmap
import com.redline.camera.look.CubeLut
import java.nio.ByteBuffer

/**
 * JNI wrapper for libredline_native.so (B20 LUT parser, B21 RAW colour pipeline, B22 burst merge, B23 super-resolution;
 * app/src/main/cpp). The library is loaded lazily and at most once;
 * a failed load is remembered with its reason (the look preview is then disabled and the report says why) and
 * never crashes the app.
 */
object RedlineNative {
    const val LIBRARY = "redline_native"

    /** Floats ahead of the LUT data in [nativeParseCube]'s result: size, domain min (3), domain max (3). */
    const val HEADER_FLOATS = 7

    data class LoadResult(val loaded: Boolean, val version: String?, val error: String?)

    @Volatile
    private var result: LoadResult? = null

    /** Loads the library on first use; later calls return the remembered outcome. Thread-safe. */
    fun load(): LoadResult = result ?: synchronized(this) {
        result ?: attempt { System.loadLibrary(it) }.also { result = it }
    }

    /** One load attempt through [loader]; never throws. Not cached (tests call it directly). */
    internal fun attempt(loader: (String) -> Unit): LoadResult = try {
        loader(LIBRARY)
        LoadResult(loaded = true, version = nativeVersion(), error = null)
    } catch (e: LinkageError) {
        LoadResult(loaded = false, version = null, error = "${e.javaClass.simpleName}: ${e.message}")
    } catch (e: RuntimeException) {
        LoadResult(loaded = false, version = null, error = "${e.javaClass.simpleName}: ${e.message}")
    }

    /** Parses .cube text natively. Throws IllegalStateException when the library is not loaded, IllegalArgumentException on bad data. */
    fun parseCube(bytes: ByteArray): CubeLut {
        val loaded = load()
        check(loaded.loaded) { "native library not loaded: ${loaded.error}" }
        return CubeLut.fromNativeLayout(nativeParseCube(bytes))
    }

    /** A RAW_SENSOR frame as the native pipeline reads it (16-bit samples in a direct buffer). */
    class RawFrame(
        val buffer: ByteBuffer,
        val width: Int,
        val height: Int,
        val rowStrideBytes: Int,
        /** Camera2 SENSOR_INFO_COLOR_FILTER_ARRANGEMENT 0..3. */
        val cfa: Int,
        /** Per CFA position (y & 1) * 2 + (x & 1). */
        val black: FloatArray,
        val white: Float,
        /** Lens shading map, Camera2 layout rows x cols x (R, G_even, G_odd, B), or null. */
        val shading: FloatArray?,
        val shadingRows: Int,
        val shadingCols: Int
    )

    /**
     * B23c: [p98Y] is the 98th-percentile luminance (order statistic), for the R5 II metering fit; B23c.1: [p25Y] the
     * 25th, for the metering headroom lift. NaN if absent.
     */
    class Stats(
        val medianY: Double,
        val clippedFraction: Double,
        val cells: Int,
        val p98Y: Double = Double.NaN,
        val p25Y: Double = Double.NaN
    ) {
        companion object {
            fun of(r: FloatArray): Stats = Stats(
                r[0].toDouble(),
                r[1].toDouble(),
                r[2].toInt(),
                r.getOrNull(3)?.toDouble() ?: Double.NaN,
                r.getOrNull(4)?.toDouble() ?: Double.NaN
            )
        }
    }

    /** Exposure statistics over [crop] (left, top, width, height). Throws IllegalArgumentException on bad input. */
    fun rawStats(f: RawFrame, crop: IntArray, matrix: FloatArray, neutral: FloatArray, step: Int): Stats {
        check(load().loaded) { "native library not loaded: ${load().error}" }
        val r = nativeRawStats(
            f.buffer, f.width, f.height, f.rowStrideBytes, f.cfa, f.black, f.white, f.shading, f.shadingRows, f.shadingCols,
            crop, matrix, neutral, step
        )
        return Stats.of(r)
    }

    /**
     * Renders [crop] of the frame into [out] (ARGB_8888, the output size) through the B21 pipeline. Returns null on
     * success, else the native error (nothing useful is in the bitmap then). B24: [vignette] is the residual vignette
     * gain table (r = 0..1, applied in linear light before the curve), or null for none.
     */
    fun renderRaw(
        f: RawFrame,
        crop: IntArray,
        matrix: FloatArray,
        neutral: FloatArray,
        gain: Float,
        curve: FloatArray,
        curveLo: Float,
        curveHi: Float,
        lut: CubeLut,
        threads: Int,
        out: Bitmap,
        vignette: FloatArray? = null,
        gainMap: GainMapCells? = null
    ): String? {
        val loaded = load()
        if (!loaded.loaded) return "native library not loaded: ${loaded.error}"
        return nativeRenderRaw(
            f.buffer, f.width, f.height, f.rowStrideBytes, f.cfa, f.black, f.white, f.shading, f.shadingRows, f.shadingCols,
            crop, matrix, neutral, gain, curve, curveLo, curveHi, lut.data, lut.size, threads, out, vignette,
            gainMap?.kneeEv ?: 0f, gainMap?.data
        )
    }

    // ------------------------------------------------------------------------------------------- B25 Ultra HDR gain map

    /**
     * B25: the gain map cells a render accumulates for an [width] x [height] still (one per 4x4 output pixels): [data]
     * holds the cells' summed log2 gain and, last, the knee slope the render measured on the tone curve.
     */
    class GainMapCells(val width: Int, val height: Int, val kneeEv: Float) {
        val cellsW = (width + CELL - 1) / CELL
        val cellsH = (height + CELL - 1) / CELL
        val data = FloatArray(cellsW * cellsH + 1)
        val slope: Float get() = data[cellsW * cellsH]

        companion object {
            const val CELL = 4
        }
    }

    /** B25: what [finishGainMap] made of the cells: the encoded map (rows [stride] bytes) when [written], else why not. */
    class GainMapBytes(
        val written: Boolean,
        val width: Int,
        val height: Int,
        val stride: Int,
        val bytes: ByteArray,
        val headroomStops: Double,
        val p999Stops: Double,
        val maxStops: Double,
        val aboveKneeFraction: Double,
        /** 0 written, 1 no highlights above the knee, 2 headroom below the minimum. */
        val skipCode: Int
    )

    /** B25: encodes the cells (ratioMin 1, gamma 1, epsilon 0, headroom = capped p99.9). Throws on bad input. */
    fun finishGainMap(cells: GainMapCells, capStops: Float, minStops: Float, stride: Int = cells.cellsW): GainMapBytes {
        check(load().loaded) { "native library not loaded: ${load().error}" }
        require(stride >= cells.cellsW) { "stride smaller than the width" }
        val bytes = ByteArray(stride * cells.cellsH)
        val r = nativeFinishGainMap(cells.data, cells.width, cells.height, capStops, minStops, bytes, stride)
        return GainMapBytes(
            written = r[0] > 0.5f,
            width = cells.cellsW,
            height = cells.cellsH,
            stride = stride,
            bytes = bytes,
            headroomStops = r[1].toDouble(),
            p999Stops = r[2].toDouble(),
            maxStops = r[3].toDouble(),
            aboveKneeFraction = r[4].toDouble(),
            skipCode = r[5].toInt()
        )
    }

    /** B25: warps [map] in place with the RAW-feel distortion of an [imageWidth] x [imageHeight] still; null or the error. */
    fun warpGainMap(map: GainMapBytes, imageWidth: Int, imageHeight: Int, distortion: FloatArray): String? {
        if (!load().loaded) return "native library not loaded"
        require(distortion.size == 3) { "distortion needs a, b, c" }
        return nativeWarpGainMap(
            map.bytes, map.width, map.height, map.stride, imageWidth, imageHeight, distortion[0], distortion[1], distortion[2]
        )
    }

    // ------------------------------------------------------------------------------------------- B24 detail post-pass

    /** What [applyDetail] did: stage timings (ms), the distortion fill scale, and per luma bin the measured noise
     * (null = too few flat blocks), the grain sigma added (encoded 0..1 units) and the peak working memory. */
    class DetailStats(
        val totalMs: Double,
        val distortMs: Double,
        val sharpenMs: Double,
        val noiseMs: Double,
        val grainMs: Double,
        val distortScale: Double,
        val measured: List<Double?>,
        val added: List<Double>,
        /** B24.1: the most working memory the pass held at once (strip buffers), MB; null from an older library. */
        val peakMb: Double? = null
    ) {
        companion object {
            const val BINS = 7

            fun of(r: FloatArray): DetailStats = DetailStats(
                r[0].toDouble(),
                r[1].toDouble(),
                r[2].toDouble(),
                r[3].toDouble(),
                r[4].toDouble(),
                r[5].toDouble(),
                (0 until BINS).map { r[6 + it].toDouble().takeIf { v -> v >= 0.0 } },
                (0 until BINS).map { r[6 + BINS + it].toDouble() },
                r.getOrNull(6 + 2 * BINS)?.toDouble()
            )
        }
    }

    /**
     * B24: the detail post-pass in place on [bitmap] (ARGB_8888): distortion when [distort] (lensfun ptlens a, b, c),
     * luma unsharp mask ([sharpenAmount] 0 = off), then grain up to [grainTarget] (7 luma bins; null = off).
     * Throws IllegalArgumentException / IllegalStateException on bad input or when the library is not loaded.
     */
    fun applyDetail(
        bitmap: Bitmap,
        distort: Boolean,
        distortion: FloatArray,
        sharpenSigma: Float,
        sharpenAmount: Float,
        sharpenThreshold: Float,
        grainTarget: FloatArray?,
        grainKernelW: Float,
        grainKappa: Float,
        seed: Int,
        threads: Int
    ): DetailStats {
        val loaded = load()
        check(loaded.loaded) { "native library not loaded: ${loaded.error}" }
        require(distortion.size == 3) { "distortion needs a, b, c" }
        val r = nativeApplyDetail(
            bitmap, distort, distortion[0], distortion[1], distortion[2], sharpenSigma, sharpenAmount, sharpenThreshold,
            grainTarget, grainKernelW, grainKappa, seed, threads
        )
        return DetailStats.of(r)
    }

    // ------------------------------------------------------------------------------------------- B30 HEIF input

    /**
     * B30: one [tileW] x [tileH] window of an ARGB_8888 [bitmap] at ([x0], [y0]) as full-range BT.601 YUV 4:2:0, written
     * straight into an encoder input image's planes (edge pixels repeat past the image). Null on success, else the error.
     */
    fun rgbaToYuvTile(
        bitmap: Bitmap,
        x0: Int,
        y0: Int,
        tileW: Int,
        tileH: Int,
        y: ByteBuffer,
        yRowStride: Int,
        yPixelStride: Int,
        u: ByteBuffer,
        v: ByteBuffer,
        uvRowStride: Int,
        uvPixelStride: Int
    ): String? {
        if (!load().loaded) return "native library not loaded: ${load().error}"
        return nativeRgbaToYuvTile(bitmap, x0, y0, tileW, tileH, y, yRowStride, yPixelStride, u, v, uvRowStride, uvPixelStride)
    }

    // ------------------------------------------------------------------------------------------- B30 depth

    /**
     * B30: the depth model's input ([rgbCanvas], canvasW x canvasH x 3 float32, the still upright and letterboxed) and
     * the segmenter's ([segIn], segW x segH x 3) from the rendered [still] ([rot] = clockwise degrees to upright).
     * [rect] receives the active rect [ax, ay, aw, ah]. Null on success, else the error.
     */
    fun depthPrep(
        still: Bitmap,
        rot: Int,
        rgbCanvas: ByteBuffer,
        canvasW: Int,
        canvasH: Int,
        segIn: ByteBuffer,
        segW: Int,
        segH: Int,
        rect: IntArray
    ): String? {
        if (!load().loaded) return "native library not loaded: ${load().error}"
        return nativeDepthPrep(still, rot, rgbCanvas, canvasW, canvasH, segIn, segW, segH, rect)
    }

    /** What [depthFinish] measured (see depth_post.py for the cues). */
    class DepthStats(v: FloatArray) {
        val confidence = v[0]
        val usable = v[1] > 0.5f
        val p2 = v[2]
        val p98 = v[3]
        val spread = v[4]
        val rangeScore = v[5]
        val edgeAgree: Float? = v[6].takeIf { it >= 0f }
        val edgeScore = v[7]
        val personCoverage = v[8]
        val personNearer: Float? = v[9].takeIf { it >= 0f }
        val personScore = v[10]
        val dmin = v[11]
        val dmax = v[12]
        val outWidth = v[13].toInt()
        val outHeight = v[14].toInt()
        val ms = v[15].toDouble()

        /** B31.1: the matte path of the confidence (see depth_post.py): mask clarity, matte score, the two candidates. */
        val maskClarity = v[16]
        val matteScore = v[17]
        val depthConfidence = v[18]
        val matteConfidence = v[19]
    }

    /**
     * B30: model outputs -> [out] (outW x outH x 3 shorts: depth normalised to its min..max, person mask, per-pixel
     * confidence; the still's pixel orientation, warped with [distortion] when not null). Throws IllegalStateException
     * with the native error.
     */
    fun depthFinish(
        depthOut: ByteBuffer,
        segOut: ByteBuffer,
        segW: Int,
        segH: Int,
        rgbCanvas: ByteBuffer,
        canvasW: Int,
        canvasH: Int,
        rect: IntArray,
        rot: Int,
        imageW: Int,
        imageH: Int,
        distortion: FloatArray?,
        out: ShortArray
    ): DepthStats {
        check(load().loaded) { "native library not loaded: ${load().error}" }
        val stats = FloatArray(20)
        val err =
            nativeDepthFinish(depthOut, segOut, segW, segH, rgbCanvas, canvasW, canvasH, rect, rot, imageW, imageH, distortion, out, stats)
        check(err == null) { "depth finish: $err" }
        return DepthStats(stats)
    }

    // ------------------------------------------------------------------------------------------- B31 bokeh

    /**
     * B31: the virtual lens for [bokehRender]. [phoneEquivalentAperture] is the phone's full-frame-equivalent f-number for
     * the crop being rendered (PLAN 19.5 "phone gap"; only the difference from the phone's own blur is added).
     * [farDistanceM] is where the farthest 2 % of the frame sits (0 = infinity, the default depth-scale anchor).
     */
    class BokehLens(
        val focalMm: Float,
        val aperture: Float,
        val focusDistanceM: Float,
        val focusX: Float = 0.5f,
        val focusY: Float = 0.5f,
        val phoneEquivalentAperture: Float,
        val farDistanceM: Float = 0f,
        val maxCoc: Float = 0.08f,
        /** B33.1: half-width (diopters) of the in-focus band taken off the defocus (0: none; close range only). */
        val focusBandDiopters: Float = 0f,
        /**
         * B33.2: composite the blur over the full-res sharp still through a soft alpha matte (one grey guided filter on the
         * still's luma over the whole transition, no tiles), and render the blur at half resolution when the background's
         * predicted radius is at least [halfAbovePx] (0: never).
         */
        val matte: Boolean = false,
        val halfAbovePx: Float = 0f,
        /**
         * B33.3: the focus guard's windows (centres 0..1 of the still, at most two; empty: off). After the render the
         * detail in each is compared with the sharp still's; a window that lost more than [guardMaxLoss] of it rejects
         * the render (not applied, reason "focus_region_blurred (ratio r)"; the still then holds the rejected render).
         */
        val guardPoints: List<Pair<Float, Float>> = emptyList(),
        val guardHalfDiag: Float = 0.04f,
        val guardMaxLoss: Float = 0.15f
    )

    /**
     * B31: the tone curve the still was rendered with (the RenderSpec table on log2 gained linear values, [curveLo]..
     * [curveHi]) and, optionally, the B25 HDR continuation ([slope] > 0, knee [kneeEv], [gainLog2] = mean log2 HDR gain,
     * [gainW] x [gainH]) so specular highlights bloom.
     */
    class BokehTone(
        val curve: FloatArray,
        val curveLo: Float,
        val curveHi: Float,
        val kneeEv: Float = -1.5f,
        val slope: Float = 0f,
        val gainLog2: FloatArray? = null,
        val gainW: Int = 0,
        val gainH: Int = 0,
        /**
         * Optional output ([gainW] x [gainH]): the mean log2 HDR gain per cell recomputed from the blurred linear result
         * (same continuation), so an Ultra HDR gain map stays consistent with the blurred base. Written only when the
         * render is applied with the HDR continuation; cells no changed pixel falls in keep their input value.
         */
        val gainOut: FloatArray? = null
    )

    /** B31: the B30 maps at their resolution (still orientation): inverse depth 0..1 (1 near), person mask, confidence. */
    class BokehDepth(
        val depth: FloatArray,
        val mask: FloatArray?,
        val confidenceMap: FloatArray?,
        val width: Int,
        val height: Int,
        val confidence: Float
    )

    private const val BOKEH_STATS = 55

    /** bokeh.h kBokehInheritNice. */
    private const val INHERIT_NICE = -1000

    /** What [bokehRender] did: [applied] false with [reason] when gated (the still is untouched). */
    class BokehResult(v: FloatArray, val reason: String?) {
        val applied = v[0] > 0.5f
        val maxRadiusPx = v[1]
        val capRadiusPx = v[2]
        val focusDepth = v[3]
        val backgroundDepth = v[4]
        val inverseDepthScale = v[5]
        val phoneFactor = v[6]
        val layers = v[7].toInt()
        val gathers = v[8].toInt()
        val onPerson = v[9] > 0.5f
        val chromatic = v[10] > 0.5f
        val mapMs = v[11].toDouble()
        val levelsMs = v[12].toDouble()
        val bandsMs = v[13].toDouble()
        val totalMs = v[14].toDouble()
        val peakMb = v[15].toDouble()

        /** B31.1 per-stage timings (ms) and where the render ran. */
        val stagesMs: Map<String, Double> = linkedMapOf(
            "guide" to v[16].toDouble(),
            "guided_filter" to v[17].toDouble(),
            "upsample_masks" to v[18].toDouble(),
            "tone_invert" to v[19].toDouble(),
            "occluded_fill" to v[20].toDouble(),
            "linearise" to v[21].toDouble(),
            "layers_fill" to v[22].toDouble(),
            "gather" to v[23].toDouble(),
            "composite" to v[24].toDouble(),
            "tone_reapply" to v[25].toDouble(),
            "gain_map" to v[26].toDouble(),
            "write_back" to v[27].toDouble()
        ).also {
            // B33.2: the matte composite's own stages (B33.3: read from their real slots, 37..39; v[35] is a spare 0)
            if (v[36] > 0f) {
                it["half_downsample"] = v[37].toDouble()
                it["matte"] = v[38].toDouble()
                it["upsample_composite"] = v[39].toDouble()
            }
        }
        val threads = v[28].toInt()
        val workerNice = v[29].toInt()

        /** CPUs the render ran on (ids). */
        val cpus: List<Int> = (0 until 24).filter { (v[30].toInt() shr it) and 1 == 1 }
        val bigCoresAvailable = v[31] > 0.5f
        val front = v[32] > 0.5f
        val callerNice = v[33].toInt()
        val regions = v[34].toInt()

        /**
         * B33.2: 1 or 2 (half resolution), the matte rows and the big cores spared. B33.3: these were read one slot early
         * in alpha.3 (render_scale from the spare 0, spare_cores from the matte rows).
         */
        val renderScale = v[36].toInt().coerceAtLeast(1)
        val matteRows = v[40].toInt()
        val spareCores = v[41].toInt()

        /** B33.3: the focus guard: detail kept in the focus region (blurred / sharp gradient energy; < 0 = not measured). */
        val focusDetailRatio: Float? = v.getOrNull(42)?.takeIf { it >= 0f }
        val focusGuarded = (v.getOrNull(43) ?: 0f) > 0.5f

        /**
         * B33.4: the colour matte (objects): render px it moved to the object (a thin part the depth map missed) and to
         * the background, the render px of the background fill under the object and the radius cells it filled.
         */
        val matteToObject = (v.getOrNull(44) ?: 0f).toInt()
        val matteToBackground = (v.getOrNull(45) ?: 0f).toInt()
        val backgroundFillPx = (v.getOrNull(46) ?: 0f).toInt()
        val radiusFillCells = (v.getOrNull(47) ?: 0f).toInt()

        /**
         * B33.5: the subject (objects): working cells of the connected in-focus region grown from the focus point and
         * the cells whose radius the subject rule lowered; the guard over its tiles (worst ratio, null: none judged)
         * and the tiles judged; full-res px of matte fragments dropped and holes filled; tasks that found a thread off
         * its pinned CPUs and pinned it again.
         */
        val subjectCells = (v.getOrNull(48) ?: 0f).toInt()
        val subjectLowered = (v.getOrNull(49) ?: 0f).toInt()
        val subjectTileRatio: Float? = v.getOrNull(50)?.takeIf { it >= 0f }
        val subjectTiles = (v.getOrNull(51) ?: 0f).toInt()
        val fragmentPx = (v.getOrNull(52) ?: 0f).toInt()
        val holePx = (v.getOrNull(53) ?: 0f).toInt()
        val cpuRepins = (v.getOrNull(54) ?: 0f).toInt()
    }

    /**
     * B31: simulated depth of field on the rendered [still] (ARGB_8888, in place). Not applied (still untouched) when
     * the depth confidence is below 0.35 or the phone's own depth of field is already as deep as the chosen aperture.
     * Throws IllegalStateException with the native error.
     */
    fun bokehRender(
        still: Bitmap,
        lens: BokehLens,
        tone: BokehTone,
        depth: BokehDepth,
        threads: Int = 1,
        workMax: Int = 1024,
        /** B31.1: the worker pool's nice for this render (null: the calling thread's). */
        nice: Int? = null,
        /** B31.1: pin the workers (and the caller, for the render) to the cores above the little cluster. */
        bigCores: Boolean = false,
        /** B33.2: with [bigCores], leave this many (0 or 1) of them to the camera (the highest-numbered). */
        spareBigCores: Int = 0
    ): BokehResult {
        check(load().loaded) { "native library not loaded: ${load().error}" }
        val lensV = floatArrayOf(
            lens.focalMm, lens.aperture, lens.focusDistanceM, lens.focusX, lens.focusY, lens.phoneEquivalentAperture,
            lens.farDistanceM, lens.maxCoc, depth.confidence, lens.focusBandDiopters, if (lens.matte) 1f else 0f, lens.halfAbovePx,
            spareBigCores.toFloat(),
            lens.guardPoints.size.coerceAtMost(2).toFloat(),
            lens.guardPoints.getOrNull(0)?.first ?: 0.5f,
            lens.guardPoints.getOrNull(0)?.second ?: 0.5f,
            lens.guardPoints.getOrNull(1)?.first ?: 0.5f,
            lens.guardPoints.getOrNull(1)?.second ?: 0.5f,
            lens.guardHalfDiag,
            lens.guardMaxLoss
        )
        val toneV = floatArrayOf(tone.curveLo, tone.curveHi, tone.kneeEv, tone.slope)
        val stats = FloatArray(BOKEH_STATS)
        val err = nativeBokehRender(
            still, lensV, tone.curve, toneV, tone.gainLog2, tone.gainW, tone.gainH, depth.depth, depth.mask,
            depth.confidenceMap, depth.width, depth.height, workMax, threads, stats, tone.gainOut, nice ?: INHERIT_NICE, bigCores
        )
        if (err != null && err.startsWith("skip: ")) return BokehResult(stats, err.removePrefix("skip: "))
        check(err == null) { "bokeh: $err" }
        return BokehResult(stats, null)
    }

    // ------------------------------------------------------------------------------------------- B22 burst merge

    /** A frame-sized buffer in native memory (outside the Java heap), or null when it cannot be allocated. Free with [freeFrame]. */
    fun allocFrame(bytes: Long): ByteBuffer? {
        if (!load().loaded) return null
        return try {
            nativeAllocFrame(bytes)
        } catch (e: OutOfMemoryError) {
            null
        }
    }

    /** Frees a buffer from [allocFrame]; it must not be used afterwards. */
    fun freeFrame(buffer: ByteBuffer) {
        if (load().loaded) nativeFreeFrame(buffer)
    }

    /** Per alternate frame: alignment and weights. Displacements in RAW pixels. */
    class MergedFrame(
        val index: Int,
        val meanDispPx: Double,
        val maxDispPx: Double,
        val meanWeight: Double,
        val rejectedFraction: Double,
        val alignMs: Double,
        val mergeMs: Double
    )

    class MergeStats(
        val reference: Int,
        val frames: Int,
        val tilesX: Int,
        val tilesY: Int,
        val pyramidMs: Double,
        val referenceMs: Double,
        val alignMs: Double,
        val mergeMs: Double,
        val finishMs: Double,
        /** B22a: worker threads used (the caller included), the most frames held at once, the merger's own peak memory. */
        val threads: Int,
        val maxHeldFrames: Int,
        val peakNativeMb: Double,
        val perFrame: List<MergedFrame>
    )

    /**
     * Aligns and merges the RAW_SENSOR [frames] (same size, compact or strided, same exposure) into [out] as
     * uint16 scaled by [outScale] (black and white scale with it). [reference] -1 picks the sharpest of the first 3.
     * Throws IllegalArgumentException on bad input, IllegalStateException when the library is not loaded.
     */
    fun mergeBurst(
        frames: List<ByteBuffer>,
        width: Int,
        height: Int,
        rowStrideBytes: Int,
        black: FloatArray,
        white: Float,
        noiseS: Double,
        noiseO: Double,
        reference: Int,
        threads: Int,
        out: ByteBuffer,
        outScale: Float
    ): MergeStats {
        check(load().loaded) { "native library not loaded: ${load().error}" }
        val r = nativeMergeBurst(
            frames.toTypedArray(), width, height, rowStrideBytes, black, white, noiseS, noiseO, reference, threads, out, outScale
        )
        return mergeStats(r)
    }

    private fun mergeStats(r: FloatArray): MergeStats {
        val per = (MERGE_HEADER until r.size step MERGE_PER_FRAME).map { i ->
            MergedFrame(
                r[i].toInt(),
                r[i + 1].toDouble(),
                r[i + 2].toDouble(),
                r[i + 3].toDouble(),
                r[i + 4].toDouble(),
                r[i + 5].toDouble(),
                r[i + 6].toDouble()
            )
        }
        return MergeStats(
            r[0].toInt(), r[1].toInt(), r[2].toInt(), r[3].toInt(), r[4].toDouble(), r[5].toDouble(), r[6].toDouble(),
            r[7].toDouble(), r[8].toDouble(), r[9].toInt(), r[10].toInt(), r[11].toDouble(), per
        )
    }

    /**
     * B22a streaming merge of one burst: [add] each RAW frame as it arrives (in capture order), then [finish]. [add]
     * returns the indices (0-based, capture order) of frames whose buffers the merger no longer needs; [finish]
     * releases the rest. Use from one thread; always [close].
     */
    class BurstMerger internal constructor(private var handle: Long) : AutoCloseable {
        fun add(frame: ByteBuffer, rowStrideBytes: Int): IntArray {
            check(handle != 0L) { "merger closed" }
            return nativeMergerAdd(handle, frame, rowStrideBytes)
        }

        /** Writes the merge into [out] (uint16 x [outScale]); null writes it in place over the reference frame's buffer. */
        fun finish(out: ByteBuffer?, rowStrideBytes: Int, outScale: Float): MergeStats {
            check(handle != 0L) { "merger closed" }
            return mergeStats(nativeMergerFinish(handle, out, rowStrideBytes, outScale))
        }

        override fun close() {
            if (handle != 0L) {
                nativeMergerDestroy(handle)
                handle = 0L
            }
        }
    }

    /** A streaming merger ([reference] -1: the sharpest of the first 3). Throws like [mergeBurst]. */
    fun burstMerger(
        width: Int,
        height: Int,
        black: FloatArray,
        white: Float,
        noiseS: Double,
        noiseO: Double,
        reference: Int,
        threads: Int
    ): BurstMerger {
        check(load().loaded) { "native library not loaded: ${load().error}" }
        return BurstMerger(nativeMergerCreate(width, height, black, white, noiseS, noiseO, reference, threads))
    }

    /** Merge worker threads: the CPU's performance cores (not the little ones), 2..8; a guess when not loaded. */
    fun burstThreads(): Int = if (load().loaded) {
        nativeBurstThreads()
    } else {
        (Runtime.getRuntime().availableProcessors() / 2).coerceIn(1, 8)
    }

    /** Nice value of the native merge workers (they inherit nothing from the calling thread once created). */
    fun setBurstWorkerNice(nice: Int) {
        if (load().loaded) nativeBurstWorkerNice(nice)
    }

    /**
     * B23b.1: the calling lane thread's settings for the native pool jobs it starts: the workers' [nice] for its jobs,
     * and [tail] for the merge tail (finish / gather run in slices and wait between them while a frame add runs).
     */
    fun setBurstLane(nice: Int, tail: Boolean) {
        if (load().loaded) nativeBurstLane(nice, tail)
    }

    /**
     * B23b.1: what the native workers report: [pool worker nice read back, last pool job nice, merge-tail yields,
     * merge-tail yield ms, merge-tail slices, render thread nice read back] (-1000: none yet); null when not loaded.
     */
    fun workerStats(): IntArray? = if (load().loaded) runCatching { nativeWorkerStats() }.getOrNull() else null

    class BurstSelfCheck(val alignedFraction: Double, val noiseRatio: Double, val ms: Double)

    /** The native synthetic burst check (known shifts + noise). Throws like [mergeBurst]. */
    fun burstSelfCheck(threads: Int): BurstSelfCheck {
        check(load().loaded) { "native library not loaded: ${load().error}" }
        val r = nativeBurstSelfCheck(threads)
        return BurstSelfCheck(r[0].toDouble(), r[1].toDouble(), r[2].toDouble())
    }

    // ------------------------------------------------------------------------------------------- B23 super-resolution

    /** Per alternate frame of a super-resolution merge. Displacements and motion in RAW pixels. */
    class SrFrame(
        val index: Int,
        val meanDispPx: Double,
        val meanSubpixPx: Double,
        val meanRobustness: Double,
        val rejectedFraction: Double,
        val modelResolved: Double,
        val model: Boolean,
        val motionYPx: Double,
        val motionXPx: Double,
        val alignMs: Double,
        val robustMs: Double
    )

    class SrStats(
        val reference: Int,
        val frames: Int,
        /** left, top, width, height of the RAW region read (the crop plus a margin). */
        val region: IntArray,
        val coverage: Double,
        val sigmaG: Double,
        val sigmaRB: Double,
        val copyMs: Double,
        val referenceMs: Double,
        val alignMs: Double,
        val robustMs: Double,
        val gatherMs: Double,
        val threads: Int,
        val maxRegionsHeld: Int,
        val peakNativeMb: Double,
        val outputMb: Double,
        val perFrame: List<SrFrame>
    )

    internal fun srStats(r: FloatArray): SrStats {
        val per = (SR_HEADER until r.size step SR_PER_FRAME).map { i ->
            SrFrame(
                r[i].toInt(), r[i + 1].toDouble(), r[i + 2].toDouble(), r[i + 3].toDouble(), r[i + 4].toDouble(), r[i + 5].toDouble(),
                r[i + 6] > 0.5f, r[i + 7].toDouble(), r[i + 8].toDouble(), r[i + 9].toDouble(), r[i + 10].toDouble()
            )
        }
        return SrStats(
            r[0].toInt(), r[1].toInt(), intArrayOf(r[2].toInt(), r[3].toInt(), r[4].toInt(), r[5].toInt()), r[8].toDouble(),
            r[9].toDouble(), r[10].toDouble(), r[11].toDouble(), r[12].toDouble(), r[13].toDouble(), r[14].toDouble(),
            r[15].toDouble(), r[16].toInt(), r[17].toInt(), r[18].toDouble(), r[19].toDouble(), per
        )
    }

    /**
     * B23 streaming super-resolution merge of one burst at a 50/70 mm stop: [add] each RAW frame in capture order (the
     * merger copies the crop region and the frame's buffer is free again at once), [finish] (gathers every frame onto the
     * output grid, held natively: ~72 MB at 3000 x 2000), then [render] / [stats] on the result. Use from one thread at a
     * time; always [close].
     */
    class SuperResMerger internal constructor(private var handle: Long) : AutoCloseable {
        fun add(frame: ByteBuffer, rowStrideBytes: Int): IntArray {
            check(handle != 0L) { "merger closed" }
            return nativeSrAdd(handle, frame, rowStrideBytes)
        }

        /** [shading]: a burst frame's lens shading map (Camera2 layout), or null. */
        fun finish(shading: FloatArray?, shadingRows: Int, shadingCols: Int): SrStats {
            check(handle != 0L) { "merger closed" }
            return srStats(nativeSrFinish(handle, shading, shadingRows, shadingCols))
        }

        /**
         * Exposure statistics of the finished merge (as [rawStats]). B24b: [region] (left, top, width, height on the output
         * grid) restricts them to a tapped region; null = the whole merge.
         */
        fun stats(matrix: FloatArray, neutral: FloatArray, step: Int, region: IntArray? = null): Stats {
            check(handle != 0L) { "merger closed" }
            val r = nativeSrStats(handle, matrix, neutral, step, region)
            return Stats.of(r)
        }

        /** Renders the finished merge into [out] (ARGB_8888 at the output size) through B21 stages 4-8; null or the error. */
        fun render(
            matrix: FloatArray,
            neutral: FloatArray,
            gain: Float,
            curve: FloatArray,
            curveLo: Float,
            curveHi: Float,
            lut: CubeLut,
            threads: Int,
            out: Bitmap,
            vignette: FloatArray? = null,
            gainMap: GainMapCells? = null
        ): String? {
            if (handle == 0L) return "merger closed"
            return nativeSrRender(
                handle, matrix, neutral, gain, curve, curveLo, curveHi, lut.data, lut.size, threads, out, vignette,
                gainMap?.kneeEv ?: 0f, gainMap?.data
            )
        }

        override fun close() {
            if (handle != 0L) {
                nativeSrDestroy(handle)
                handle = 0L
            }
        }
    }

    /** A super-resolution merger for [crop] (left, top, width, height, even) to [outWidth] x [outHeight]. Throws like [mergeBurst]. */
    fun superResMerger(
        width: Int,
        height: Int,
        cfa: Int,
        black: FloatArray,
        white: Float,
        noiseS: Double,
        noiseO: Double,
        crop: IntArray,
        outWidth: Int,
        outHeight: Int,
        reference: Int,
        threads: Int
    ): SuperResMerger {
        check(load().loaded) { "native library not loaded: ${load().error}" }
        return SuperResMerger(
            nativeSrCreate(width, height, cfa, black, white, noiseS, noiseO, null, 0, 0, crop, outWidth, outHeight, reference, threads)
        )
    }

    class SrSelfCheck(
        val flowErrorPx: Double,
        val coverage: Double,
        val rmseMerge: Double,
        val rmseSingle: Double,
        val gain: Double,
        val ms: Double
    )

    /** The native synthetic super-resolution check (known sub-pixel shifts, grating on texture). Throws like [mergeBurst]. */
    fun superResSelfCheck(threads: Int): SrSelfCheck {
        check(load().loaded) { "native library not loaded: ${load().error}" }
        val r = nativeSrSelfCheck(threads)
        return SrSelfCheck(r[0].toDouble(), r[1].toDouble(), r[2].toDouble(), r[3].toDouble(), r[4].toDouble(), r[5].toDouble())
    }

    internal const val SR_HEADER = 20
    internal const val SR_PER_FRAME = 11

    @JvmStatic
    private external fun nativeSrCreate(
        width: Int,
        height: Int,
        cfa: Int,
        black: FloatArray,
        white: Float,
        noiseS: Double,
        noiseO: Double,
        shading: FloatArray?,
        shadingRows: Int,
        shadingCols: Int,
        crop: IntArray,
        outWidth: Int,
        outHeight: Int,
        reference: Int,
        threads: Int
    ): Long

    @JvmStatic
    private external fun nativeSrAdd(handle: Long, frame: ByteBuffer, rowStrideBytes: Int): IntArray

    @JvmStatic
    private external fun nativeSrFinish(handle: Long, shading: FloatArray?, shadingRows: Int, shadingCols: Int): FloatArray

    @JvmStatic
    private external fun nativeSrStats(handle: Long, matrix: FloatArray, neutral: FloatArray, step: Int, region: IntArray?): FloatArray

    @JvmStatic
    private external fun nativeSrRender(
        handle: Long,
        matrix: FloatArray,
        neutral: FloatArray,
        gain: Float,
        curve: FloatArray,
        curveLo: Float,
        curveHi: Float,
        lut: FloatArray,
        lutSize: Int,
        threads: Int,
        out: Bitmap,
        vignette: FloatArray?,
        gainMapKneeEv: Float,
        gainMapOut: FloatArray?
    ): String?

    @JvmStatic
    private external fun nativeSrDestroy(handle: Long)

    @JvmStatic
    private external fun nativeSrSelfCheck(threads: Int): FloatArray

    private const val MERGE_HEADER = 12
    private const val MERGE_PER_FRAME = 7

    @JvmStatic
    private external fun nativeAllocFrame(bytes: Long): ByteBuffer?

    @JvmStatic
    private external fun nativeFreeFrame(buffer: ByteBuffer)

    @JvmStatic
    private external fun nativeMergeBurst(
        buffers: Array<ByteBuffer>,
        width: Int,
        height: Int,
        rowStrideBytes: Int,
        black: FloatArray,
        white: Float,
        noiseS: Double,
        noiseO: Double,
        reference: Int,
        threads: Int,
        out: ByteBuffer,
        outScale: Float
    ): FloatArray

    @JvmStatic
    private external fun nativeBurstSelfCheck(threads: Int): FloatArray

    @JvmStatic
    private external fun nativeMergerCreate(
        width: Int,
        height: Int,
        black: FloatArray,
        white: Float,
        noiseS: Double,
        noiseO: Double,
        reference: Int,
        threads: Int
    ): Long

    @JvmStatic
    private external fun nativeMergerAdd(handle: Long, frame: ByteBuffer, rowStrideBytes: Int): IntArray

    @JvmStatic
    private external fun nativeMergerFinish(handle: Long, out: ByteBuffer?, rowStrideBytes: Int, outScale: Float): FloatArray

    @JvmStatic
    private external fun nativeMergerDestroy(handle: Long)

    @JvmStatic
    private external fun nativeBurstThreads(): Int

    @JvmStatic
    private external fun nativeBurstWorkerNice(nice: Int)

    private external fun nativeBurstLane(nice: Int, tail: Boolean)

    private external fun nativeWorkerStats(): IntArray

    @JvmStatic
    private external fun nativeVersion(): String

    @JvmStatic
    private external fun nativeRawStats(
        buffer: ByteBuffer,
        width: Int,
        height: Int,
        rowStrideBytes: Int,
        cfa: Int,
        black: FloatArray,
        white: Float,
        shading: FloatArray?,
        shadingRows: Int,
        shadingCols: Int,
        crop: IntArray,
        matrix: FloatArray,
        neutral: FloatArray,
        step: Int
    ): FloatArray

    @JvmStatic
    private external fun nativeRenderRaw(
        buffer: ByteBuffer,
        width: Int,
        height: Int,
        rowStrideBytes: Int,
        cfa: Int,
        black: FloatArray,
        white: Float,
        shading: FloatArray?,
        shadingRows: Int,
        shadingCols: Int,
        crop: IntArray,
        matrix: FloatArray,
        neutral: FloatArray,
        gain: Float,
        curve: FloatArray,
        curveLo: Float,
        curveHi: Float,
        lut: FloatArray,
        lutSize: Int,
        threads: Int,
        out: Bitmap,
        vignette: FloatArray?,
        gainMapKneeEv: Float,
        gainMapOut: FloatArray?
    ): String?

    @JvmStatic
    private external fun nativeFinishGainMap(
        sums: FloatArray,
        outWidth: Int,
        outHeight: Int,
        capStops: Float,
        minStops: Float,
        out: ByteArray,
        outStride: Int
    ): FloatArray

    @JvmStatic
    private external fun nativeWarpGainMap(
        map: ByteArray,
        mapWidth: Int,
        mapHeight: Int,
        mapStride: Int,
        imageWidth: Int,
        imageHeight: Int,
        distA: Float,
        distB: Float,
        distC: Float
    ): String?

    @JvmStatic
    private external fun nativeApplyDetail(
        bitmap: Bitmap,
        distort: Boolean,
        distA: Float,
        distB: Float,
        distC: Float,
        sharpenSigma: Float,
        sharpenAmount: Float,
        sharpenThreshold: Float,
        grainTarget: FloatArray?,
        grainKernelW: Float,
        grainKappa: Float,
        seed: Int,
        threads: Int
    ): FloatArray

    @JvmStatic
    private external fun nativeDepthPrep(
        still: Bitmap,
        rot: Int,
        rgbCanvas: ByteBuffer,
        canvasW: Int,
        canvasH: Int,
        segIn: ByteBuffer,
        segW: Int,
        segH: Int,
        rect: IntArray
    ): String?

    @JvmStatic
    private external fun nativeDepthFinish(
        depthOut: ByteBuffer,
        segOut: ByteBuffer,
        segW: Int,
        segH: Int,
        rgbCanvas: ByteBuffer,
        canvasW: Int,
        canvasH: Int,
        rect: IntArray,
        rot: Int,
        imageW: Int,
        imageH: Int,
        distortion: FloatArray?,
        out: ShortArray,
        stats: FloatArray
    ): String?

    @JvmStatic
    private external fun nativeRgbaToYuvTile(
        bitmap: Bitmap,
        x0: Int,
        y0: Int,
        tileW: Int,
        tileH: Int,
        y: ByteBuffer,
        yRowStride: Int,
        yPixelStride: Int,
        u: ByteBuffer,
        v: ByteBuffer,
        uvRowStride: Int,
        uvPixelStride: Int
    ): String?

    /**
     * B33.3: pins the calling thread, and the threads it starts afterwards, with [spare] to the big cores but the
     * highest-numbered one (B33.4: [4, 5, 6] on the baseline device; the top one is left to the camera while the
     * viewfinder shows), or back to every allowed CPU. Returns the CPU ids (empty when not pinned or the library is missing).
     */
    @JvmStatic
    fun pinCallerSpareTop(spare: Boolean): List<Int> {
        if (!load().loaded) return emptyList()
        val m = runCatching { nativePinCallerSpareTop(spare) }.getOrDefault(0L)
        return (0 until 64).filter { (m ushr it) and 1L == 1L }
    }

    @JvmStatic
    private external fun nativePinCallerSpareTop(spare: Boolean): Long

    private external fun nativeBokehRender(
        still: Bitmap,
        lens: FloatArray,
        curve: FloatArray,
        tone: FloatArray,
        gain: FloatArray?,
        gainW: Int,
        gainH: Int,
        depth: FloatArray,
        mask: FloatArray?,
        conf: FloatArray?,
        depthW: Int,
        depthH: Int,
        workMax: Int,
        threads: Int,
        stats: FloatArray,
        gainOut: FloatArray?,
        nice: Int,
        bigCores: Boolean
    ): String?

    @JvmStatic
    private external fun nativeParseCube(bytes: ByteArray): FloatArray
}
