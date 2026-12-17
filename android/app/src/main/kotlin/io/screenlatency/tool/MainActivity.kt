package io.screenlatency.tool

import android.app.AlertDialog
import android.os.Handler
import android.os.Looper
import android.os.Bundle
import android.os.SystemClock
import android.provider.Settings
import android.util.TypedValue
import android.view.InputEvent
import android.view.KeyEvent
import android.view.MotionEvent
import android.view.View
import android.view.ViewGroup
import android.view.WindowInsets
import android.view.WindowManager
import android.widget.Button
import android.widget.LinearLayout
import android.widget.ScrollView
import android.widget.TextView
import java.util.concurrent.atomic.AtomicLong
import com.google.androidgamesdk.GameActivity
import io.screenlatency.tool.usb.AndroidUsbVendorProbe
import io.screenlatency.tool.usb.EngineeringInfo
import io.screenlatency.tool.usb.EngineeringPulseListener
import io.screenlatency.tool.usb.GamepadEventResult
import io.screenlatency.tool.usb.GamepadIdentityGuard
import io.screenlatency.tool.usb.NativeStimulusPreflight
import io.screenlatency.tool.usb.PulseRunResult
import io.screenlatency.tool.usb.PulseUpdate
import io.screenlatency.tool.usb.ProbeConnectResult
import io.screenlatency.tool.usb.ProbeDiscovery
import io.screenlatency.tool.usb.UsbCandidate

private const val SAVED_NATIVE_DIAGNOSTICS = "native_diagnostics"
private const val SAVED_NATIVE_ATTEMPT_SUMMARY = "native_attempt_summary"
private const val MAX_SAVED_NATIVE_DIAGNOSTICS_CHARS = 16_384
private const val NATIVE_INPUT_READINESS_TIMEOUT_MS = 2_000L
private const val IMMERSIVE_MODE_CONFIRMATION_SETTING = "immersive_mode_confirmations"
private const val IMMERSIVE_MODE_CONFIRMATION_CONFIRMED = "confirmed"
private val PROCESS_OPERATION_GENERATION = AtomicLong()

private fun nextOperationGeneration(restoredAttemptSummary: String = ""): Long {
    while (true) {
        val previous = PROCESS_OPERATION_GENERATION.get()
        val next = nextNativeOperationGeneration(
            lastIssuedGeneration = previous,
            restoredAttemptSummary = restoredAttemptSummary,
            uptimeNanos = System.nanoTime(),
        )
        if (PROCESS_OPERATION_GENERATION.compareAndSet(previous, next)) return next
    }
}

/** Hosts the manual USB discovery, pulse, and diagnostic screen. */
class MainActivity : GameActivity() {
    private lateinit var probe: AndroidUsbVendorProbe
    private lateinit var connectionStatus: TextView
    private lateinit var pulseStatus: TextView
    private lateinit var engineeringInfo: TextView
    private lateinit var gamepadStatus: TextView
    private lateinit var connectButton: Button
    private lateinit var pulseButton: Button
    private lateinit var stimulusButton: Button
    private lateinit var requestIdRecoveryButton: Button
    private lateinit var cancelButton: Button
    private lateinit var diagnosticOverlay: ScrollView

    private val mainHandler = Handler(Looper.getMainLooper())

