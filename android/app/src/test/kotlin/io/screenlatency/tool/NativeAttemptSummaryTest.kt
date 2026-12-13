package io.screenlatency.tool

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

class NativeAttemptSummaryTest {
    @Test
    fun retainsCompleteMetadataBearingAttemptBlocks() {
        val summary = """
            critical_attempt_summaries dropped=0
            attempt_summary_begin generation=41 sequence=9 fixture_lifecycle_generation=3 usb_session_generation=7 phase=invalid failure=lifecycle-changed terminal=true
            summary_input_down event_uptime_ns=100 received_at_uptime_ns=101 device=4 source=1025
            summary_presentation_configuration_begin
            present_mode=VK_PRESENT_MODE_FIFO_KHR
            summary_presentation_configuration_end
            attempt_summary_end generation=41
        """.trimIndent()

        val restored = mergeNativeAttemptSummaries(summary, "")

        assertTrue(restored.contains("attempt_summary_begin generation=41 sequence=9"))
        assertTrue(restored.contains("summary_input_down event_uptime_ns=100"))
        assertTrue(restored.contains("present_mode=VK_PRESENT_MODE_FIFO_KHR"))
        assertTrue(restored.contains("attempt_summary_end generation=41"))
    }

    @Test
    fun ignoresIncompleteAndMalformedAttemptBlocks() {
        val source = """
            attempt_summary_begin generation=bad sequence=2 phase=active
            summary_input_down event_uptime_ns=1
            attempt_summary_end generation=bad
            attempt_summary_begin generation=9 sequence=2 phase=active
            summary_input_down event_uptime_ns=2
        """.trimIndent()

        val restored = mergeNativeAttemptSummaries(source, "")

        assertEquals("", restored)
    }

    @Test
    fun keepsOnlyTheNewestFourCompleteGenerations() {
        val source = (1L..5L).joinToString("\n") { generation ->
            "attempt_summary_begin generation=$generation sequence=0 phase=sealed\n" +
                "attempt_summary_end generation=$generation"
        }

        val restored = mergeNativeAttemptSummaries(source, "")

        assertFalse(restored.contains("generation=1 sequence="))
        (2L..5L).forEach { assertTrue(restored.contains("generation=$it sequence=")) }
    }
}
