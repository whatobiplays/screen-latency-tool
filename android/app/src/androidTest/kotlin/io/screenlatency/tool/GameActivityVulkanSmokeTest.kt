package io.screenlatency.tool

import android.content.Intent
import android.os.SystemClock
import android.view.InputDevice
import android.view.KeyCharacterMap
import android.view.KeyEvent
import androidx.test.core.app.ActivityScenario
import androidx.test.core.app.ApplicationProvider
import androidx.test.ext.junit.runners.AndroidJUnit4
import androidx.test.platform.app.InstrumentationRegistry
import org.junit.Assert.assertEquals
import org.junit.Assert.assertTrue
import org.junit.Test
import org.junit.runner.RunWith

/** Exercises real framework delivery into GameActivity and software Vulkan presentation. */
@RunWith(AndroidJUnit4::class)
class GameActivityVulkanSmokeTest {
    @Test
    fun gameActivityInputChangesNativeVulkanStimulus() {
        val context = ApplicationProvider.getApplicationContext<android.content.Context>()
        val intent = Intent(context, MainActivity::class.java)
        val scenario = ActivityScenario.launch<MainActivity>(intent)
        val automation = InstrumentationRegistry.getInstrumentation().uiAutomation
        try {
            assertTrue("Vulkan FIFO rendering did not become ready", waitUntil(scenario) { snapshot ->
                snapshot.available && snapshot.fifoReady && snapshot.successfulVulkanFrameCount > 0L
            })
            assertTrue(
                "GameActivity window did not receive input focus",
                waitForWindowFocus(scenario),
            )
            scenario.onActivity { activity ->
                assertTrue("Software smoke mode could not enter fullscreen", activity.startSoftwareSmokeForTest())
            }
            val framesBeforeSurfaceRecreation = snapshot(scenario).successfulVulkanFrameCount
            scenario.onActivity { activity ->
                assertTrue(
                    "Smoke mode could not request native surface recreation",
                    activity.recreateNativeSurfaceForTest(),
                )
            }
            assertTrue(
                "Vulkan FIFO rendering did not recover after native surface recreation",
                waitUntil(scenario) { current ->
                    current.available && current.fifoReady &&
                        current.successfulVulkanFrameCount > framesBeforeSurfaceRecreation
                },
            )
            val fullscreenSettled = waitForStableFullscreen(scenario)
            var fullscreenEvidence = ""
            scenario.onActivity { activity ->
                fullscreenEvidence = activity.softwareSmokeFullscreenDiagnosticsForTest()
            }
            assertTrue(
                "Fullscreen system bars and Vulkan frames did not settle: " +
                    "$fullscreenEvidence snapshot=${snapshot(scenario)}",
                fullscreenSettled,
            )
            assertTrue(
                "Native surface recreation did not report its device-idle retirement path",
                waitForDiagnostic(
                    scenario,
                    "renderer_retirement_path=surface-teardown-device-idle-no-present-engine-proof",
                ),
            )
            scenario.onActivity { activity ->
                assertTrue("Native software attempt could not be armed", activity.beginSoftwareSmokeForTest())
            }
            assertTrue(
                "Native looper did not acknowledge the pre-attempt input drain",
                waitForSmokeInputReadiness(scenario),
            )
            scenario.onActivity { activity ->
                assertTrue("Native software attempt could not arm after the drain acknowledgement",
                    activity.armSoftwareSmokeAfterReadinessForTest())
            }

            SystemClock.sleep(2)
            assertTrue("Android gamepad down event was rejected", injectGamepadPress(automation))
            val provisionalInputPresented = waitUntil(scenario) { snapshot ->
                snapshot.downSeen && snapshot.upSeen && snapshot.whitePresented &&
                    snapshot.blackPresentedAfterWhite && snapshot.acknowledgedSequence == 0L &&
                    snapshot.softwareSmokeDownCount == 1L && snapshot.softwareSmokeUpCount == 1L
            }
            if (!provisionalInputPresented) {
                var failureEvidence = ""
                scenario.onActivity { activity ->
                    val current = activity.softwareSmokeSnapshotForTest()
                    failureEvidence = "snapshot=$current\n${activity.softwareSmokeDiagnosticsForTest()}"
                }
                assertTrue("Pre-ack input did not produce provisional white and later black frames: $failureEvidence", provisionalInputPresented)
            }

            var usbCompletionAccepted = false
            var usbCompletionEvidence = ""
            scenario.onActivity { activity ->
                usbCompletionAccepted = activity.finishSoftwareSmokeForTest()
                usbCompletionEvidence =
                    "snapshot=${activity.softwareSmokeSnapshotForTest()}\n" +
                        activity.softwareSmokeDiagnosticsForTest()
            }
            assertTrue(
                "Native state rejected the software USB completion: $usbCompletionEvidence",
                usbCompletionAccepted,
            )
            var delayedAcknowledgementAccepted = false
            scenario.onActivity { activity ->
                delayedAcknowledgementAccepted = activity.acknowledgeSoftwareSmokeForTest()
            }
            assertTrue("Native state rejected the delayed firmware acknowledgement", delayedAcknowledgementAccepted)
            val sealed = waitUntil(scenario) { snapshot ->
                snapshot.available && snapshot.phase == PHASE_SEALED &&
                    snapshot.blackPresentedAfterWhite && snapshot.softwareSmokeUpCount == 1L
            }
            if (!sealed) {
                var failureEvidence = ""
                scenario.onActivity { activity ->
                    val current = activity.softwareSmokeSnapshotForTest()
                    failureEvidence = "snapshot=$current\n${activity.softwareSmokeDiagnosticsForTest()}"
                }
                assertTrue("Native white-to-black attempt did not seal: $failureEvidence", sealed)
            }
            val finalSnapshot = snapshot(scenario)
            assertTrue(finalSnapshot.available)
            assertEquals(PHASE_SEALED, finalSnapshot.phase)
            assertTrue(finalSnapshot.downSeen)
            assertTrue(finalSnapshot.upSeen)
            assertTrue(finalSnapshot.whitePresented)
            assertTrue(finalSnapshot.blackPresentedAfterWhite)
            assertEquals(1L, finalSnapshot.softwareSmokeDownCount)
            assertEquals(1L, finalSnapshot.softwareSmokeUpCount)
            assertTrue("No native GameActivity key events were observed", finalSnapshot.nativeInputEventCount >= 2L)
            assertTrue("No successful Vulkan FIFO frames were observed", finalSnapshot.successfulVulkanFrameCount > 0L)
            scenario.onActivity { activity ->
                val diagnostics = activity.softwareSmokeDiagnosticsForTest()
                assertTrue("Native input diagnostics were not retained", diagnostics.contains("input event_uptime_ns="))
                assertTrue("Native frame sampling diagnostics were not retained", diagnostics.contains("sample_uptime_ns="))
                assertTrue("Native presentation result was not retained", diagnostics.contains("presentation=success"))
                assertTrue("FIFO swapchain configuration was not exposed", diagnostics.contains("present_mode=VK_PRESENT_MODE_FIFO_KHR"))
                assertTrue("Android display mode was not exposed", diagnostics.contains("android_display_mode="))
                assertTrue("Vulkan retirement path was not exposed", diagnostics.contains("renderer_retirement_path="))
                assertTrue("Pre-ack input was not bound to the delayed ACK", diagnostics.contains("sequence=1 input event_uptime_ns="))
            }

            val idleBlackBaselineRestored = waitUntil(scenario) { snapshot ->
                snapshot.available && snapshot.phase == PHASE_SEALED && snapshot.fifoReady
            }
            assertTrue(
                "Renderer did not restore its black FIFO baseline after sealing",
                idleBlackBaselineRestored,
            )

            scenario.onActivity { activity ->
                assertTrue("Second software attempt could not request native input readiness",
                    activity.beginSoftwareSmokeForTest())
            }
            assertTrue(
                "Native looper did not acknowledge readiness for delayed input delivery",
                waitForSmokeInputReadiness(scenario),
            )
            scenario.onActivity { activity ->
                assertTrue("Second software attempt could not arm after the drain acknowledgement",
                    activity.armSoftwareSmokeAfterReadinessForTest())
            }
            var secondUsbCompletionAccepted = false
            scenario.onActivity { activity ->
                secondUsbCompletionAccepted = activity.finishSoftwareSmokeForTest()
            }
            assertTrue("Native state rejected USB success before delayed input delivery",
                secondUsbCompletionAccepted)
            var secondAcknowledgementAccepted = false
            scenario.onActivity { activity ->
                secondAcknowledgementAccepted = activity.acknowledgeSoftwareSmokeForTest()
            }
            assertTrue("Native state rejected delayed sequence acknowledgement",
                secondAcknowledgementAccepted)
            val reconcilingBeforeInput = snapshot(scenario)
            assertTrue(
                "USB success and sequence acknowledgement did not enter reconciliation before input delivery: " +
                    "snapshot=$reconcilingBeforeInput",
                reconcilingBeforeInput.available &&
                    reconcilingBeforeInput.phase == PHASE_RECONCILING &&
                    reconcilingBeforeInput.acknowledgedSequence > 0L &&
                    !reconcilingBeforeInput.downSeen && !reconcilingBeforeInput.upSeen,
            )
            assertTrue("Delayed GameActivity button pair was rejected",
                injectGamepadPress(automation))
            val delayedInputSealed = waitUntil(scenario) { current ->
                current.available && current.phase == PHASE_SEALED &&
                    current.downSeen && current.upSeen && current.whitePresented &&
                    current.blackPresentedAfterWhite
            }
            if (!delayedInputSealed) {
                var failureEvidence = ""
                scenario.onActivity { activity ->
                    failureEvidence = "snapshot=${activity.softwareSmokeSnapshotForTest()}\n" +
                        activity.softwareSmokeDiagnosticsForTest()
                }
                assertTrue("USB success was not reconciled with delayed GameActivity input: $failureEvidence",
                    delayedInputSealed)
            }

            scenario.onActivity { activity ->
                assertTrue("Third software attempt could not be armed", activity.beginSoftwareSmokeForTest())
            }
            assertTrue("Native looper did not acknowledge readiness for the active recreation case",
                waitForSmokeInputReadiness(scenario))
            scenario.onActivity { activity ->
                assertTrue("Third software attempt did not arm after input drain",
                    activity.armSoftwareSmokeAfterReadinessForTest())
            }
            scenario.recreate()
            assertTrue(
                "Activity recreation did not preserve active-attempt invalidation evidence",
                waitForDiagnostic(scenario, "failure=lifecycle-changed"),
            )
            var recreationEvidence = ""
            scenario.onActivity { activity -> recreationEvidence = activity.softwareSmokeDiagnosticsForTest() }
            assertTrue("Recreated Activity did not retain the invalidated attempt", recreationEvidence.contains("phase=invalid"))
            assertTrue("Recreation truncated the previous accepted input summary",
                recreationEvidence.contains("summary_input_down event_uptime_ns="))
            assertTrue("Recreation truncated the white transition-frame summary",
                recreationEvidence.contains("summary_white_transition_frame number="))
            assertTrue("Recreation truncated the later black transition-frame summary",
                recreationEvidence.contains("summary_black_transition_frame number="))
            assertTrue("Recreation did not retain presentation configuration",
                recreationEvidence.contains("present_mode=VK_PRESENT_MODE_FIFO_KHR"))
        } finally {
            scenario.close()
        }
    }

