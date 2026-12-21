package com.redline.camera.viewfinder

import kotlin.math.ceil

/**
 * B33: what the app is doing while a preview frame arrives. One phase per frame, the first that holds: [CAPTURE] (a press
 * waiting or a shot capturing), [RENDER] (shots out of the camera and not yet saved: merge, render, detail, store), [DOF]
 * (depth or bokeh work for a saved shot), else [IDLE].
 */
enum class PreviewPhase(val key: String) {
    IDLE("idle"),
    CAPTURE("capture"),
    RENDER("render"),
    DOF("dof");

    companion object {
        fun of(capturing: Boolean, processing: Boolean, dof: Boolean): PreviewPhase = when {
            capturing -> CAPTURE
            processing -> RENDER
            dof -> DOF
            else -> IDLE
        }
    }
}

/**
 * B33: one phase's preview frames: intervals, drops, the worst interval and the 1 s fps readings (min and p5).
 * B33.1: [dropped] is the camera's (a SENSOR_TIMESTAMP gap over 1.5 frames: the frame never left the camera), reported
 * again as camera_dropped beside [displayDropped] (a frame the camera delivered that the GL thread never drew: it took a
 * newer buffer first) and [resubmits] (setRepeatingRequest calls in the phase; the HAL may skip a frame on each).
 */
data class PhaseFrames(
    val intervals: Int,
    val dropped: Int,
    val worstIntervalMs: Double,
    val fpsSamples: Int,
    val fpsMin: Double?,
    val fpsP5: Double?,
    val seconds: Double,
    val displayDropped: Int? = null,
    val resubmits: Int = 0,
    val resubmitsSkipped: Int = 0
) {
    fun toMap(): Map<String, Any?> = linkedMapOf(
        "frames" to intervals,
        "dropped" to dropped,
        "camera_dropped" to dropped,
        "display_dropped" to displayDropped,
        "repeating_request_resubmits" to resubmits,
        "repeating_request_identical_skipped" to resubmitsSkipped,
        "worst_interval_ms" to round2(worstIntervalMs),
        "fps_samples" to fpsSamples,
        "fps_min" to fpsMin?.let { round2(it) },
        "fps_p5" to fpsP5?.let { round2(it) },
        "seconds" to round2(seconds)
    )

    private fun round2(v: Double): Double = Math.round(v * 100.0) / 100.0
}

/**
 * B33: the preview fps per phase ([PreviewPhase]), so a device run shows which phase dips. It is fed the intervals the
 * under-load meter counted ([PreviewLoadMeter.frame]: burst pauses and their warm-up are already left out), each tagged
 * with the phase it arrived in. A phase change or a break starts a new fps window; a reading (frames over the last
 * [windowNs], once the window holds [PreviewLoadMeter.MIN_WINDOW_FRAMES]) is taken every [sampleEvery] counted frames,
 * about twice a second at 30 fps, like the overall reading. Drops: an interval over 1.5x the frame time, as [FrameStats].
 */
class PreviewPhaseMeter(val targetFps: Int, private val windowNs: Long = 1_000_000_000L, private val sampleEvery: Int = 15) {
    private val expectedNs = 1_000_000_000L / targetFps.coerceAtLeast(1)

    private class Acc {
        var intervals = 0
        var dropped = 0
        var worstNs = 0L
        var totalNs = 0L
        var min = Double.POSITIVE_INFINITY
        var samples = 0
        val ring = DoubleArray(READINGS_KEPT)
    }

    private val acc = Array(PreviewPhase.entries.size) { Acc() }
    private val resubmits = IntArray(PreviewPhase.entries.size)
    private val skipped = IntArray(PreviewPhase.entries.size)

    /** B33.1: a setRepeatingRequest issued ([sent]) or skipped as identical to the running one, in [phase]. */
    fun resubmit(phase: PreviewPhase, sent: Boolean) {
        if (sent) resubmits[phase.ordinal]++ else skipped[phase.ordinal]++
    }
    private val window = ArrayDeque<Long>()
    private var windowPhase: PreviewPhase? = null
    private var sinceReading = 0

    /** No interval to the next frame (a new session, a pause, the warm-up). */
    fun breakRun() {
        window.clear()
        windowPhase = null
        sinceReading = 0
    }

    /** A preview frame at [timestampNs] in [phase]; [countedIntervalNs] is the interval the load meter counted, or null. */
    fun frame(phase: PreviewPhase, timestampNs: Long, countedIntervalNs: Long?) {
        if (countedIntervalNs == null) {
            breakRun()
            windowPhase = phase
            window.addLast(timestampNs)
            return
        }
        val a = acc[phase.ordinal]
        a.intervals++
        a.totalNs += countedIntervalNs
        if (countedIntervalNs * 2 > expectedNs * 3) a.dropped++
        if (countedIntervalNs > a.worstNs) a.worstNs = countedIntervalNs
        if (windowPhase != phase) {
            window.clear()
            sinceReading = 0
            windowPhase = phase
            // The interval counts for this phase; the window starts at its first frame.
            window.addLast(timestampNs - countedIntervalNs)
        }
        window.addLast(timestampNs)
        while (window.size > 2 && timestampNs - window.first() > windowNs) window.removeFirst()
        sinceReading++
        if (sinceReading >= sampleEvery && window.size >= PreviewLoadMeter.MIN_WINDOW_FRAMES) {
            sinceReading = 0
            val span = window.last() - window.first()
            if (span > 0) {
                val fps = (window.size - 1) * 1e9 / span
                a.ring[a.samples % READINGS_KEPT] = fps
                a.samples++
                if (fps < a.min) a.min = fps
            }
        }
    }

