package io.screenlatency.tool

import java.io.ByteArrayInputStream
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

class FocusOwnerDiagnosticParserTest {
    @Test
    fun usesTheWindowManagerDisplayDumpThatContainsFocusFields() {
        assertEquals(
            "dumpsys -t 1 window displays",
            FocusOwnerDiagnosticParser.WINDOW_MANAGER_QUERY,
        )
    }

    @Test
    fun runsOnlyTheTwoDirectBoundedQueries() {
        assertEquals(
            listOf("dumpsys -t 1 window displays", "dumpsys -t 1 input"),
            FocusOwnerDiagnosticParser.QUERY_COMMANDS,
        )
    }

    @Test
    fun streamsFocusFieldsIntoSanitizedSummaries() {
        val outputByCommand = mapOf(
            FocusOwnerDiagnosticParser.WINDOW_MANAGER_QUERY to
                "mCurrentFocus=Window{3fa81 u0 $TARGET_PACKAGE/.MainActivity title=private-title}",
            FocusOwnerDiagnosticParser.INPUT_DISPATCHER_QUERY to buildString {
                repeat(20) { appendLine("DispatchEnabled: 1") }
                appendLine("FocusedWindows:")
                append("  WindowInfo{token=0xabc name='com.android.systemui/.StatusBar' title=private-dialog}")
            },
        )
        val executed = mutableListOf<String>()

        val summary = FocusOwnerDiagnosticParser.capture(TARGET_PACKAGE) { command ->
            executed += command
            ByteArrayInputStream(outputByCommand.getValue(command).toByteArray())
        }

        assertEquals(FocusOwnerDiagnosticParser.QUERY_COMMANDS, executed)
        assertEquals(
            "window_manager{capture_status=observed window_manager.current_focus=target} " +
                "input_dispatcher{capture_status=observed input_dispatcher.focused_windows=system_ui}",
            summary,
        )
        assertFalse(summary.contains(TARGET_PACKAGE))
        assertFalse(summary.contains("3fa81"))
        assertFalse(summary.contains("0xabc"))
        assertFalse(summary.contains("private-title"))
        assertFalse(summary.contains("private-dialog"))
    }

    @Test
    fun capsCombinedStreamInputAtTheExistingByteLimit() {
        val bytesReadByCommand = mutableMapOf<String, Int>()
        val oversizedOutput = "private-output-marker ".repeat(400).toByteArray()

        val summary = FocusOwnerDiagnosticParser.capture(TARGET_PACKAGE) { command ->
            object : ByteArrayInputStream(oversizedOutput) {
                override fun read(buffer: ByteArray, offset: Int, length: Int): Int {
                    val count = super.read(buffer, offset, length)
                    if (count > 0) bytesReadByCommand[command] =
                        (bytesReadByCommand[command] ?: 0) + count
                    return count
                }
            }
        }

        assertEquals(FocusOwnerDiagnosticParser.QUERY_COMMANDS.size, bytesReadByCommand.size)
        assertEquals(FocusOwnerDiagnosticParser.MAX_OUTPUT_BYTES, bytesReadByCommand.values.sum())
        assertTrue(summary.contains("capture_status=limit_reached"))
        assertFalse(summary.contains("private-output-marker"))
    }

    @Test
    fun reportsIncompleteCaptureWhenFocusFieldFollowsPerQueryByteCap() {
        val focusAfterCap = ByteArray(1_024) { 'x'.code.toByte() } +
            "\nmCurrentFocus=Window{u0 $TARGET_PACKAGE/.Main}".toByteArray()

        val summary = FocusOwnerDiagnosticParser.capture(TARGET_PACKAGE) { command ->
            ByteArrayInputStream(
                if (command == FocusOwnerDiagnosticParser.WINDOW_MANAGER_QUERY) {
                    focusAfterCap
                } else {
                    byteArrayOf()
                },
            )
        }

        assertTrue(summary.contains("window_manager{capture_status=limit_reached}"))
        assertFalse(summary.contains("window_manager{capture_status=no_matching_fields}"))
        assertFalse(summary.contains(TARGET_PACKAGE))
    }

    @Test
    fun reportsCaptureFailureWithoutRetainingExceptionText() {
        val summary = FocusOwnerDiagnosticParser.capture(TARGET_PACKAGE) {
            throw IllegalStateException("private-command-failure")
        }

        assertEquals("capture_status=unavailable", summary)
        assertFalse(summary.contains("private-command-failure"))
    }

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
    fun reportsNullAndAmbiguousObservationsAsFixedLabels() {
        val noOwner = FocusOwnerDiagnosticParser.summarize(
            "window_manager\nmCurrentFocus=null",
            TARGET_PACKAGE,
        )
        val multipleOwners = FocusOwnerDiagnosticParser.summarize(
            "window_manager\nmCurrentFocus=Window{u0 $TARGET_PACKAGE/.Main overlay=com.vendor.overlay/.Dialog}",
            TARGET_PACKAGE,
        )

        assertEquals("capture_status=observed window_manager.current_focus=none", noOwner)
        assertEquals("capture_status=observed window_manager.current_focus=ambiguous", multipleOwners)
    }

