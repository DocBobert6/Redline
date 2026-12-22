package com.redline.camera.dof

import org.junit.Assert.assertEquals
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

/** B33.1: the DOF queue's in-flight count (capacity 4 never reads 5) and the time-to-final median. */
class DofQueueTest {
    @Test
    fun capacityCountsTheRunningShots() {
        val q = DofQueueCount(DofReport.QUEUE_CAPACITY, backlog = 4)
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
    fun fullQueueSpillsInsteadOfDropping() {
        // device run 2026-12-21 19:40: 11 shots in a row, 5 dropped with "DOF queue full (4 in flight)"
        val q = DofQueueCount(DofReport.QUEUE_CAPACITY)
        repeat(11) { assertTrue(q.accept()) }
        assertEquals(11, q.inFlight)
        assertEquals(7, q.spilled)
        // only past the backlog, or with no room for the spill file, is a shot dropped
        repeat(DofReport.QUEUE_BACKLOG - 11) { assertTrue(q.accept()) }
        assertTrue(!q.accept())
        repeat(DofReport.QUEUE_BACKLOG - DofReport.QUEUE_CAPACITY) { q.finish() }
        assertTrue(!q.accept(roomOnDisk = false))
        q.finish()
        assertTrue(q.accept(roomOnDisk = false))
        assertTrue(DofReport.queueFullReason(16, true).startsWith(DofReport.SKIP_QUEUE_FULL))
        val m = DofReport().enqueued(5, spilledNow = true).overflowed().toMap()
        assertEquals(1, m["queue_spilled"])
        assertEquals(1, m["queue_dropped"])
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
