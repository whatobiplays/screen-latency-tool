package io.screenlatency.tool

private const val MAX_RETAINED_ATTEMPT_SUMMARIES = 4
private const val ATTEMPT_SUMMARY_BEGIN = "attempt_summary_begin generation="

/** Returns a generation beyond both saved attempts and the process counter. */
internal fun nextNativeOperationGeneration(
    lastIssuedGeneration: Long,
    restoredAttemptSummary: String,
    uptimeNanos: Long,
): Long {
    val restoredHighWatermark = restoredAttemptSummary.lineSequence()
        .filter { it.startsWith(ATTEMPT_SUMMARY_BEGIN) }
        .mapNotNull {
            it.substringAfter(ATTEMPT_SUMMARY_BEGIN).substringBefore(' ').toLongOrNull()
        }
        .filter { it > 0L }
        .maxOrNull() ?: 0L
    val highWatermark = maxOf(lastIssuedGeneration, restoredHighWatermark)
    check(highWatermark < Long.MAX_VALUE) { "Native operation generation is exhausted" }
    return maxOf(1L, uptimeNanos, highWatermark + 1L)
}

/** Keeps complete summaries for the newest attempts when Activity state is restored. */
internal fun mergeNativeAttemptSummaries(previous: String, current: String): String {
    val summaries = linkedMapOf<String, String>()
    for (source in listOf(previous, current)) {
        var generation: String? = null
        var block = StringBuilder()
        for (line in source.lineSequence()) {
            if (generation == null && line.startsWith(ATTEMPT_SUMMARY_BEGIN)) {
                generation = line.substringAfter(ATTEMPT_SUMMARY_BEGIN).substringBefore(' ')
                if (generation.toLongOrNull() == null) {
                    generation = null
                    continue
                }
                block.append(line).append('\n')
            } else if (generation != null) {
                block.append(line).append('\n')
                if (line == "attempt_summary_end generation=$generation") {
                    summaries.remove(generation)
                    summaries[generation] = block.toString().trimEnd()
                    generation = null
                    block = StringBuilder()
                }
            }
        }
    }
    val retained = summaries.values.toList().takeLast(MAX_RETAINED_ATTEMPT_SUMMARIES)
    return if (retained.isEmpty()) "" else buildString {
        append("critical_attempt_summaries retained=${retained.size}\n")
        retained.forEach { append(it).append('\n') }
    }
}