    fun phase(p: PreviewPhase): PhaseFrames {
        val a = acc[p.ordinal]
        val n = minOf(a.samples, READINGS_KEPT)
        val p5 = if (n == 0) {
            null
        } else {
            val sorted = a.ring.copyOf(n).also { it.sort() }
            sorted[(ceil(0.05 * n).toInt()).coerceIn(1, n) - 1]
        }
        return PhaseFrames(
            intervals = a.intervals,
            dropped = a.dropped,
            worstIntervalMs = a.worstNs / 1e6,
            fpsSamples = a.samples,
            fpsMin = if (a.samples > 0) a.min else null,
            fpsP5 = p5,
            seconds = a.totalNs / 1e9,
            resubmits = resubmits[p.ordinal],
            resubmitsSkipped = skipped[p.ordinal]
        )
    }

    fun snapshot(): PreviewPhases = PreviewPhases(PreviewPhase.entries.associateWith { phase(it) })

    companion object {
        /** Readings kept per phase for the p5 (the minimum is over the whole session). */
        const val READINGS_KEPT = 2048
    }
}

/** B33: the "preview_phases" section of the viewfinder report, and the B33 gate (fps >= 29.5 while saving). */
data class PreviewPhases(
    val phases: Map<PreviewPhase, PhaseFrames>,
    /** B33.3: the CPUs the RAW render lane was pinned to (the top big core left to the camera with the viewfinder up). */
    val renderCpus: List<Int>? = null
) {
    /** The lowest fps reading in the saving phases (capture, render, DOF); null without a reading. */
    val savingFpsMin: Double?
        get() = SAVING.mapNotNull { phases[it]?.fpsMin }.minOrNull()

    val savingDropped: Int get() = SAVING.sumOf { phases[it]?.dropped ?: 0 }

    val gatePassed: Boolean? get() = savingFpsMin?.let { it >= GATE_FPS }

    /**
     * B33.1: with the display drops per phase: the GL thread's timestamp gaps ([glGaps], indexed by [PreviewPhase.ordinal])
     * less the camera's own (a frame the camera never delivered is a camera drop, not a display one).
     */
    fun withGlGaps(glGaps: IntArray?): PreviewPhases {
        if (glGaps == null || glGaps.size < PreviewPhase.entries.size) return this
        return copy(phases = phases.mapValues { (p, f) -> f.copy(displayDropped = maxOf(0, glGaps[p.ordinal] - f.dropped)) })
    }

    fun toMap(): Map<String, Any?> {
        val out = linkedMapOf<String, Any?>()
        for (p in PreviewPhase.entries) out[p.key] = phases[p]?.toMap()
        out["render_cpus"] = renderCpus
        out["saving_fps_min"] = savingFpsMin?.let { Math.round(it * 100.0) / 100.0 }
        out["saving_dropped"] = savingDropped
        out["gate"] = linkedMapOf("saving_fps_min_ge_29_5" to gatePassed)
        return out
    }

    companion object {
        const val GATE_FPS = 29.5
        val SAVING = listOf(PreviewPhase.CAPTURE, PreviewPhase.RENDER, PreviewPhase.DOF)
    }
}

/**
 * B33.1: the repeating preview request is re-issued only when what it sets changed ([key]: zoom, stabilization, touch
 * region and AE lock, manual values, fps range, target, session) or when [force]d (a new session, the resume behind a
 * burst). setZoom re-issued it on every stop selection, even the current one; on the device each re-issue can cost a
 * preview frame (a single 67 ms interval).
 */
class RepeatGate {
    private var last: Any? = null

    /** True when the request must be sent; remembers [key] when it is. */
    fun shouldSend(key: Any, force: Boolean): Boolean {
        if (!force && key == last) return false
        last = key
        return true
    }

    fun reset() {
        last = null
    }
}

/**
 * B33.2: the re-issue of the repeating request behind a burst (B23b.1, an attempted fix for a 24 fps resume) at most once
 * per [windowMs]. The device run of 2026-12-01 counted 10 resubmits in 0.31 s of capture phase (one per burst) with 3
 * camera-side drops there: each setRepeatingRequest behind a queued burst can make the HAL rebuild its pipeline. A burst
 * within the window of the last re-issue keeps the running repeating request (the same settings: the gate's key is
 * unchanged) and counts as skipped.
 */
class AfterBurstGate(private val windowMs: Long) {
    private var lastMs: Long? = null

    /** True when the burst queued at [nowMs] gets the re-issue. */
    fun shouldSend(nowMs: Long): Boolean {
        val l = lastMs
        if (l != null && nowMs - l < windowMs) return false
        lastMs = nowMs
        return true
    }

    fun reset() {
        lastMs = null
    }
}