    private fun injectGamepadPress(automation: android.app.UiAutomation): Boolean {
        val downTime = SystemClock.uptimeMillis()
        val down = gamepadEvent(downTime, downTime, KeyEvent.ACTION_DOWN)
        if (!automation.injectInputEvent(down, true)) return false

        SystemClock.sleep(150)
        val up = gamepadEvent(downTime, SystemClock.uptimeMillis(), KeyEvent.ACTION_UP)
        return automation.injectInputEvent(up, true)
    }

    private fun gamepadEvent(downTime: Long, eventTime: Long, action: Int): KeyEvent =
        KeyEvent(
            downTime,
            eventTime,
            action,
            KeyEvent.KEYCODE_BUTTON_A,
            0,
            0,
            KeyCharacterMap.VIRTUAL_KEYBOARD,
            0,
            KeyEvent.FLAG_FROM_SYSTEM,
            InputDevice.SOURCE_GAMEPAD,
        )

    private fun waitUntil(
        scenario: ActivityScenario<MainActivity>,
        condition: (NativeAttemptSnapshot) -> Boolean,
    ): Boolean {
        val deadline = SystemClock.uptimeMillis() + WAIT_TIMEOUT_MS
        while (SystemClock.uptimeMillis() < deadline) {
            val current = snapshot(scenario)
            if (condition(current)) return true
            if (current.available && current.phase == PHASE_INVALID) {
                throw AssertionError(
                    "Unexpected terminal native invalidation before the expected state: " +
                        terminalInvalidationEvidence(scenario, current),
                )
            }
            Thread.sleep(POLL_INTERVAL_MS)
        }
        return false
    }

