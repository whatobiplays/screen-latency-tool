package io.screenlatency.tool

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Test

class FocusOwnerDiagnosticParserTest {
    @Test
    fun classifiesTargetAndSystemOwnersWithoutKeepingRawWindowData() {
        val rawOutput = """
            window_manager
            mCurrentFocus=Window{3fa81 u0 io.screenlatency.tool.smoke/.MainActivity title=private-title}
            input_dispatcher
            FocusedWindows:
              WindowInfo{token=0xabc name='com.android.systemui/.StatusBar' title=private-dialog}
        """.trimIndent()

        val summary = FocusOwnerDiagnosticParser.summarize(rawOutput, TARGET_PACKAGE)

        assertEquals(
            "capture_status=observed window_manager.current_focus=target; " +
                "input_dispatcher.focused_windows=system_ui",
            summary,
        )
        assertFalse(summary.contains("io.screenlatency.tool"))
        assertFalse(summary.contains("3fa81"))
        assertFalse(summary.contains("0xabc"))
        assertFalse(summary.contains("private-title"))
        assertFalse(summary.contains("private-dialog"))
    }

    @Test
    fun emitsOnlyAllowlistedSystemOwnerCategories() {
        val packages = mapOf(
            "com.android.systemui" to "system_ui",
            "com.android.launcher3" to "launcher",
            "com.google.android.apps.nexuslauncher" to "launcher",
            "com.android.inputmethod.latin" to "input_method",
            "com.google.android.inputmethod.latin" to "input_method",
            "com.android.permissioncontroller" to "permission_controller",
            "com.google.android.permissioncontroller" to "permission_controller",
            "com.android.settings" to "settings",
        )

        packages.forEach { (packageName, expectedCategory) ->
            val summary = FocusOwnerDiagnosticParser.summarize(
                "input_dispatcher\nFocusedWindows: WindowInfo{name='$packageName/.Owner'}",
                TARGET_PACKAGE,
            )

            assertEquals(
                "capture_status=observed input_dispatcher.focused_windows=$expectedCategory",
                summary,
            )
            assertFalse(summary.contains(packageName))
        }
    }

    @Test
    fun redactsUnrecognizedOwnersAndDoesNotCopyTitlesOrDiagnostics() {
        val rawOutput = """
            window_manager
            mFocusedWindow=Window{deadbeef u10 com.private.runner/.DebugActivity title=secret-window}
            shell_failure=private-stderr
        """.trimIndent()

        val summary = FocusOwnerDiagnosticParser.summarize(rawOutput, TARGET_PACKAGE)

        assertEquals("capture_status=observed window_manager.focused_window=other", summary)
        assertFalse(summary.contains("com.private.runner"))
        assertFalse(summary.contains("deadbeef"))
        assertFalse(summary.contains("secret-window"))
        assertFalse(summary.contains("private-stderr"))
    }

    @Test
    fun reportsUnrecognizedAndAmbiguousObservationsAsFixedLabels() {
        val noOwner = FocusOwnerDiagnosticParser.summarize(
            "window_manager\nmCurrentFocus=null",
            TARGET_PACKAGE,
        )
        val multipleOwners = FocusOwnerDiagnosticParser.summarize(
            "window_manager\nmCurrentFocus=Window{u0 $TARGET_PACKAGE/.Main overlay=com.vendor.overlay/.Dialog}",
            TARGET_PACKAGE,
        )

        assertEquals("capture_status=observed window_manager.current_focus=unrecognized", noOwner)
        assertEquals("capture_status=observed window_manager.current_focus=ambiguous", multipleOwners)
        assertEquals("capture_status=unavailable", FocusOwnerDiagnosticParser.captureUnavailable())
    }

    @Test
    fun marksAReachedByteLimitAlongsideAnyPartialOwnerClassification() {
        val rawOutput = "window_manager\nmCurrentFocus=Window{u0 $TARGET_PACKAGE/.Main}"

        val summary = FocusOwnerDiagnosticParser.summarize(
            rawOutput,
            TARGET_PACKAGE,
            byteLimitReached = true,
        )

        assertEquals("capture_status=limit_reached window_manager.current_focus=target", summary)
    }

    @Test
    fun respectsExistingLineAndLineLengthLimits() {
        val lateOwner = buildString {
            appendLine("window_manager")
            repeat(15) { appendLine("ignored") }
            append("mCurrentFocus=Window{u0 $TARGET_PACKAGE/.Main}")
        }
        val longField = "window_manager\nmCurrentFocus=" + "x".repeat(240) + " $TARGET_PACKAGE/.Main"

        assertEquals(
            "capture_status=limit_reached",
            FocusOwnerDiagnosticParser.summarize(lateOwner, TARGET_PACKAGE),
        )
        assertEquals(
            "capture_status=limit_reached window_manager.current_focus=unrecognized",
            FocusOwnerDiagnosticParser.summarize(longField, TARGET_PACKAGE),
        )
    }

    private companion object {
        const val TARGET_PACKAGE = "io.screenlatency.tool.smoke"
    }
}
