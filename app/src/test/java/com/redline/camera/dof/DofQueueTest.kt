package com.redline.camera.dof

import org.junit.Assert.assertEquals
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

/** B33.1: the DOF queue's in-flight count (capacity 4 never reads 5) and the time-to-final median. */
class DofQueueTest {
    @Test
    fun capacityCountsTheRunningShots() {
        val q = DofQueueCount(DofReport.QUEUE_CAPACITY)
        // device run 2026-11-29: 4 waiting + 1 running read depth 5; now a running shot counts
        repeat(4) { assertTrue(q.accept()) }
        assertTrue(!q.accept())
        assertEquals(4, q.inFlight)
        q.finish()
        assertTrue(q.accept())
        repeat(10) { q.accept() }
        assertEquals(4, q.maxInFlight)
        repeat(10) { q.finish() }
        assertEquals(0, q.inFlight)
    }

    @Test
    fun timeToFinalMedianAndReport() {
        assertNull(DofReport.p50(emptyList()))
        assertEquals(3000L, DofReport.p50(listOf(9000L, 3000L, 2000L)))
        assertEquals(2000L, DofReport.p50(listOf(9000L, 3000L, 2000L, 1000L)))
        var r = DofReport()
        for (t in listOf(2500L, 3100L, 2800L)) {
            r = r.record(DofShot(base = "b$t", applied = true, aperture = 2.8f, replaced = true, timeToFinalMs = t))
        }
        val m = r.toMap()
        assertEquals(2800L, m["time_to_final_p50_ms"])
        assertEquals(3100L, m["max_time_to_final_ms"])
        assertEquals(r.enqueued(4).maxQueueDepth, 4)
    }
}