    private fun terminalInvalidationEvidence(
        scenario: ActivityScenario<MainActivity>,
        current: NativeAttemptSnapshot,
    ): String {
        val nativeDiagnostics = runCatching { NativeStimulusBridge.attemptDiagnostics() }
            .getOrDefault("native_attempt_diagnostics=unavailable")
        val nativeSummary = runCatching { NativeStimulusBridge.attemptSummary() }
            .getOrDefault("native_attempt_summary=unavailable")
        var activityDiagnostics = "activity_diagnostics=unavailable"
        runCatching {
            scenario.onActivity { activity ->
                activityDiagnostics = activity.softwareSmokeDiagnosticsForTest()
            }
        }
        return "snapshot=$current\n$activityDiagnostics\n" +
            "native_attempt_summary=$nativeSummary\n$nativeDiagnostics"
    }

    private fun waitForStableFullscreen(scenario: ActivityScenario<MainActivity>): Boolean {
        val deadline = SystemClock.uptimeMillis() + WAIT_TIMEOUT_MS
        var stableSinceUptimeMs = 0L
        var initialFrameCount = 0L
        while (SystemClock.uptimeMillis() < deadline) {
            var fullscreenReady = false
            var windowFocused = false
            scenario.onActivity { activity ->
                fullscreenReady = activity.softwareSmokeFullscreenReadyForTest()
                windowFocused = activity.softwareSmokeWindowFocusedForTest()
            }
            val current = snapshot(scenario)
            val nowUptimeMs = SystemClock.uptimeMillis()
            if (fullscreenReady && windowFocused && current.available && current.fifoReady) {
                if (stableSinceUptimeMs == 0L) {
                    stableSinceUptimeMs = nowUptimeMs
                    initialFrameCount = current.successfulVulkanFrameCount
                }
                if (nowUptimeMs - stableSinceUptimeMs >= FULLSCREEN_STABLE_MS &&
                    current.successfulVulkanFrameCount - initialFrameCount >= FULLSCREEN_STABLE_FRAME_COUNT
                ) {
                    return true
                }
            } else {
                stableSinceUptimeMs = 0L
            }
            Thread.sleep(POLL_INTERVAL_MS)
        }
        return false
    }