    private var connected = false
    private var connectionPending = false
    private var pulseRunning = false
    private var pulseAllowed = true
    @Volatile private var operationGeneration = nextOperationGeneration()
    @Volatile private var probeClosed = false
    @Volatile private var nativeInputMode = false
    private var nativeInputDrainRequested = false
    private var softwareSmokeMode = false
    private var softwareSmokeReadinessRequested = false
    private var softwareSmokeAttemptArmed = false
    private var softwareSmokeArmTimestampUptimeNs = 0L
    private var softwareSmokeReadinessObservedGeneration = 0L
    private var softwareSmokeBlackFlagObservedGeneration = 0L
    private var softwareSmokeImmersiveConfirmationDeniedForTest = false
    private var originalSystemUiVisibility = 0
    private var restoredNativeDiagnostics = ""
    private var restoredNativeAttemptSummary = ""

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        restoredNativeDiagnostics = savedInstanceState
            ?.getString(SAVED_NATIVE_DIAGNOSTICS)
            .orEmpty()
        restoredNativeAttemptSummary = savedInstanceState
            ?.getString(SAVED_NATIVE_ATTEMPT_SUMMARY)
            .orEmpty()
        operationGeneration = nextOperationGeneration(restoredNativeAttemptSummary)
        probe = AndroidUsbVendorProbe(applicationContext)
        originalSystemUiVisibility = window.decorView.systemUiVisibility
        diagnosticOverlay = createContent()
        addContentView(
            diagnosticOverlay,
            ViewGroup.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.MATCH_PARENT,
            ),
        )
        updateControls()
    }

    override fun dispatchKeyEvent(event: KeyEvent): Boolean {
        if (nativeInputMode && event.keyCode == KeyEvent.KEYCODE_BACK &&
            event.action == KeyEvent.ACTION_DOWN
        ) {
            cancelAndDisconnect()
            return true
        }
        if (isGamepadEvent(event)) {
            if (nativeInputMode) {
                observeGamepadEvent(event)
                return when (event.action) {
                    KeyEvent.ACTION_DOWN -> super.onKeyDown(event.keyCode, event)
                    KeyEvent.ACTION_UP -> super.onKeyUp(event.keyCode, event)
                    else -> super.dispatchKeyEvent(event)
                }
            }
            observeGamepadEvent(event)
            return true
        }
        return super.dispatchKeyEvent(event)
    }

    override fun dispatchGenericMotionEvent(event: MotionEvent): Boolean {
        if (isGamepadEvent(event)) {
            if (nativeInputMode) return super.dispatchGenericMotionEvent(event)
            observeGamepadEvent(event)
            return true
        }
        return super.dispatchGenericMotionEvent(event)
    }

    override fun onDestroy() {
        val destroyedGeneration = operationGeneration
        operationGeneration = nextOperationGeneration()
        probeClosed = true
        if (::probe.isInitialized) {
            NativeStimulusBridge.invalidateAttemptForGeneration(destroyedGeneration)
            if (softwareSmokeMode) NativeStimulusBridge.setSoftwareSmokeMode(false)
        }
        probe.close()
        super.onDestroy()
    }

    override fun onPause() {
        if (nativeInputMode && !softwareSmokeMode) cancelAndDisconnect()
        super.onPause()
    }

    override fun onSaveInstanceState(outState: Bundle) {
        if (::probe.isInitialized && (pulseRunning || softwareSmokeMode)) {
            NativeStimulusBridge.invalidateAttemptForGeneration(operationGeneration)
            val matcherResult = probe.finishNativeStimulusAttempt(operationGeneration)
            if (matcherResult != null) {
                restoredNativeDiagnostics = "$restoredNativeDiagnostics\nandroid_matcher_result=$matcherResult"
            }
        }
        val currentDiagnostics = if (::probe.isInitialized) {
            NativeStimulusBridge.attemptDiagnostics()
        } else "native_runtime=unavailable"
        val currentAttemptSummary = if (::probe.isInitialized) {
            NativeStimulusBridge.attemptSummary()
        } else ""
        restoredNativeAttemptSummary = mergeNativeAttemptSummaries(
            restoredNativeAttemptSummary,
            currentAttemptSummary,
        )
        val matcherDiagnostics = if (::gamepadStatus.isInitialized) {
            "android_gamepad_diagnostic=${gamepadStatus.text}"
        } else ""
        restoredNativeDiagnostics = listOf(restoredNativeDiagnostics, currentDiagnostics, matcherDiagnostics)
            .filter { it.isNotBlank() }
            .joinToString("\n")
            .takeLast(MAX_SAVED_NATIVE_DIAGNOSTICS_CHARS)
        outState.putString(SAVED_NATIVE_DIAGNOSTICS, restoredNativeDiagnostics)
        outState.putString(SAVED_NATIVE_ATTEMPT_SUMMARY, restoredNativeAttemptSummary)
        super.onSaveInstanceState(outState)
    }

    private fun createContent(): ScrollView {
        val content = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            setPadding(dp(20), dp(20), dp(20), dp(24))
        }
        content.addView(label("Screen Latency USB Probe", 22f, bold = true))
        content.addView(label("Issue 4 engineering smoke test", 16f, bold = true, top = 8))
        content.addView(
            label(
                "Manual diagnostic only. A pulse sends the fixture test input. Do not use a physical fixture until the owner has released the documented current-limit, protected-supply, wiring, and VUSB isolation gates. Android input events and firmware completion ticks do not qualify bus-accurate T0.",
                14f,
                top = 12,
            ),
        )

        connectionStatus = label("No USB fixture selected.", 15f, bold = true, top = 20)
        content.addView(connectionStatus)

        connectButton = button("Find and connect one fixture") {
            discoverAndConnect()
        }
        content.addView(connectButton, buttonLayout(top = 12))

        pulseButton = button("Run 10 ms engineering pulse") {
            runPulse()
        }
        content.addView(pulseButton, buttonLayout(top = 8))

        stimulusButton = button("Run 250 ms Vulkan stimulus") {
            runNativeStimulus()
        }
        content.addView(stimulusButton, buttonLayout(top = 8))
        content.addView(
            label(
                "This software path presents a fullscreen SDR black/white stimulus. It does not measure display response or replace physical qualification.",
                13f,
                top = 4,
            ),
        )

        cancelButton = button("Cancel / disconnect") {
            cancelAndDisconnect()
        }
        content.addView(cancelButton, buttonLayout(top = 8))

        requestIdRecoveryButton = button("Initialize IDs after full firmware restart") {
            confirmManualRequestIdRecovery()
        }
        content.addView(requestIdRecoveryButton, buttonLayout(top = 8))
        content.addView(
            label(
                "Manual recovery requires separate owner authorization, Stage-B electrical safety release, and a complete firmware restart that clears the fixture replay cache or a full power cycle. USB reset, detach, and re-enumeration alone do not qualify.",
                13f,
                top = 4,
            ),
        )

        pulseStatus = label("Pulse: idle", 15f, bold = true, top = 20)
        content.addView(pulseStatus)
        engineeringInfo = label("ENGINEERING_INFO: not polled yet", 14f, top = 8)
        content.addView(engineeringInfo)
        gamepadStatus = label("Android gamepad event: none observed", 14f, top = 8)
        content.addView(gamepadStatus)

        return ScrollView(this).apply {
            isFillViewport = true
            isFocusable = false
            isFocusableInTouchMode = false
            addView(
                content,
                ViewGroup.LayoutParams(
                    ViewGroup.LayoutParams.MATCH_PARENT,
                    ViewGroup.LayoutParams.WRAP_CONTENT,
                ),
            )
        }
    }

    private fun discoverAndConnect() {
        val generation = nextOperationGeneration().also { operationGeneration = it }
        connectionPending = true
        pulseAllowed = true
        connectionStatus.text = "Checking connected USB devices…"
        updateControls()

        when (val discovery = probe.discover()) {
            is ProbeDiscovery.Ready -> requestPermission(discovery.candidate, generation)
            ProbeDiscovery.NoDevice -> finishDiscovery("No matching USB device is connected.")
            ProbeDiscovery.Ambiguous -> finishDiscovery(
                "More than one matching USB device is connected. Disconnect extras before retrying.",
            )
            ProbeDiscovery.Busy -> finishDiscovery("The USB probe is busy. Cancel the current operation and retry.")
            ProbeDiscovery.Closed -> finishDiscovery("The USB probe is closed. Restart the app to continue.")
            is ProbeDiscovery.Rejected -> finishDiscovery("USB device rejected: ${discovery.reason}")
        }
    }

    private fun requestPermission(candidate: UsbCandidate, generation: Long) {
        connectionStatus.text = "Requesting Android USB permission and validating descriptors…"
        probe.requestPermission(candidate, permissionResult@{ result ->
            if (generation != operationGeneration || probeClosed) return@permissionResult
            connectionPending = false
            when (result) {
                is ProbeConnectResult.Connected -> {
                    connected = true
                    pulseAllowed = true
                    connectionStatus.text =
                        "USB session opened after descriptor validation. VID/PID is a candidate filter; it does not prove physical identity."
                }
                ProbeConnectResult.PermissionDenied -> {
                    connected = false
                    connectionStatus.text = "Android USB permission was denied."
                }
                ProbeConnectResult.Stale -> {
                    connected = false
                    connectionStatus.text = "USB enumeration changed. The selected device identity was discarded; discover again."
                }
                is ProbeConnectResult.Rejected -> {
                    connected = false
                    connectionStatus.text = "USB connection rejected: ${result.reason}"
                }
            }
            updateControls()
        })
    }

    private fun finishDiscovery(message: String) {
        connectionPending = false
        connected = false
        connectionStatus.text = message
        updateControls()
    }

    private fun runPulse() {
        if (!connected || !pulseAllowed || pulseRunning) return
        val generation = nextOperationGeneration().also { operationGeneration = it }
        pulseRunning = true
        pulseStatus.text = "Pulse: starting 10 ms request…"
        engineeringInfo.text = "ENGINEERING_INFO: waiting for the first lifecycle snapshot"
        updateControls()

        probe.runEngineeringPulse(10, object : EngineeringPulseListener {
            override fun onProgress(update: PulseUpdate, information: EngineeringInfo?) {
                if (!isCurrent(generation)) return
                pulseStatus.text = "Pulse: $update"
                if (information != null) showEngineeringInfo(information)
            }

            override fun onSequenceAccepted(sequence: Long) {
                if (!isCurrent(generation)) return
                pulseStatus.text = "Pulse sequence $sequence accepted; waiting for measured press completion."
            }

            override fun onGamepadEventDiagnostics(result: GamepadEventResult) {
                if (!isCurrent(generation)) return
                showGamepadResult(result)
            }

            override fun onFinished(result: Result<PulseRunResult>) {
                if (!isCurrent(generation)) return
                pulseRunning = false
                connected = false
                pulseAllowed = false
                connectionStatus.text = "USB session ended after this pulse. Discover again before another pulse."
                val terminal = result.getOrNull()
                if (terminal == null) {
                    val failure = result.exceptionOrNull()
                    pulseStatus.text = "USB pulse failed: ${failure?.message ?: failure?.javaClass?.simpleName}"
                    updateControls()
                    return
                }
                pulseStatus.text = "Pulse result: $terminal"
                updateControls()
            }
        })
    }

    private fun runNativeStimulus() {
        if (!connected || !pulseAllowed || pulseRunning || nativeInputMode) return
        val generation = nextOperationGeneration().also { operationGeneration = it }
        pulseRunning = true
        nativeInputMode = true
        nativeInputDrainRequested = false
        pulseStatus.text = "Native stimulus: preparing the continuous Vulkan surface…"
        updateControls()
        enterStimulusPresentationMode()

        probe.runNativeStimulusPulse(
            durationMs = DEFAULT_NATIVE_STIMULUS_MS,
            attemptGeneration = generation,
            armNativeAttempt = { preflight: NativeStimulusPreflight ->
                if (!isCurrent(generation) || !nativeInputMode) {
                    throw IllegalStateException("The native stimulus generation was cancelled before E002")
                }
                if (!NativeStimulusBridge.requestInputReadinessAndWait(
                        generation,
                        NATIVE_INPUT_READINESS_TIMEOUT_MS,
                    )
                ) {
                    throw IllegalStateException("Native GameActivity input was not drained before E002")
                }
                if (!isCurrent(generation) || !nativeInputMode) return@runNativeStimulusPulse false
                NativeStimulusBridge.armAttempt(
                    generation,
                    System.nanoTime(),
                    preflight.fixtureLifecycleGeneration,
                    preflight.usbSessionGeneration,
                )
            },
            onSequenceAcceptedImmediately = { sequence ->
                if (!isCurrent(generation) ||
                    !NativeStimulusBridge.acknowledgeSequence(generation, sequence)
                ) {
                    throw IllegalStateException("The native stimulus rejected the fixture sequence")
                }
            },
            onFixtureLifecycleInvalidated = { boundGeneration ->
                NativeStimulusBridge.invalidateAttemptForGeneration(boundGeneration)
            },
            listener = object : EngineeringPulseListener {
                override fun onProgress(update: PulseUpdate, information: EngineeringInfo?) {
                    if (!isCurrent(generation)) return
                    pulseStatus.text = "Native stimulus USB lifecycle: $update"
                    if (information != null) showEngineeringInfo(information)
                }

                override fun onSequenceAccepted(sequence: Long) {
                    if (isCurrent(generation)) {
                        pulseStatus.text = "Native stimulus sequence $sequence accepted"
                    }
                }

                override fun onGamepadEventDiagnostics(result: GamepadEventResult) {
                    if (isCurrent(generation)) showGamepadResult(result)
                }

                override fun onFinished(result: Result<PulseRunResult>) {
                    if (!isCurrent(generation)) return
                    val terminal = result.getOrNull()
                    if (terminal == PulseRunResult.Completed) {
                        if (!NativeStimulusBridge.finishUsbAttempt(
                                generation,
                                true,
                                SystemClock.uptimeMillis(),
                            )
                        ) {
                            finishNativeStimulus(success = false, detail = "USB completion belonged to a stale native generation")
                            return
                        }
                        awaitNativeReconciliation(
                            generation = generation,
                            deadlineUptimeMs = SystemClock.uptimeMillis() + NATIVE_RECONCILIATION_UI_TIMEOUT_MS,
                        )
                    } else {
                        NativeStimulusBridge.finishUsbAttempt(generation, false, SystemClock.uptimeMillis())
                        val failure = result.exceptionOrNull()?.let {
                            it.message ?: it.javaClass.simpleName
                        } ?: "fixture pulse did not complete: $terminal"
                        finishNativeStimulus(success = false, detail = failure)
                    }
                }
            },
        )
    }

    private fun awaitNativeReconciliation(generation: Long, deadlineUptimeMs: Long) {
        if (!isCurrent(generation)) return
        val snapshot = NativeStimulusBridge.attemptSnapshot()
        val phase = snapshot.takeIf { it.available }?.phase
        if (phase != PHASE_INVALID && phase != PHASE_SEALED &&
            snapshot.readyForInputDrain &&
            !nativeInputDrainRequested
        ) {
            // Stop routing further gamepad events through GameActivity on the UI
            // thread, then let its native looper validate everything already queued.
            nativeInputMode = false
            nativeInputDrainRequested = true
            if (!NativeStimulusBridge.requestInputDrain(generation)) {
                NativeStimulusBridge.invalidateAttemptForGeneration(generation)
                finishNativeStimulus(success = false, detail = "Native input queue could not be drained")
                return
            }
        }
        when (phase) {
            PHASE_SEALED -> finishNativeStimulus(
                success = true,
                detail = "Fixture sequence completed with native white and later black FIFO presents",
            )
            PHASE_INVALID -> finishNativeStimulus(
                success = false,
                detail = "Native attempt invalidated (reason ${snapshot.failure})",
            )
            else -> if (SystemClock.uptimeMillis() >= deadlineUptimeMs) {
                NativeStimulusBridge.invalidateAttemptForGeneration(generation)
                finishNativeStimulus(success = false, detail = "Native reconciliation did not seal in time")
            } else {
                mainHandler.postDelayed(
                    { awaitNativeReconciliation(generation, deadlineUptimeMs) },
                    NATIVE_STATUS_POLL_INTERVAL_MS,
                )
            }
        }
    }

    private fun finishNativeStimulus(success: Boolean, detail: String) {
        probe.finishNativeStimulusAttempt(operationGeneration)?.let(::showGamepadResult)
        nativeInputMode = false
        pulseRunning = false
        connected = false
        pulseAllowed = false
        diagnosticOverlay.visibility = View.VISIBLE
        window.decorView.systemUiVisibility = originalSystemUiVisibility
        connectionStatus.text = "USB session ended. Discover again before another pulse."
        val resultText = if (success) "Native stimulus software check passed: $detail" else "Native stimulus invalid: $detail"
        pulseStatus.text = "$resultText\n${displayModeDiagnostic()}\n${softwareSmokeDiagnosticsForTest()}"
        updateControls()
    }

    private fun enterStimulusPresentationMode() {
        diagnosticOverlay.visibility = View.GONE
        window.decorView.systemUiVisibility = (
            View.SYSTEM_UI_FLAG_FULLSCREEN or
                View.SYSTEM_UI_FLAG_HIDE_NAVIGATION or
                View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY or
                View.SYSTEM_UI_FLAG_LAYOUT_STABLE or
                View.SYSTEM_UI_FLAG_LAYOUT_FULLSCREEN or
                View.SYSTEM_UI_FLAG_LAYOUT_HIDE_NAVIGATION
            )
    }

    private fun leaveStimulusPresentationMode() {
        diagnosticOverlay.visibility = View.VISIBLE
        window.decorView.systemUiVisibility = originalSystemUiVisibility
    }

    /** Called by the native GameActivity loop to revalidate the live fixture association. */
    fun associateNativeGamepadEvent(deviceId: Int, source: Int, fromSystem: Boolean): Boolean =
        !probeClosed && ::probe.isInitialized &&
            probe.associateNativeGamepadEvent(deviceId, source, fromSystem)

    /** Releases the generation-specific waiter without taking the USB coordinator lock. */
    fun onNativeInputReadinessAcknowledged(generation: Long) {
        NativeStimulusBridge.onNativeInputReadinessAcknowledged(generation)
    }

    fun softwareSmokeWindowFocusedForTest(): Boolean =
        BuildConfig.SOFTWARE_SMOKE_ENABLED && window.decorView.hasWindowFocus()

    fun startSoftwareSmokeForTest(): Boolean {
        if (!BuildConfig.SOFTWARE_SMOKE_ENABLED || softwareSmokeMode ||
            !window.decorView.hasWindowFocus() || !softwareSmokeImmersiveConfirmationEstablishedForTest()
        ) return false
        softwareSmokeMode = true
        nativeInputMode = true
        nativeInputDrainRequested = false
        NativeStimulusBridge.setSoftwareSmokeMode(true)
        enterStimulusPresentationMode()
        return true
    }

    fun recreateNativeSurfaceForTest(): Boolean =
        softwareSmokeMode && BuildConfig.SOFTWARE_SMOKE_ENABLED &&
            NativeStimulusBridge.requestSurfaceRecreationForTest()

    /** Starts an isolated software-only attempt for the API 36 framework input smoke test. */
    fun beginSoftwareSmokeForTest(): Boolean {
        if (!softwareSmokeMode || !BuildConfig.SOFTWARE_SMOKE_ENABLED ||
            !softwareSmokeImmersiveConfirmationEstablishedForTest()
        ) return false
        nativeInputMode = true
        nativeInputDrainRequested = false
        val generation = nextOperationGeneration().also { operationGeneration = it }
        pulseRunning = true
        softwareSmokeAttemptArmed = false
        softwareSmokeArmTimestampUptimeNs = 0L
        softwareSmokeReadinessRequested = NativeStimulusBridge.requestInputReadiness(generation)
        if (!softwareSmokeReadinessRequested) {
            pulseRunning = false
            nativeInputMode = false
        }
        return softwareSmokeReadinessRequested
    }

    fun softwareSmokeInputReadinessAcknowledgedForTest(): Boolean =
        softwareSmokeReadinessRequested &&
            NativeStimulusBridge.inputReadinessAcknowledged(operationGeneration)

    /** Reads the confirmation value established by the disposable-emulator smoke setup. */
    fun softwareSmokeImmersiveConfirmationEstablishedForTest(): Boolean =
        BuildConfig.SOFTWARE_SMOKE_ENABLED &&
            !softwareSmokeImmersiveConfirmationDeniedForTest &&
            Settings.Secure.getString(contentResolver, IMMERSIVE_MODE_CONFIRMATION_SETTING) ==
            IMMERSIVE_MODE_CONFIRMATION_CONFIRMED

    /** Forces the smoke-only confirmation gate to reject an attempt in deterministic tests. */
    fun setSoftwareSmokeImmersiveConfirmationDeniedForTest(denied: Boolean) {
        if (BuildConfig.SOFTWARE_SMOKE_ENABLED) {
            softwareSmokeImmersiveConfirmationDeniedForTest = denied
        }
    }

    /** Arms only after native input drain and a confirmed, focused fullscreen window. */
    fun armSoftwareSmokeAfterReadinessForTest(): Boolean {
        if (!softwareSmokeInputReadinessAcknowledgedForTest() || softwareSmokeAttemptArmed ||
            !softwareSmokeImmersiveConfirmationEstablishedForTest() ||
            !softwareSmokeFullscreenReadyForTest()
        ) return false
        val armedAtUptimeNs = System.nanoTime()
        softwareSmokeAttemptArmed = NativeStimulusBridge.beginSoftwareSmoke(
            operationGeneration,
            armedAtUptimeNs,
        )
        softwareSmokeArmTimestampUptimeNs = if (softwareSmokeAttemptArmed) armedAtUptimeNs else 0L
        return softwareSmokeAttemptArmed
    }

    /** Returns the exact monotonic timestamp accepted by native for this smoke attempt. */
    fun softwareSmokeArmTimestampUptimeNsForTest(): Long =
        if (BuildConfig.SOFTWARE_SMOKE_ENABLED && softwareSmokeAttemptArmed) {
            softwareSmokeArmTimestampUptimeNs
        } else {
            0L
        }

    fun acknowledgeSoftwareSmokeForTest(): Boolean =
        softwareSmokeMode && BuildConfig.SOFTWARE_SMOKE_ENABLED &&
            NativeStimulusBridge.acknowledgeSoftwareSmokeForTest()

    fun softwareSmokeFullscreenReadyForTest(): Boolean {
        if (!softwareSmokeMode || !BuildConfig.SOFTWARE_SMOKE_ENABLED) return false
        val insets = window.decorView.rootWindowInsets ?: return false
        return window.decorView.hasWindowFocus() &&
            !insets.isVisible(WindowInsets.Type.systemBars())
    }

    fun softwareSmokeFullscreenDiagnosticsForTest(): String {
        val insets = window.decorView.rootWindowInsets
        return "focused=${window.decorView.hasWindowFocus()} " +
            "system_ui_visibility=0x${window.decorView.systemUiVisibility.toString(16)} " +
            "system_bars_visible=${insets?.isVisible(WindowInsets.Type.systemBars())} " +
            "status_bar_visible=${insets?.isVisible(WindowInsets.Type.statusBars())} " +
            "navigation_bar_visible=${insets?.isVisible(WindowInsets.Type.navigationBars())} " +
            "decor=${window.decorView.width}x${window.decorView.height}"
    }

    fun softwareSmokeSnapshotForTest(): NativeAttemptSnapshot {
        val snapshot = NativeStimulusBridge.attemptSnapshot()
        if (BuildConfig.SOFTWARE_SMOKE_ENABLED && snapshot.available &&
            snapshot.generation > 0L
        ) {
            if (snapshot.readyForInputDrain &&
                softwareSmokeReadinessObservedGeneration != snapshot.generation
            ) {
                NativeStimulusBridge.recordSoftwareSmokeObservation(
                    snapshot.generation,
                    NativeStimulusBridge.SOFTWARE_SMOKE_TRACE_INPUT_DRAIN_READY_OBSERVED,
                    System.nanoTime(),
                )
                softwareSmokeReadinessObservedGeneration = snapshot.generation
            }
            if (snapshot.blackPresentedAfterWhite &&
                softwareSmokeBlackFlagObservedGeneration != snapshot.generation
            ) {
                NativeStimulusBridge.recordSoftwareSmokeObservation(
                    snapshot.generation,
                    NativeStimulusBridge.SOFTWARE_SMOKE_TRACE_BLACK_FRAME_FLAG_OBSERVED,
                    System.nanoTime(),
                )
                softwareSmokeBlackFlagObservedGeneration = snapshot.generation
            }
        }
        if (!nativeInputDrainRequested &&
            snapshot.available && snapshot.readyForInputDrain
        ) {
            nativeInputMode = false
            nativeInputDrainRequested = true
            if (!NativeStimulusBridge.requestInputDrain(operationGeneration)) {
                NativeStimulusBridge.invalidateAttemptForGeneration(operationGeneration)
            }
        }
        return snapshot
    }

    fun softwareSmokeDiagnosticsForTest(): String =
        listOf(
            restoredNativeDiagnostics,
            restoredNativeAttemptSummary,
            if (BuildConfig.SOFTWARE_SMOKE_ENABLED) {
                "smoke_arm_timestamp_uptime_ns=$softwareSmokeArmTimestampUptimeNs"
            } else {
                ""
            },
            displayModeDiagnostic(),
            NativeStimulusBridge.attemptDiagnostics(),
        ).filter { it.isNotBlank() }.joinToString("\n")

    fun finishSoftwareSmokeForTest(): Boolean = softwareSmokeMode && BuildConfig.SOFTWARE_SMOKE_ENABLED &&
        NativeStimulusBridge.finishUsbAttempt(
            operationGeneration,
            true,
            SystemClock.uptimeMillis(),
        )

    @Suppress("DEPRECATION")
    private fun displayModeDiagnostic(): String {
        val mode = windowManager.defaultDisplay.mode
        return "android_display_mode=${mode.modeId},${mode.physicalWidth}x${mode.physicalHeight}@${mode.refreshRate}Hz"
    }

    private fun confirmManualRequestIdRecovery() {
        if (!connected || connectionPending || pulseRunning || probeClosed) return
        AlertDialog.Builder(this)
            .setTitle("Confirm complete fixture restart")
            .setMessage(
                "Continue only if you have separate owner authorization and Stage-B electrical safety release, and have completed a full firmware restart that clears this fixture's replay cache or a full power cycle. A USB reset, detach, or re-enumeration alone does not prove this reset. This initializes only missing or corrupt request-ID state to ID 1; any valid stored counter is preserved. No USB command will be sent.",
            )
            .setNegativeButton("Cancel", null)
            .setPositiveButton("I confirm all prerequisites") { _, _ ->
                if (!connected || connectionPending || pulseRunning || probeClosed) return@setPositiveButton
                val ready = probe.initializeMissingRequestIdsAfterOwnerConfirmedFirmwareRestart()
                connectionStatus.text = if (ready) {
                    "Request-ID state is ready for the validated fixture. No USB command was sent."
                } else {
                    "Request-ID initialization failed or no validated fixture is connected. No USB command was sent."
                }
                updateControls()
            }
            .show()
    }

    private fun cancelAndDisconnect() {
        val cancelledGeneration = operationGeneration
        operationGeneration = nextOperationGeneration()
        if (nativeInputMode) NativeStimulusBridge.invalidateAttemptForGeneration(cancelledGeneration)
        nativeInputMode = false
        leaveStimulusPresentationMode()
        probe.cancel()
        connected = false
        connectionPending = false
        pulseRunning = false
        pulseAllowed = false
        connectionStatus.text = "USB session cancelled and disconnected. Discover again before another pulse."
        pulseStatus.text = "Pulse: cancelled or idle"
        engineeringInfo.text = "ENGINEERING_INFO: session ended"
        updateControls()
    }

    private fun isGamepadEvent(event: InputEvent): Boolean =
    GamepadIdentityGuard.isGamepadEventSource(event.source)

    private fun observeGamepadEvent(event: InputEvent) {
        if (!probeClosed) showGamepadResult(probe.observeGamepadEvent(event))
    }

    private fun showEngineeringInfo(info: EngineeringInfo) {
    val serial = info.serialNumber.toULong().toString(16).uppercase().padStart(16, '0')
        val tick = if (info.completionTickValid) {
        "${info.completionTick} DWT cycles at ${info.completionCounterFrequencyHz} Hz (diagnostic only)"
        } else {
            "invalid"
        }
        engineeringInfo.text = buildString {
        append("ENGINEERING_INFO: protocol ${info.protocolMajor}.${info.protocolMinor}, ")
        append("firmware ${info.firmwareMajor}.${info.firmwareMinor}, ")
        append("speed ${info.usbSpeed}, serial $serial, ")
        append("sequence ${info.sequence}, state ${info.state}, ")
            append("session ${info.usbSessionGeneration}, transfer ${info.transferGeneration}, ")
            append("Full-Speed verified ${info.fullSpeedVerified}, USB session valid ${info.usbSessionValid}, ")
            append("tick $tick, fault ${info.fault}, recovery required ${info.recoveryRequired}")
        }
    }

    private fun showGamepadResult(result: GamepadEventResult) {
        gamepadStatus.text = when (result) {
            GamepadEventResult.Pending -> "Android gamepad event: pending; diagnostic only"
            is GamepadEventResult.Ignored -> "Android gamepad event ignored: ${result.issue}"
            is GamepadEventResult.PressAccepted ->
                "Android gamepad press associated with device ${result.deviceId}, sequence ${result.sequence}; diagnostic only"
            is GamepadEventResult.ReleaseAccepted ->
                "Android gamepad release associated with device ${result.deviceId}, sequence ${result.sequence}; diagnostic only"
            is GamepadEventResult.Complete ->
                "Android gamepad pair associated with device ${result.deviceId}, sequence ${result.sequence}; diagnostic only"
            is GamepadEventResult.Rejected ->
                "Android gamepad event rejected for sequence ${result.sequence}: ${result.issue}"
        }
    }

    private fun isCurrent(generation: Long): Boolean =
        generation == operationGeneration && !probeClosed

    private fun updateControls() {
        connectButton.isEnabled = !connectionPending && !connected && !pulseRunning && !probeClosed
        pulseButton.isEnabled = connected && pulseAllowed && !connectionPending && !pulseRunning && !probeClosed
        stimulusButton.isEnabled = connected && pulseAllowed && !connectionPending && !pulseRunning && !probeClosed
        requestIdRecoveryButton.isEnabled = connected && !connectionPending && !pulseRunning && !probeClosed
        cancelButton.isEnabled = (connectionPending || connected || pulseRunning) && !probeClosed
    }

    private fun label(text: String, sizeSp: Float, bold: Boolean = false, top: Int = 0) =
        TextView(this).apply {
            this.text = text
            setTextSize(TypedValue.COMPLEX_UNIT_SP, sizeSp)
            if (bold) setTypeface(typeface, android.graphics.Typeface.BOLD)
            if (top > 0) setPadding(0, dp(top), 0, 0)
        }

    private fun button(text: String, action: () -> Unit) = Button(this).apply {
        this.text = text
        setOnClickListener { action() }
    }

    private fun buttonLayout(top: Int) = LinearLayout.LayoutParams(
        ViewGroup.LayoutParams.MATCH_PARENT,
        ViewGroup.LayoutParams.WRAP_CONTENT,
    ).apply {
        topMargin = dp(top)
    }

    private fun dp(value: Int): Int =
        (value * resources.displayMetrics.density + 0.5f).toInt()

    companion object {
        init {
            System.loadLibrary("screen_latency")
        }

        private const val DEFAULT_NATIVE_STIMULUS_MS = 250
        private const val NATIVE_RECONCILIATION_UI_TIMEOUT_MS = 500L
        private const val NATIVE_STATUS_POLL_INTERVAL_MS = 16L
        private const val PHASE_SEALED = 4
        private const val PHASE_INVALID = 5
    }
}
