package io.screenlatency.tool

/**
 * Reduces system focus dumps to a bounded summary for smoke-test diagnostics.
 *
 * Raw dumps can contain window IDs, titles, and package names. The summary keeps
 * only fixed field labels and owner categories before the test writes a log entry.
 * A limit status marks summaries that may contain only part of the dump.
 */
internal object FocusOwnerDiagnosticParser {
    internal const val MAX_OUTPUT_BYTES = 2_048
    internal const val WINDOW_MANAGER_QUERY = "dumpsys -t 1 window displays"
    private const val MAX_OUTPUT_CHARS = 2_048
    private const val MAX_LINES = 16
    private const val MAX_LINE_CHARS = 240

    private const val WINDOW_MANAGER = "window_manager"
    private const val INPUT_DISPATCHER = "input_dispatcher"

    private val fieldOrder = listOf(
        "window_manager.current_focus",
        "window_manager.focused_app",
        "window_manager.focused_window",
        "input_dispatcher.focused_windows",
        "input_dispatcher.focused_applications",
        "input_dispatcher.focused_window",
        "input_dispatcher.focused_application",
    )

    private val packageComponent = Regex(
        """(?<![A-Za-z0-9_])([A-Za-z][A-Za-z0-9_]*(?:\.[A-Za-z0-9_]+)+)/[A-Za-z0-9_.$]+""",
    )
    private val windowManagerTimeoutLine = Regex(
        """^\*\*\* SERVICE ['"]window['"] DUMP TIMEOUT \(\d+ms\) EXPIRED \*\*\*$""",
    )

    private val systemOwnerCategories = mapOf(
        "com.android.systemui" to "system_ui",
        "com.android.launcher3" to "launcher",
        "com.google.android.apps.nexuslauncher" to "launcher",
        "com.android.inputmethod.latin" to "input_method",
        "com.google.android.inputmethod.latin" to "input_method",
        "com.android.permissioncontroller" to "permission_controller",
        "com.google.android.permissioncontroller" to "permission_controller",
        "com.android.settings" to "settings",
    )

    /** Returns classifications only; source dump contents are never copied to the result. */
    fun summarize(
        rawOutput: String,
        targetPackage: String,
        byteLimitReached: Boolean = false,
    ): String {
        val fieldContents = mutableMapOf<String, MutableList<String>>()
        var section: String? = null
        var pendingField: String? = null
        val characterBoundedOutput = rawOutput.take(MAX_OUTPUT_CHARS + 1)
        val characterLimitReached = characterBoundedOutput.length > MAX_OUTPUT_CHARS
        val lines = characterBoundedOutput.take(MAX_OUTPUT_CHARS)
            .lineSequence()
            .take(MAX_LINES + 1)
            .toList()
        val lineCountLimitReached = lines.size > MAX_LINES
        val consideredLines = lines.take(MAX_LINES)
        val lineLengthLimitReached = consideredLines.any { it.length > MAX_LINE_CHARS }
        val limitReached = byteLimitReached || characterLimitReached ||
            lineCountLimitReached || lineLengthLimitReached
        var windowManagerTimedOut = false

        consideredLines.forEach { rawLine ->
            val line = rawLine.take(MAX_LINE_CHARS)
            if (windowManagerTimeoutLine.matches(line.trim())) {
                windowManagerTimedOut = true
                pendingField = null
                return@forEach
            }
            when (line.trim()) {
                WINDOW_MANAGER -> {
                    section = WINDOW_MANAGER
                    pendingField = null
                    return@forEach
                }

                INPUT_DISPATCHER -> {
                    section = INPUT_DISPATCHER
                    pendingField = null
                    return@forEach
                }
            }

            val field = fieldFor(section, line)
            if (field != null) {
                pendingField = field
                fieldContents.getOrPut(field, ::mutableListOf).add(line)
            } else {
                pendingField?.let { fieldContents.getOrPut(it, ::mutableListOf).add(line) }
            }
        }

        val classifications = fieldOrder.mapNotNull { field ->
            val contents = fieldContents[field] ?: return@mapNotNull null
            val fieldContent = contents.joinToString("\n")
            val owner = if (isExplicitInputDispatcherNoFocusSentinel(field, fieldContent)) {
                "none"
            } else {
                classifyOwner(fieldContent, targetPackage)
            }
            "$field=$owner"
        }
        val captureStatus = when {
            limitReached -> "limit_reached"
            classifications.isEmpty() -> "no_matching_fields"
            else -> "observed"
        }
        val statusFields = buildList {
            add("capture_status=$captureStatus")
            if (windowManagerTimedOut) add("window_manager_source=timed_out")
        }.joinToString(" ")
        if (classifications.isEmpty()) return statusFields
        return "$statusFields ${classifications.joinToString("; ")}"
    }

    fun captureUnavailable(): String = "capture_status=unavailable"

    private fun fieldFor(section: String?, line: String): String? {
        val label = line.trimStart().substringBefore(':').substringBefore('=').trim()
        return when (section) {
            WINDOW_MANAGER -> when (label) {
                "mCurrentFocus" -> "window_manager.current_focus"
                "mFocusedApp" -> "window_manager.focused_app"
                "mFocusedWindow" -> "window_manager.focused_window"
                else -> null
            }

            INPUT_DISPATCHER -> when (label.lowercase()) {
                "focusedwindows", "mfocusedwindows" -> "input_dispatcher.focused_windows"
                "focusedapplications", "mfocusedapplications" -> "input_dispatcher.focused_applications"
                "focusedwindow", "mfocusedwindow" -> "input_dispatcher.focused_window"
                "focusedapplication", "mfocusedapplication" -> "input_dispatcher.focused_application"
                else -> null
            }

            else -> null
        }
    }

    private fun isExplicitInputDispatcherNoFocusSentinel(field: String, fieldContent: String): Boolean {
        val documentedLabel = when (field) {
            "input_dispatcher.focused_windows" -> "FocusedWindows"
            "input_dispatcher.focused_applications" -> "FocusedApplications"
            else -> return false
        }
        return fieldContent.lineSequence().any { line ->
            val trimmedLine = line.trim()
            trimmedLine.substringBefore(':').trim() == documentedLabel &&
                trimmedLine.substringAfter(':', missingDelimiterValue = "").trim() == "<none>"
        }
    }

    private fun classifyOwner(fieldContent: String, targetPackage: String): String {
        if (fieldContent.lineSequence().any { line ->
                val label = line.trimStart().substringBefore('=').trim()
                label in setOf("mCurrentFocus", "mFocusedApp", "mFocusedWindow") &&
                    line.substringAfter('=', missingDelimiterValue = "").trim() == "null"
            }) {
            return "none"
        }
        val packages = packageComponent.findAll(fieldContent)
            .map { it.groupValues[1] }
            .toSet()
        if (packages.isEmpty()) return "unrecognized"

        val categories = packages.map { packageName ->
            when {
                packageName == targetPackage -> "target"
                else -> systemOwnerCategories[packageName] ?: "other"
            }
        }.toSet()
        return categories.singleOrNull() ?: "ambiguous"
    }
}