    private fun waitForWindowFocus(scenario: ActivityScenario<MainActivity>): Boolean {
        val deadline = SystemClock.uptimeMillis() + WAIT_TIMEOUT_MS
        while (SystemClock.uptimeMillis() < deadline) {
            var focused = false
            scenario.onActivity { activity ->
                focused = activity.softwareSmokeWindowFocusedForTest()
            }
            if (focused) return true
            Thread.sleep(POLL_INTERVAL_MS)
        }
        return false
    }

    private fun waitForSmokeInputReadiness(scenario: ActivityScenario<MainActivity>): Boolean {
        val deadline = SystemClock.uptimeMillis() + WAIT_TIMEOUT_MS
        while (SystemClock.uptimeMillis() < deadline) {
            var ready = false
            scenario.onActivity { activity ->
                ready = activity.softwareSmokeInputReadinessAcknowledgedForTest()
            }
            if (ready) return true
            Thread.sleep(POLL_INTERVAL_MS)
        }
        return false
    }

    private fun waitForDiagnostic(
        scenario: ActivityScenario<MainActivity>,
        expected: String,
    ): Boolean {
        val deadline = SystemClock.uptimeMillis() + WAIT_TIMEOUT_MS
        while (SystemClock.uptimeMillis() < deadline) {
            var diagnostics = ""
            scenario.onActivity { activity -> diagnostics = activity.softwareSmokeDiagnosticsForTest() }
            if (diagnostics.contains(expected)) return true
            Thread.sleep(POLL_INTERVAL_MS)
        }
        return false
    }

    private fun snapshot(scenario: ActivityScenario<MainActivity>): NativeAttemptSnapshot {
        var value = NativeAttemptSnapshot.fromNativeValues(longArrayOf())
        scenario.onActivity { value = it.softwareSmokeSnapshotForTest() }
        return value
    }

    companion object {
        private const val PHASE_RECONCILING = 3
        private const val PHASE_SEALED = 4
        private const val PHASE_INVALID = 5
        private const val WAIT_TIMEOUT_MS = 10_000L
        private const val POLL_INTERVAL_MS = 25L
        private const val FULLSCREEN_STABLE_MS = 500L
        private const val FULLSCREEN_STABLE_FRAME_COUNT = 20L
    }
}