    @Test
    fun classifiesOnlyDocumentedInputDispatcherNoFocusSentinelsAsNone() {
        val explicitNoFocus = FocusOwnerDiagnosticParser.summarize(
            """
                input_dispatcher
                FocusedWindows: <none>
                FocusedApplications: <none>
            """.trimIndent(),
            TARGET_PACKAGE,
        )
        val absentField = FocusOwnerDiagnosticParser.summarize(
            "input_dispatcher\nDispatchEnabled: true",
            TARGET_PACKAGE,
        )
        val ambiguousWindows = FocusOwnerDiagnosticParser.summarize(
            """
                input_dispatcher
                FocusedWindows:
                displayId=0, name='$TARGET_PACKAGE/.Main'
                displayId=1, name='com.android.systemui/.StatusBar'
            """.trimIndent(),
            TARGET_PACKAGE,
        )
        val windowManagerNull = FocusOwnerDiagnosticParser.summarize(
            "window_manager\nmCurrentFocus=null",
            TARGET_PACKAGE,
        )

        assertEquals(
            "capture_status=observed input_dispatcher.focused_windows=none; " +
                "input_dispatcher.focused_applications=none",
            explicitNoFocus,
        )
        assertFalse(explicitNoFocus.contains("<none>"))
        assertEquals("capture_status=no_matching_fields", absentField)
        assertEquals(
            "capture_status=observed input_dispatcher.focused_windows=ambiguous",
            ambiguousWindows,
        )
        assertEquals("capture_status=observed window_manager.current_focus=none", windowManagerNull)
    }

    @Test
    fun distinguishesNoMatchingFieldsFromAValidNullFocus() {
        assertEquals(
            "capture_status=no_matching_fields",
            FocusOwnerDiagnosticParser.summarize("window_manager\nunrelated=private-data", TARGET_PACKAGE),
        )
    }

    @Test
    fun classifiesTheWindowManagerTimeoutWithoutRetainingItsRawText() {
        val summary = FocusOwnerDiagnosticParser.summarize(
            "window_manager\n*** SERVICE 'window' DUMP TIMEOUT (1000ms) EXPIRED ***",
            TARGET_PACKAGE,
        )

        assertEquals("capture_status=no_matching_fields window_manager_source=timed_out", summary)
        assertFalse(summary.contains("SERVICE 'window'"))
        assertFalse(summary.contains("1000ms"))
    }

    @Test
    fun classifiesTheInputDispatcherTimeoutWithoutRetainingItsRawText() {
        val summary = FocusOwnerDiagnosticParser.summarize(
            "input_dispatcher\n*** SERVICE 'input' DUMP TIMEOUT (1000ms) EXPIRED ***",
            TARGET_PACKAGE,
        )

        assertEquals(
            "capture_status=no_matching_fields input_dispatcher_source=timed_out",
            summary,
        )
        assertFalse(summary.contains("SERVICE 'input'"))
        assertFalse(summary.contains("1000ms"))
    }

    @Test
    fun preservesClassificationSeparatorsAlongsideTheWindowManagerTimeoutStatus() {
        val summary = FocusOwnerDiagnosticParser.summarize(
            """
                window_manager
                mCurrentFocus=Window{u0 $TARGET_PACKAGE/.Main}
                *** SERVICE 'window' DUMP TIMEOUT (1000ms) EXPIRED ***
                input_dispatcher
                FocusedWindows: WindowInfo{name='com.android.systemui/.StatusBar'}
            """.trimIndent(),
            TARGET_PACKAGE,
        )

        assertEquals(
            "capture_status=observed window_manager_source=timed_out " +
                "window_manager.current_focus=target; input_dispatcher.focused_windows=system_ui",
            summary,
        )
    }

    @Test
    fun reportsUnavailableWhenCaptureFails() {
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
    fun marksCharacterLimitWithoutRetainingRawContents() {
        val privateWindowTitle = "private-window-title-not-retained"
        val lines = listOf(
            "window_manager",
            "mCurrentFocus=Window{u0 $TARGET_PACKAGE/.Main}",
        ) + List(14) { privateWindowTitle.padEnd(142, 'x') }
        val rawOutput = lines.joinToString("\n")

        assertTrue(rawOutput.length > 2_048)
        assertEquals(16, lines.size)
        assertTrue(lines.all { it.length < 240 })

        val summary = FocusOwnerDiagnosticParser.summarize(rawOutput, TARGET_PACKAGE)

        assertEquals("capture_status=limit_reached window_manager.current_focus=target", summary)
        assertFalse(summary.contains(privateWindowTitle))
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
