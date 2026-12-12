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

            SystemClock.sleep(2)
            assertTrue("Android gamepad down event was rejected", injectGamepadPress(automation))
            val whitePresented = waitUntil(scenario) { snapshot ->
                snapshot.downSeen && snapshot.whitePresented && snapshot.softwareSmokeDownCount == 1L
            }
            if (!whitePresented) {
                var failureEvidence = ""
                scenario.onActivity { activity ->
                    val current = activity.softwareSmokeSnapshotForTest()
                    failureEvidence = "snapshot=$current\n${activity.softwareSmokeDiagnosticsForTest()}"
                }
                assertTrue("GameActivity did not present the native white stimulus: $failureEvidence", whitePresented)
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
            }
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
            if (condition(snapshot(scenario))) return true
            Thread.sleep(POLL_INTERVAL_MS)
        }
        return false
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
        private const val PHASE_SEALED = 4
        private const val WAIT_TIMEOUT_MS = 10_000L
        private const val POLL_INTERVAL_MS = 25L
        private const val FULLSCREEN_STABLE_MS = 500L
        private const val FULLSCREEN_STABLE_FRAME_COUNT = 20L
    }
}
