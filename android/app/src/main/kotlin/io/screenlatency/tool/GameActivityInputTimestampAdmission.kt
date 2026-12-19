package io.screenlatency.tool

/**
 * Calls [dispatch] only after an uptime-millisecond value is strictly later than the native arm time.
 *
 * If no eligible value appears within 50 ms, this throws without calling [dispatch].
 */
internal object GameActivityInputTimestampAdmission {
    const val READY_TIMEOUT_MS = 50L
    const val NANOS_PER_MILLISECOND = 1_000_000L

    fun dispatchWhenReady(
        armedAtUptimeNs: Long,
        uptimeMillis: () -> Long,
        deadlineUptimeMillis: () -> Long,
        yieldThread: () -> Unit,
        dispatch: (Long) -> Boolean,
    ): Boolean {
        if (armedAtUptimeNs <= 0L) {
            throw AssertionError("The native smoke arm timestamp is unavailable")
        }

        val deadlineUptimeMs = deadlineUptimeMillis() + READY_TIMEOUT_MS
        while (true) {
            val candidateUptimeMs = uptimeMillis()
            if (isStrictlyLater(armedAtUptimeNs, candidateUptimeMs)) {
                return dispatch(candidateUptimeMs)
            }
            if (deadlineUptimeMillis() >= deadlineUptimeMs) {
                throw AssertionError(
                    "No strictly later millisecond input timestamp became available within " +
                        "$READY_TIMEOUT_MS ms; arm_uptime_ns=$armedAtUptimeNs " +
                        "candidate_uptime_ms=$candidateUptimeMs",
                )
            }
            yieldThread()
        }
    }

    fun isStrictlyLater(armedAtUptimeNs: Long, eventTimeUptimeMs: Long): Boolean =
        eventTimeUptimeMs * NANOS_PER_MILLISECOND > armedAtUptimeNs
}
