package io.screenlatency.tool

import org.junit.Assert.assertEquals
import org.junit.Assert.assertTrue
import org.junit.Test

class GameActivityInputTimestampAdmissionTest {
    @Test
    fun dispatchWaitsUntilTheTimestampIsStrictlyLaterThanArm() {
        val candidates = longArrayOf(1_000L, 1_001L)
        var candidateIndex = 0
        val dispatchedTimestamps = mutableListOf<Long>()

        val accepted = GameActivityInputTimestampAdmission.dispatchWhenReady(
            armedAtUptimeNs = 1_000L * GameActivityInputTimestampAdmission.NANOS_PER_MILLISECOND,
            uptimeMillis = { candidates[candidateIndex++] },
            deadlineUptimeMillis = { 1_000L },
            yieldThread = {},
        ) { eventTimeUptimeMs ->
            dispatchedTimestamps += eventTimeUptimeMs
            true
        }

        assertTrue("A strictly later timestamp was not dispatched", accepted)
        assertEquals(2, candidateIndex)
        assertEquals(listOf(1_001L), dispatchedTimestamps)
    }

    @Test
    fun timeoutAtFiftyMillisecondsDoesNotDispatchInput() {
        val deadlineSamples = longArrayOf(1_000L, 1_050L)
        var deadlineIndex = 0
        var dispatchCount = 0

        val failure = try {
            GameActivityInputTimestampAdmission.dispatchWhenReady(
                armedAtUptimeNs = 1_000L * GameActivityInputTimestampAdmission.NANOS_PER_MILLISECOND +
                    GameActivityInputTimestampAdmission.NANOS_PER_MILLISECOND / 2,
                uptimeMillis = { 1_000L },
                deadlineUptimeMillis = {
                    if (deadlineIndex >= deadlineSamples.size) {
                        throw AssertionError("Timestamp readiness polled after its deadline")
                    }
                    deadlineSamples[deadlineIndex++]
                },
                yieldThread = {},
            ) {
                dispatchCount++
                true
            }
            null
        } catch (failure: AssertionError) {
            failure
        }

        assertTrue(
            "Timestamp readiness did not fail at the 50 ms deadline",
            failure?.message?.contains(
                "No strictly later millisecond input timestamp became available within 50 ms; " +
                    "arm_uptime_ns=1000500000 candidate_uptime_ms=1000",
            ) == true,
        )
        assertEquals(2, deadlineIndex)
        assertEquals("Timed out input reached the dispatch callback", 0, dispatchCount)
    }
}
