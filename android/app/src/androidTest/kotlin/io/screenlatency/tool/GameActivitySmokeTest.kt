package io.screenlatency.tool

import android.content.Intent
import android.os.ParcelFileDescriptor
import android.os.SystemClock
import android.provider.Settings
import android.util.Log
import android.view.InputDevice
import android.view.KeyCharacterMap
import android.view.KeyEvent
import androidx.test.core.app.ActivityScenario
import androidx.test.core.app.ApplicationProvider
import androidx.test.ext.junit.runners.AndroidJUnit4
import androidx.test.platform.app.InstrumentationRegistry
import androidx.test.runner.lifecycle.ActivityLifecycleMonitorRegistry
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test
import org.junit.runner.RunWith

/** Exercises real framework delivery into GameActivity and software Vulkan presentation. */
@RunWith(AndroidJUnit4::class)
class GameActivitySmokeTest {
    @Test
    fun timestampReadinessTimeoutDoesNotInjectInput() {
        val deadlineSamples = longArrayOf(1_000L, 1_050L)
        var deadlineSampleIndex = 0
        var injectedEventCount = 0

        val timeout = try {
            injectGamepadPress(
                armedAtUptimeNs = 1_000L * NANOS_PER_MILLISECOND + NANOS_PER_MILLISECOND / 2,
                uptimeMillis = { 1_000L },
                deadlineUptimeMillis = {
                    if (deadlineSampleIndex >= deadlineSamples.size) {
                        throw AssertionError("Timestamp readiness polled after its simulated deadline")
                    }
                    deadlineSamples[deadlineSampleIndex++]
                },
                yieldThread = {},
                injectInputEvent = {
                    injectedEventCount++
                    false
                },
            )
            null
        } catch (failure: AssertionError) {
            failure
        }

        assertTrue(
            "Timestamp readiness did not fail at its bounded timeout",
            timeout?.message?.contains(
                "No strictly later millisecond input timestamp became available within 50 ms; " +
                    "arm_uptime_ns=1000500000 candidate_uptime_ms=1000",
            ) == true,
        )
        assertEquals("Input was dispatched before its timestamp became eligible", 0, injectedEventCount)
    }

