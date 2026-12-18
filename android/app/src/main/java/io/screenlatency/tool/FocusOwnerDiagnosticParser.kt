package io.screenlatency.tool

import java.io.ByteArrayOutputStream
import java.io.InputStream

/**
 * Reduces bounded system focus dumps to fixed smoke-test diagnostics.
 *
 * Capture reads each direct query in chunks and logs only fixed field labels and owner
 * categories. Window IDs, titles, and package names are discarded after classification. A cap
 * status marks output that may be incomplete.
 */
internal object FocusOwnerDiagnosticParser {
    internal const val MAX_OUTPUT_BYTES = 2_048
    internal const val WINDOW_MANAGER_QUERY = "dumpsys -t 1 window displays"
    internal const val INPUT_DISPATCHER_QUERY = "dumpsys -t 1 input"
    internal val QUERY_COMMANDS = listOf(WINDOW_MANAGER_QUERY, INPUT_DISPATCHER_QUERY)
    private const val MAX_OUTPUT_CHARS = 2_048
    private const val MAX_LINES = 16
    private const val MAX_CAPTURE_LINES = MAX_OUTPUT_BYTES
    private const val MAX_LINE_CHARS = 240

    private const val WINDOW_MANAGER = "window_manager"
    private const val INPUT_DISPATCHER = "input_dispatcher"
    private const val MAX_BYTES_PER_QUERY = MAX_OUTPUT_BYTES / 2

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

    private val inputDispatcherTimeoutLine = Regex(
        """^\*\*\* SERVICE 'input' DUMP TIMEOUT \(\d+ms\) EXPIRED \*\*\*$""",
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

    private data class Query(val source: String, val command: String)
    private data class BoundedOutput(val output: String, val byteLimitReached: Boolean)

    private val queries = listOf(
        Query(WINDOW_MANAGER, WINDOW_MANAGER_QUERY),
        Query(INPUT_DISPATCHER, INPUT_DISPATCHER_QUERY),
    )

    /** Runs the two fixed queries and returns only their sanitized classifications. */
    fun capture(targetPackage: String, executeCommand: (String) -> InputStream): String =
        runCatching {
            queries.joinToString(" ") { query ->
                val bounded = readBounded(executeCommand(query.command), MAX_BYTES_PER_QUERY)
                val summary = summarizeCapture(
                    "${query.source}\n${bounded.output}",
                    targetPackage,
                    bounded.byteLimitReached,
                )
                "${query.source}{$summary}"
            }
        }.getOrElse { captureUnavailable() }

    private fun readBounded(input: InputStream, maximumBytes: Int): BoundedOutput {
        val output = ByteArrayOutputStream(maximumBytes)
        input.use { stream ->
            val buffer = ByteArray(256)
            while (output.size() < maximumBytes) {
                val bytesToRead = minOf(buffer.size, maximumBytes - output.size())
                val bytesRead = stream.read(buffer, 0, bytesToRead)
                if (bytesRead <= 0) break
                output.write(buffer, 0, bytesRead)
            }
        }
        return BoundedOutput(
            output = output.toString(Charsets.UTF_8.name()).trim(),
            byteLimitReached = output.size() == maximumBytes,
        )
    }

    /** Returns classifications only; source dump contents are never copied to the result. */
    fun summarize(
        rawOutput: String,
        targetPackage: String,
        byteLimitReached: Boolean = false,
    ): String = summarizeWithLineLimit(rawOutput, targetPackage, byteLimitReached, MAX_LINES)

    private fun summarizeCapture(
        rawOutput: String,
        targetPackage: String,
        byteLimitReached: Boolean,
    ): String = summarizeWithLineLimit(
        rawOutput,
        targetPackage,
        byteLimitReached,
        MAX_CAPTURE_LINES,
    )

    private fun summarizeWithLineLimit(
        rawOutput: String,
        targetPackage: String,
        byteLimitReached: Boolean,
        maxLines: Int,
    ): String {
        val fieldContents = mutableMapOf<String, MutableList<String>>()
        var section: String? = null
        var pendingField: String? = null
        val characterBoundedOutput = rawOutput.take(MAX_OUTPUT_CHARS + 1)
        val characterLimitReached = characterBoundedOutput.length > MAX_OUTPUT_CHARS
        val lines = characterBoundedOutput.take(MAX_OUTPUT_CHARS)
            .lineSequence()
            .take(maxLines + 1)
            .toList()
        val lineCountLimitReached = lines.size > maxLines
        val consideredLines = lines.take(maxLines)
        val lineLengthLimitReached = consideredLines.any { it.length > MAX_LINE_CHARS }
        val limitReached = byteLimitReached || characterLimitReached ||
            lineCountLimitReached || lineLengthLimitReached
        var windowManagerTimedOut = false
        var inputDispatcherTimedOut = false

        consideredLines.forEach { rawLine ->
            val line = rawLine.take(MAX_LINE_CHARS)
            if (windowManagerTimeoutLine.matches(line.trim())) {
                windowManagerTimedOut = true
                pendingField = null
                return@forEach
            }
            if (inputDispatcherTimeoutLine.matches(line.trim())) {
                inputDispatcherTimedOut = true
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
            if (inputDispatcherTimedOut) add("input_dispatcher_source=timed_out")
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
