package com.redline.camera.viewfinder

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

/** B33: preview fps and drops per phase (idle, capture, render, DOF). */
class PreviewPhasesTest {
    private val frameNs = 33_333_333L

    /** Feeds [count] frames [stepNs] apart in [phase] from [startNs], each with its interval counted; returns the last timestamp. */
    private fun run(m: PreviewPhaseMeter, phase: PreviewPhase, startNs: Long, count: Int, stepNs: Long = frameNs): Long {
        var t = startNs
        repeat(count) {
            t += stepNs
            m.frame(phase, t, stepNs)
        }
        return t
    }

    @Test
    fun phaseOrderCaptureThenRenderThenDof() {
        assertEquals(PreviewPhase.CAPTURE, PreviewPhase.of(capturing = true, processing = true, dof = true))
        assertEquals(PreviewPhase.RENDER, PreviewPhase.of(capturing = false, processing = true, dof = true))
        assertEquals(PreviewPhase.DOF, PreviewPhase.of(capturing = false, processing = false, dof = true))
        assertEquals(PreviewPhase.IDLE, PreviewPhase.of(capturing = false, processing = false, dof = false))
    }

    @Test
    fun steadyThirtyGivesReadingsAndNoDrops() {
        val m = PreviewPhaseMeter(30)
        m.frame(PreviewPhase.IDLE, 0L, null)
        run(m, PreviewPhase.IDLE, 0L, 90)
        val idle = m.phase(PreviewPhase.IDLE)
        assertEquals(90, idle.intervals)
        assertEquals(0, idle.dropped)
        assertTrue(idle.fpsSamples >= 5)
        assertEquals(30.0, idle.fpsMin!!, 0.01)
        assertEquals(30.0, idle.fpsP5!!, 0.01)
        assertEquals(3.0, idle.seconds, 0.01)
        assertNull(m.snapshot().savingFpsMin)
        assertNull(m.snapshot().gatePassed)
    }

    @Test
    fun aDropIsChargedToThePhaseItHappenedIn() {
        val m = PreviewPhaseMeter(30)
        m.frame(PreviewPhase.IDLE, 0L, null)
        var t = run(m, PreviewPhase.IDLE, 0L, 60)
        t = run(m, PreviewPhase.DOF, t, 30)
        // One 66.7 ms interval (a dropped sensor frame) while the bokeh runs.
        t += 2 * frameNs
        m.frame(PreviewPhase.DOF, t, 2 * frameNs)
        t = run(m, PreviewPhase.DOF, t, 30)
        run(m, PreviewPhase.RENDER, t, 45)
        val s = m.snapshot()
        assertEquals(0, s.phases.getValue(PreviewPhase.IDLE).dropped)
        val dof = s.phases.getValue(PreviewPhase.DOF)
        assertEquals(1, dof.dropped)
        assertEquals(66.67, dof.worstIntervalMs, 0.01)
        assertTrue("dof min ${dof.fpsMin}", dof.fpsMin!! < 29.5)
        assertEquals(0, s.phases.getValue(PreviewPhase.RENDER).dropped)
        assertEquals(dof.fpsMin!!, s.savingFpsMin!!, 1e-9)
        assertEquals(1, s.savingDropped)
        assertEquals(false, s.gatePassed)
        val map = s.toMap()
        assertNotNull(map["dof"])
        assertEquals(mapOf("saving_fps_min_ge_29_5" to false), map["gate"])
    }

    @Test
    fun aPhaseChangeStartsANewWindowSoReadingsDoNotMix() {
        val m = PreviewPhaseMeter(30)
        m.frame(PreviewPhase.IDLE, 0L, null)
        // Slow idle (25 fps), then a clean render phase: the render readings are 30, not a blend.
        var t = run(m, PreviewPhase.IDLE, 0L, 50, 40_000_000L)
        t = run(m, PreviewPhase.RENDER, t, 60)
        val render = m.phase(PreviewPhase.RENDER)
        assertEquals(30.0, render.fpsMin!!, 0.01)
        assertTrue(m.phase(PreviewPhase.IDLE).fpsMin!! < 26.0)
        assertEquals(true, m.snapshot().gatePassed)
        // A short phase (under a window) still counts its intervals and drops.
        run(m, PreviewPhase.CAPTURE, t, 4)
        val cap = m.phase(PreviewPhase.CAPTURE)
        assertEquals(4, cap.intervals)
        assertEquals(0, cap.fpsSamples)
        assertNull(cap.fpsMin)
    }

    @Test
    fun uncountedFramesBreakTheRun() {
        val m = PreviewPhaseMeter(30)
        m.frame(PreviewPhase.IDLE, 0L, null)
        val t = run(m, PreviewPhase.IDLE, 0L, 20)
        // A burst pause: the next frame comes 500 ms later with no counted interval (the load meter's warm-up).
        m.frame(PreviewPhase.CAPTURE, t + 500_000_000L, null)
        run(m, PreviewPhase.CAPTURE, t + 500_000_000L, 30)
        val cap = m.phase(PreviewPhase.CAPTURE)
        assertEquals(0, cap.dropped)
        assertEquals(30.0, cap.fpsMin!!, 0.01)
        assertFalse(m.snapshot().gatePassed == false)
    }

    @Test
    fun loadMeterReturnsTheIntervalItCounted() {
        val m = PreviewLoadMeter(30)
        assertNull(m.frame(0L))
        assertEquals(frameNs, m.frame(frameNs))
        m.captureStarted(1)
        assertNull(m.frame(2 * frameNs))
        m.captureEnded(1)
        // First frame after the pause: warm-up, not counted.
        assertNull(m.frame(20 * frameNs))
        assertEquals(frameNs, m.frame(21 * frameNs))
    }
}