    @Test
    fun gameActivityInputChangesNativeVulkanStimulus() {
        val context = ApplicationProvider.getApplicationContext<android.content.Context>()
        val automation = InstrumentationRegistry.getInstrumentation().uiAutomation
        assertDisposableSmokeEmulator(automation)
        val unconfirmedStartOnly =
            InstrumentationRegistry.getArguments().getString(UNCONFIRMED_START_ONLY_ARGUMENT) == "true"
        if (unconfirmedStartOnly) {
            assertEquals(
                "The unconfirmed-start check is restricted to the local disposable AVD",
                LOCAL_API_36_ARM64_AVD,
                shellOutput(automation, "getprop ro.boot.qemu.avd_name"),
            )
            runUnconfirmedStartOnly(context, automation)
            return
        }
        assertEquals(
            "The positive smoke requires confirmation before the Activity launches",
            IMMERSIVE_MODE_CONFIRMATION_CONFIRMED,
            immersiveModeConfirmationSetting(context),
        )
        val intent = Intent(context, MainActivity::class.java)
        var readinessStage = LIFECYCLE_STAGE_UNAVAILABLE
        var focusNonResumedStageSampled = false
        var unavailableStageSampled = false
        var finalFocusStage = LIFECYCLE_STAGE_UNAVAILABLE
        var finalFocusValue = false
        val scenario = ActivityScenario.launch<MainActivity>(intent)
        try {
            val vulkanReady = waitUntil(
                scenario,
                onActivitySample = { activity ->
                    readinessStage = activityLifecycleStage(activity)
                    if (readinessStage == LIFECYCLE_STAGE_UNAVAILABLE) unavailableStageSampled = true
                },
            ) { snapshot ->
                snapshot.available && snapshot.fifoReady && snapshot.successfulVulkanFrameCount > 0L
            }
            assertTrue("Vulkan FIFO rendering did not become ready", vulkanReady)
            val windowFocused = waitForWindowFocus(scenario) { focused, stage ->
                finalFocusValue = focused
                finalFocusStage = stage
                when (stage) {
                    LIFECYCLE_STAGE_UNAVAILABLE -> unavailableStageSampled = true
                    "RESUMED" -> Unit
                    else -> focusNonResumedStageSampled = true
                }
            }
            if (!windowFocused) {
                runCatching {
                    Log.e(
                        SMOKE_TEST_LOG_TAG,
                        "focus_lifecycle readiness_stage=$readinessStage " +
                            "focus_non_resumed_sampled=$focusNonResumedStageSampled " +
                            "unavailable_sampled=$unavailableStageSampled " +
                            "final_stage=$finalFocusStage final_focus=$finalFocusValue",
                    )
                }
                runCatching { logWindowFocusOwnerObservation(automation, context.packageName) }
            }
            assertTrue("GameActivity window did not receive input focus", windowFocused)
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

            var confirmationDeniedBeginAccepted = true
            scenario.onActivity { activity ->
                activity.setSoftwareSmokeImmersiveConfirmationDeniedForTest(denied = true)
            }
            try {
                scenario.onActivity { activity ->
                    assertTrue("Smoke mode or fullscreen focus was missing before begin guard check",
                        activity.softwareSmokeFullscreenReadyForTest())
                    assertFalse("Confirmation test gate did not deny begin",
                        activity.softwareSmokeImmersiveConfirmationEstablishedForTest())
                    confirmationDeniedBeginAccepted = activity.beginSoftwareSmokeForTest()
                }
                assertFalse(
                    "An Activity accepted begin while the confirmation test gate was denying it",
                    confirmationDeniedBeginAccepted,
                )
                assertEquals("Rejected begin created a native attempt", 0L, snapshot(scenario).generation)
            } finally {
                scenario.onActivity { activity ->
                    activity.setSoftwareSmokeImmersiveConfirmationDeniedForTest(denied = false)
                }
            }
            scenario.onActivity { activity ->
                assertTrue("Actual immersive confirmation was not established after begin guard check",
                    activity.softwareSmokeImmersiveConfirmationEstablishedForTest())
            }

            val firstAttemptPriorState = snapshot(scenario)
            scenario.onActivity { activity ->
                assertTrue("Native software attempt could not be armed", activity.beginSoftwareSmokeForTest())
            }
            assertTrue(
                "Native looper did not acknowledge the pre-attempt input drain",
                waitForSmokeInputReadiness(scenario),
            )
            assertSnapshotPollingDidNotArm(scenario, firstAttemptPriorState)

            var confirmationDeniedArmAccepted = true
            scenario.onActivity { activity ->
                activity.setSoftwareSmokeImmersiveConfirmationDeniedForTest(denied = true)
            }
            try {
                scenario.onActivity { activity ->
                    assertTrue(
                        "Input readiness was revoked before the unconfirmed arm check",
                        activity.softwareSmokeInputReadinessAcknowledgedForTest(),
                    )
                    assertTrue(
                        "Smoke mode or fullscreen focus was missing before the unconfirmed arm check",
                        activity.softwareSmokeFullscreenReadyForTest(),
                    )
                    assertFalse("Confirmation test gate did not deny arm",
                        activity.softwareSmokeImmersiveConfirmationEstablishedForTest())
                    confirmationDeniedArmAccepted = activity.armSoftwareSmokeAfterReadinessForTest()
                }
                assertFalse(
                    "An Activity accepted arm while the confirmation test gate was denying it",
                    confirmationDeniedArmAccepted,
                )
                assertSnapshotPollingDidNotArm(scenario, firstAttemptPriorState)
            } finally {
                scenario.onActivity { activity ->
                    activity.setSoftwareSmokeImmersiveConfirmationDeniedForTest(denied = false)
                }
            }
            scenario.onActivity { activity ->
                assertTrue("Actual immersive confirmation was not established before explicit arm",
                    activity.softwareSmokeImmersiveConfirmationEstablishedForTest())
            }
            var firstAttemptArmTimestampUptimeNs = 0L
            scenario.onActivity { activity ->
                assertTrue(
                    "Input readiness was revoked before the confirmed arm check",
                    activity.softwareSmokeInputReadinessAcknowledgedForTest(),
                )
                assertTrue(
                    "Smoke mode or fullscreen focus was missing before the confirmed arm check",
                    activity.softwareSmokeFullscreenReadyForTest(),
                )
                assertTrue("Native software attempt could not arm after the drain acknowledgement",
                    activity.armSoftwareSmokeAfterReadinessForTest())
                firstAttemptArmTimestampUptimeNs = activity.softwareSmokeArmTimestampUptimeNsForTest()
            }

            assertTrue(
                "Android gamepad down event was rejected",
                injectGamepadPress(firstAttemptArmTimestampUptimeNs) { event ->
                    automation.injectInputEvent(event, true)
                },
            )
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
                val acceptedInputProvenance = diagnostics.lineSequence()
                    .filter { it.startsWith("summary_input_down ") || it.startsWith("summary_input_up ") }
                    .joinToString("; ")
                Log.i(SMOKE_TEST_LOG_TAG, "native_input_provenance=$acceptedInputProvenance")
                assertTrue("Native input diagnostics were not retained", diagnostics.contains("input event_uptime_ns="))
                assertTrue("Native frame sampling diagnostics were not retained", diagnostics.contains("sample_uptime_ns="))
                assertTrue("Native presentation result was not retained", diagnostics.contains("presentation=success"))
                assertTrue("FIFO swapchain configuration was not exposed", diagnostics.contains("present_mode=VK_PRESENT_MODE_FIFO_KHR"))
                assertTrue("Android display mode was not exposed", diagnostics.contains("android_display_mode="))
                assertTrue("Vulkan retirement path was not exposed", diagnostics.contains("renderer_retirement_path="))
                assertTrue("Pre-ack input was not bound to the delayed ACK", diagnostics.contains("sequence=1 input event_uptime_ns="))
                val acceptedDown = diagnostics.lineSequence().firstOrNull {
                    it.startsWith("summary_input_down ")
                }
                val acceptedUp = diagnostics.lineSequence().firstOrNull {
                    it.startsWith("summary_input_up ")
                }
                assertTrue(
                    "Native down-event system provenance was not preserved: $acceptedDown",
                    acceptedDown?.contains("from_system=true") == true,
                )
                assertTrue(
                    "Native release-event system provenance was not preserved: $acceptedUp",
                    acceptedUp?.contains("from_system=true") == true,
                )
            }

            val idleBlackBaselineRestored = waitUntil(scenario) { snapshot ->
                snapshot.available && snapshot.phase == PHASE_SEALED && snapshot.fifoReady
            }
            assertTrue(
                "Renderer did not restore its black FIFO baseline after sealing",
                idleBlackBaselineRestored,
            )

            val secondAttemptPriorState = snapshot(scenario)
            scenario.onActivity { activity ->
                assertTrue("Second software attempt could not request native input readiness",
                    activity.beginSoftwareSmokeForTest())
            }
            assertTrue(
                "Native looper did not acknowledge readiness for delayed input delivery",
                waitForSmokeInputReadiness(scenario),
            )
            assertSnapshotPollingDidNotArm(scenario, secondAttemptPriorState)
            var secondAttemptArmTimestampUptimeNs = 0L
            scenario.onActivity { activity ->
                assertTrue("Second software attempt could not arm after the drain acknowledgement",
                    activity.armSoftwareSmokeAfterReadinessForTest())
                secondAttemptArmTimestampUptimeNs = activity.softwareSmokeArmTimestampUptimeNsForTest()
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
                injectGamepadPress(secondAttemptArmTimestampUptimeNs) { event ->
                    automation.injectInputEvent(event, true)
                })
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

            val thirdAttemptPriorState = snapshot(scenario)
            scenario.onActivity { activity ->
                assertTrue("Third software attempt could not be armed", activity.beginSoftwareSmokeForTest())
            }
            assertTrue("Native looper did not acknowledge readiness for the active recreation case",
                waitForSmokeInputReadiness(scenario))
            assertSnapshotPollingDidNotArm(scenario, thirdAttemptPriorState)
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

    private fun runUnconfirmedStartOnly(
        context: android.content.Context,
        automation: android.app.UiAutomation,
    ) {
        var scenario: ActivityScenario<MainActivity>? = null
        try {
            setImmersiveModeConfirmation(automation, confirmed = false)
            assertEquals(
                "The isolated negative run did not clear immersive confirmation before launch",
                "null",
                shellOutput(automation, "settings get secure $IMMERSIVE_MODE_CONFIRMATION_SETTING"),
            )
            Log.i(SMOKE_TEST_LOG_TAG, "Running local-only unconfirmed-start check.")

            val launched = ActivityScenario.launch<MainActivity>(Intent(context, MainActivity::class.java))
            scenario = launched
            assertTrue("Vulkan FIFO rendering did not become ready for the negative start check", waitUntil(launched) { current ->
                current.available && current.fifoReady && current.successfulVulkanFrameCount > 0L
            })
            assertTrue("Activity window did not receive focus for the negative start check", waitForWindowFocus(launched))

            var startAccepted = true
            launched.onActivity { activity ->
                assertFalse(
                    "Activity accepted immersive confirmation before the unconfirmed start check",
                    activity.softwareSmokeImmersiveConfirmationEstablishedForTest(),
                )
                assertTrue("Activity lost window focus before the unconfirmed start check",
                    activity.softwareSmokeWindowFocusedForTest())
                startAccepted = activity.startSoftwareSmokeForTest()
            }
            assertFalse("Unconfirmed start entered immersive stimulus mode", startAccepted)

            val state = snapshot(launched)
            assertTrue("Native renderer was unavailable during the negative start check", state.available)
            assertEquals("Unconfirmed start created a native attempt", 0L, state.generation)
            assertFalse("Unconfirmed start accepted a button-down event", state.downSeen)
            assertFalse("Unconfirmed start accepted a button-up event", state.upSeen)
            Log.i(SMOKE_TEST_LOG_TAG, "Unconfirmed start was rejected before immersive entry.")
        } finally {
            try {
                scenario?.close()
            } finally {
                setImmersiveModeConfirmation(automation, confirmed = true)
            }
        }

        assertEquals(
            "The isolated negative run did not restore immersive confirmation",
            IMMERSIVE_MODE_CONFIRMATION_CONFIRMED,
            shellOutput(automation, "settings get secure $IMMERSIVE_MODE_CONFIRMATION_SETTING"),
        )
    }

    private fun injectGamepadPress(
        armedAtUptimeNs: Long,
        uptimeMillis: () -> Long = { SystemClock.uptimeMillis() },
        deadlineUptimeMillis: () -> Long = { SystemClock.uptimeMillis() },
        yieldThread: () -> Unit = { Thread.yield() },
        injectInputEvent: (KeyEvent) -> Boolean,
    ): Boolean {
        val boundaryMillis = armedAtUptimeNs / NANOS_PER_MILLISECOND
        assertFalse(
            "The millisecond timestamp at the arm boundary must remain ineligible",
            isGameActivityEventTimeAfterArm(armedAtUptimeNs, boundaryMillis),
        )
        assertTrue(
            "The next millisecond timestamp must follow the arm boundary",
            isGameActivityEventTimeAfterArm(armedAtUptimeNs, boundaryMillis + 1),
        )
        val downTime = awaitGameActivityEventTimeAfterArm(
            armedAtUptimeNs = armedAtUptimeNs,
            uptimeMillis = uptimeMillis,
            deadlineUptimeMillis = deadlineUptimeMillis,
            yieldThread = yieldThread,
        )
        val down = gamepadEvent(downTime, downTime, KeyEvent.ACTION_DOWN)
        android.util.Log.i(
            SMOKE_TEST_LOG_TAG,
            "smoke_input_timing arm_uptime_ns=$armedAtUptimeNs " +
                "down_event_uptime_ns=${downTime * NANOS_PER_MILLISECOND}",
        )
        if (!injectInputEvent(down)) return false

        SystemClock.sleep(150)
        val upTime = SystemClock.uptimeMillis()
        val up = gamepadEvent(downTime, upTime, KeyEvent.ACTION_UP)
        android.util.Log.i(
            SMOKE_TEST_LOG_TAG,
            "smoke_input_release_timing arm_uptime_ns=$armedAtUptimeNs " +
                "up_event_uptime_ns=${upTime * NANOS_PER_MILLISECOND}",
        )
        return injectInputEvent(up)
    }

    /** Waits at most 50 ms for a framework timestamp after the native arm boundary. */
    private fun awaitGameActivityEventTimeAfterArm(
        armedAtUptimeNs: Long,
        uptimeMillis: () -> Long,
        deadlineUptimeMillis: () -> Long,
        yieldThread: () -> Unit,
    ): Long {
        assertTrue("The native smoke arm timestamp is unavailable", armedAtUptimeNs > 0L)
        val deadlineUptimeMs = deadlineUptimeMillis() + KEY_EVENT_TIMESTAMP_READY_TIMEOUT_MS
        while (true) {
            val candidateUptimeMs = uptimeMillis()
            if (isGameActivityEventTimeAfterArm(armedAtUptimeNs, candidateUptimeMs)) {
                val eventTimeUptimeNs = candidateUptimeMs * NANOS_PER_MILLISECOND
                android.util.Log.i(
                    SMOKE_TEST_LOG_TAG,
                    "smoke_input_timestamp_ready arm_uptime_ns=$armedAtUptimeNs " +
                        "event_uptime_ns=$eventTimeUptimeNs",
                )
                return candidateUptimeMs
            }
            if (deadlineUptimeMillis() >= deadlineUptimeMs) {
                throw AssertionError(
                    "No strictly later millisecond input timestamp became available within " +
                        "${KEY_EVENT_TIMESTAMP_READY_TIMEOUT_MS} ms; " +
                        "arm_uptime_ns=$armedAtUptimeNs candidate_uptime_ms=$candidateUptimeMs",
                )
            }
            yieldThread()
        }
    }

    private fun isGameActivityEventTimeAfterArm(armedAtUptimeNs: Long, eventTimeUptimeMs: Long): Boolean =
        eventTimeUptimeMs * NANOS_PER_MILLISECOND > armedAtUptimeNs

    private fun assertDisposableSmokeEmulator(automation: android.app.UiAutomation) {
        assertEquals(
            "Smoke setup requires an Android emulator",
            "1",
            shellOutput(automation, "getprop ro.kernel.qemu"),
        )
        assertEquals(
            "Smoke setup requires API 36",
            "36",
            shellOutput(automation, "getprop ro.build.version.sdk"),
        )
        val avdName = shellOutput(automation, "getprop ro.boot.qemu.avd_name")
        val expectedAbi = when (avdName) {
            LOCAL_API_36_ARM64_AVD -> "arm64-v8a"
            HOSTED_API_36_X86_64_AVD -> "x86_64"
            else -> throw AssertionError("Immersive setup is restricted to the approved smoke AVDs: $avdName")
        }
        assertEquals(
            "Smoke AVD ABI did not match its approved identity",
            expectedAbi,
            shellOutput(automation, "getprop ro.product.cpu.abi"),
        )
    }

    private fun setImmersiveModeConfirmation(
        automation: android.app.UiAutomation,
        confirmed: Boolean,
    ) {
        val command = if (confirmed) {
            "settings put secure $IMMERSIVE_MODE_CONFIRMATION_SETTING $IMMERSIVE_MODE_CONFIRMATION_CONFIRMED"
        } else {
            "settings delete secure $IMMERSIVE_MODE_CONFIRMATION_SETTING"
        }
        shellOutput(automation, command)
        val expected = if (confirmed) IMMERSIVE_MODE_CONFIRMATION_CONFIRMED else "null"
        assertEquals(
            "Immersive confirmation setting did not reach the requested state",
            expected,
            shellOutput(automation, "settings get secure $IMMERSIVE_MODE_CONFIRMATION_SETTING"),
        )
    }

    private fun immersiveModeConfirmationSetting(context: android.content.Context): String? =
        Settings.Secure.getString(context.contentResolver, IMMERSIVE_MODE_CONFIRMATION_SETTING)

    private fun shellOutput(automation: android.app.UiAutomation, command: String): String =
        ParcelFileDescriptor.AutoCloseInputStream(automation.executeShellCommand(command))
            .bufferedReader()
            .use { it.readText().trim() }

    /**
     * Records only WindowManager and InputDispatcher focus fields after the existing focus check fails.
     * Shell timeouts, field filters, and a byte cap bound this failure-only observation.
     */
    private fun logWindowFocusOwnerObservation(
        automation: android.app.UiAutomation,
        targetPackage: String,
    ) {
        val startedAtElapsedRealtimeNs = SystemClock.elapsedRealtimeNanos()
        val fields = runCatching {
            FocusOwnerDiagnosticParser.capture(targetPackage) { command ->
                ParcelFileDescriptor.AutoCloseInputStream(automation.executeShellCommand(command))
            }
        }.getOrElse { FocusOwnerDiagnosticParser.captureUnavailable() }
        val finishedAtElapsedRealtimeNs = SystemClock.elapsedRealtimeNanos()
        Log.w(
            SMOKE_TEST_LOG_TAG,
            "window_focus_owner_observation start_elapsed_realtime_ns=$startedAtElapsedRealtimeNs " +
                "finish_elapsed_realtime_ns=$finishedAtElapsedRealtimeNs fields=$fields",
        )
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
        onActivitySample: ((MainActivity) -> Unit)? = null,
        condition: (NativeAttemptSnapshot) -> Boolean,
    ): Boolean {
        val deadline = SystemClock.uptimeMillis() + WAIT_TIMEOUT_MS
        while (SystemClock.uptimeMillis() < deadline) {
            val current = snapshot(scenario, onActivitySample)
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

    private fun waitForWindowFocus(
        scenario: ActivityScenario<MainActivity>,
        onSample: ((focused: Boolean, lifecycleStage: String) -> Unit)? = null,
    ): Boolean {
        val deadline = SystemClock.uptimeMillis() + WAIT_TIMEOUT_MS
        while (SystemClock.uptimeMillis() < deadline) {
            var focused = false
            var stage = LIFECYCLE_STAGE_UNAVAILABLE
            scenario.onActivity { activity ->
                focused = activity.softwareSmokeWindowFocusedForTest()
                if (onSample != null) stage = activityLifecycleStage(activity)
            }
            onSample?.invoke(focused, stage)
            if (focused) return true
            Thread.sleep(POLL_INTERVAL_MS)
        }
        return false
    }

    private fun activityLifecycleStage(activity: MainActivity): String = try {
        ActivityLifecycleMonitorRegistry.getInstance().getLifecycleStageOf(activity).name
    } catch (_: RuntimeException) {
        LIFECYCLE_STAGE_UNAVAILABLE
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

    private fun assertSnapshotPollingDidNotArm(
        scenario: ActivityScenario<MainActivity>,
        priorState: NativeAttemptSnapshot,
    ) {
        val polledState = snapshot(scenario)
        assertEquals(
            "Snapshot polling armed before explicit arm authorization",
            priorState.generation,
            polledState.generation,
        )
        assertEquals(
            "Snapshot polling changed the native phase before explicit arm authorization",
            priorState.phase,
            polledState.phase,
        )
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

    private fun snapshot(
        scenario: ActivityScenario<MainActivity>,
        onActivitySample: ((MainActivity) -> Unit)? = null,
    ): NativeAttemptSnapshot {
        var value = NativeAttemptSnapshot.fromNativeValues(longArrayOf())
        scenario.onActivity { activity ->
            value = activity.softwareSmokeSnapshotForTest()
            onActivitySample?.invoke(activity)
        }
        return value
    }

    companion object {
        private const val UNCONFIRMED_START_ONLY_ARGUMENT = "unconfirmed_start_only"
        private const val SMOKE_TEST_LOG_TAG = "GameActivitySmokeTest"
        private const val LIFECYCLE_STAGE_UNAVAILABLE = "unavailable"
        private const val IMMERSIVE_MODE_CONFIRMATION_SETTING = "immersive_mode_confirmations"
        private const val IMMERSIVE_MODE_CONFIRMATION_CONFIRMED = "confirmed"
        private const val LOCAL_API_36_ARM64_AVD = "screen-latency-api36-arm64"
        private const val HOSTED_API_36_X86_64_AVD = "screen-latency-api36"
        private const val PHASE_RECONCILING = 3
        private const val PHASE_SEALED = 4
        private const val PHASE_INVALID = 5
        private const val WAIT_TIMEOUT_MS = 10_000L
        private const val POLL_INTERVAL_MS = 25L
        private const val FULLSCREEN_STABLE_MS = 500L
        private const val FULLSCREEN_STABLE_FRAME_COUNT = 20L
        private const val KEY_EVENT_TIMESTAMP_READY_TIMEOUT_MS = 50L
        private const val NANOS_PER_MILLISECOND = 1_000_000L
    }
}
