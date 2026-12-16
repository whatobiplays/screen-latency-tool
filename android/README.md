# Android probe and stimulus

The Android app combines the USB vendor-interface probe with a native fullscreen stimulus. It targets Android 11 and later. The existing `MainActivity` remains the entry point and USB diagnostic owner; it now derives from GameActivity and hosts the native renderer. The probe keeps HID interface 0 available to Android and claims only vendor interface 1.

The app module uses AGP's built-in Kotlin support and does not apply `org.jetbrains.kotlin.android`. The independent `:probe` JVM module uses the pinned Kotlin/JVM plugin for protocol, descriptor, session, and identity rules. Its unit tests run without an Android device or emulator. The C++ stimulus state has no renderer dependency and has deterministic host tests.

## Pinned toolchain

The wrapper uses Gradle 9.7.1 and verifies its binary distribution against the SHA-256 in Gradle's [release checksum list](https://gradle.org/release-checksums/). The app uses AGP 9.5.1, JDK 21, and Android SDK 36. The feasibility candidate pins these versions.

The app pins NDK 28.2.13676358, CMake 3.22.1, GameActivity 4.4.2, and AppCompat 1.8.0. GameActivity extends `AppCompatActivity`, and the 4.4.2 artifact does not declare AppCompat as a transitive dependency. The app builds arm64-v8a and x86_64. The project keeps the existing Gradle, AGP, Kotlin, JDK, and SDK pins.

The native target links GameActivity's Prefab static library. The linker retains `Java_com_google_androidgamesdk_GameActivity_initializeNativeCode`, as required by Android's [GameActivity migration guide](https://developer.android.com/games/agdk/game-activity/migrate-native-activity#work_around_the_unsatisfiedlinkerror_issue). Without that symbol, the APK builds but GameActivity fails when the Activity starts.

## Compatibility caveat

Kotlin's published compatibility table lists Kotlin Gradle Plugin 2.4.20–2.4.21 as fully supported through Gradle 9.7.0 and AGP 9.3.1. The `:probe` JVM module uses Kotlin/JVM 2.4.21 with Gradle 9.7.1, one patch above the documented Gradle maximum. The Android app uses AGP 9.5.1's built-in Kotlin support and does not apply that plugin. Gradle 9.7.1 meets AGP 9.5's documented minimum of 9.6.0.

A successful local build or unit-test run shows only that the pinned configuration worked on this machine; it does not extend or replace the published compatibility ranges. Keep the pinned versions until the owner changes them.

Sources: [Kotlin Gradle project configuration](https://kotlinlang.org/docs/gradle-configure-project.html), [Android Gradle plugin compatibility](https://developer.android.com/build/releases/about-agp), and [AGP built-in Kotlin migration](https://developer.android.com/build/migrate-to-built-in-kotlin).

## Existing USB diagnostic

Launch Screen Latency USB Probe from the Android app list. Discover proceeds only when one matching USB device is present. After Android grants permission, the probe validates descriptors and protected strings, then claims vendor interface 1 while Android keeps HID interface 0.

Before sending `ENGINEERING_PRESS_PULSE`, the app requests `ENGINEERING_INFO` and compares its fixture serial with the protected USB serial. The pulse request carries an eight-byte tag/duration/reserved payload, and its 12-byte acknowledgement echoes the tag and returns the assigned sequence and accepted state. An identical retry after a lost acknowledgement replays the cached response without issuing another pulse. During the operation, the screen displays progress and 32-byte `ENGINEERING_INFO` snapshots with protocol and firmware versions, USB speed, fixture serial, sequence and pulse state, USB-session and transfer generations, validity flags, duration, and the DWT cycle tick. The snapshot reports a generic fault state without a detailed fault code. The USB session closes when the operation ends; discover and reconnect before another pulse.

Gamepad input appears as diagnostic status. The Activity consumes gamepad events so controller buttons cannot activate the screen's buttons. Non-key `MotionEvent`s from gamepad or joystick sources are ignored by the button press/release matcher; source membership checks accept composite Android source flags. Ambiguous devices and invalid key order remain rejected. These events and firmware ticks do not set T0.

Before connecting physical hardware, the owner must release the current-limit, protected-supply, wiring, and VUSB isolation gates documented in [REF-WIRE-001](../docs/reference/REF-WIRE-001-usb-and-control-contract.md). The screen cannot determine whether those gates have been released. No physical test was run.

## Native stimulus activity

The existing Activity starts the GameActivity native loop. The Kotlin USB probe and its diagnostic overlay stay in `MainActivity`; no service or second Activity owns a USB session or measurement attempt. The overlay is hidden while the stimulus is fullscreen and restored when the operation ends. At native startup, the loop clears GameActivity's default key and motion filters so controller input sources reach its event buffer. It validates gamepad and joystick key events and clears motion events without using them as stimulus input.

The **Run 250 ms Vulkan stimulus** button uses the same validated USB session as the existing 10 ms diagnostic. Before the first E002 OUT request, the probe verifies the protected fixture serial, durably advances the request-ID counter, and arms the native attempt. E001 preflight and the 10 ms diagnostic do not arm this attempt. An exact E002 retry reuses the same request and does not arm again.

GameActivity input can arrive before the firmware acknowledges E002. Native validates each event and updates its target immediately; the later acknowledgement binds the firmware sequence to the same generation. A failed acknowledgement, USB transfer, or lifecycle transition invalidates that generation.

`MainActivity` supplies the arm time from `System.nanoTime()` in nanoseconds. Android uses its uptime clock basis for both `System.nanoTime()` and input event timestamps. The native GameActivity key-event struct reports times in nanoseconds, while framework `KeyEvent`s use millisecond uptime values. The smoke waits for the first representable timestamp strictly after the arm time; equality remains invalid. Fixture DWT timestamps stay separate and do not establish T0. See the [GameActivity key event contract](https://developer.android.com/reference/games/game-activity/struct/game-activity-key-event), [native `GameActivityKeyEvent` definition](https://android.googlesource.com/platform/frameworks/opt/gamesdk/+/615bcdd6936e29fdc406df4da12e2ccc3bdfe0b6/game-activity/prefab-src/modules/game-activity/include/game-activity/GameActivity.h), [`InputEvent.getEventTime`](https://developer.android.com/reference/android/view/InputEvent#getEventTime()), and [`SystemClock`](https://developer.android.com/reference/android/os/SystemClock).

One validated Button A down changes the target from black to white. The matching release changes the target back to black and is unmeasured. Both events must come from the same associated device, have valid system provenance, arrive in order, and use a non-repeated key event. Duplicate, stale, ambiguous, wrong-device, wrong-button, or out-of-order input invalidates the attempt.

Native diagnostics keep event and receive timestamps in nanoseconds on Android's uptime clock basis. For its comparison log, the smoke scales the framework event time from milliseconds to nanoseconds; it does not convert native timestamps to milliseconds. These diagnostics are separate from fixture DWT time and do not establish T0.

The native attempt uses a 250 ms default stimulus. USB success starts one fixed 500 ms reconciliation deadline. The deadline applies while waiting for acknowledgement, input edges, white-then-black frame presentations, the final native input drain, and sealing. The deadline is exclusive: work observed at or after it invalidates the attempt, and duplicate USB completion cannot extend it. Once the required edges and presentations are present, `MainActivity` stops forwarding gamepad events and requests a native input drain. The native looper processes queued key events before closing ingress and sealing; a queued duplicate therefore invalidates the attempt. The white target is not extended to hide a missed frame. Cancellation, Activity pause or destruction, USB failure, or surface loss invalidates the generation.

The renderer-independent `StimulusState` owns attempt phase, input validation, targets, and bounded diagnostic records. Its mutex protects calls from the Kotlin/JNI bridge and native loop. After a successful image acquisition, `FrameCoordinator` reads `CLOCK_MONOTONIC` and samples the current target. The Choreographer timestamp schedules work; the sample timestamp comes from the monotonic clock at acquisition. The renderer then records, submits, and presents that color. Input events only update state; they never submit an authoritative frame. Bounded records include generation and sequence, input provenance and uptime timestamp, sampled frame color and uptime timestamp, submission-call time, presentation result, and terminal reason. Overflow drops the oldest record and increments a counter. Activity diagnostics include the current Android display mode, swapchain configuration, and actual resource retirement path. No synchronous disk writes or per-frame log output run on the presentation path.

## Vulkan presentation and cleanup

The renderer clears the entire surface to opaque SDR black or white and requests FIFO presentation. It does not add a UI renderer, HDR path, or timing source. A recorded color is tied to the target sampled for that acquired frame. The attempt requires successful queue presentation of a white frame and a later black frame; this does not prove when a physical panel emitted either color.

Surface creation, swapchain images, image views, framebuffers, command buffers, semaphores, and fences belong to one renderer generation. The renderer waits up to one second for each frame fence and image acquisition. A render-fence timeout makes the renderer terminal. A present-retirement timeout invalidates the attempt, clears arm readiness, and schedules swapchain recovery on a later Choreographer callback. The renderer restores readiness after recovery and a newly presented black baseline. The renderer associates render-finished semaphores with swapchain images and waits for an image to be reacquired before reusing its semaphore.
When Android replaces a window, the renderer checks whether its existing present queue supports the new surface. If it does, the renderer keeps the Vulkan device, command pool, and frame-slot resources. Otherwise, it destroys the device-level resources and selects a supported device and queue for the new surface. Terminal shutdown destroys the remaining device-level resources with the device.

The renderer treats `VK_KHR_swapchain_maintenance1` and `VK_EXT_swapchain_maintenance1` as optional. It enables a variant only when the matching instance surface-maintenance extension, device extension, and feature dependencies are available. If device creation with the optional extension fails, it retries with core swapchain support. When every queued presentation has a successfully attached maintenance present fence, same-surface recreation waits for render and present fences before destroying the old generation. Diagnostics report `same-surface-present-fence-retired`. At most one retired generation is retained.

A presentation that was enqueued without a maintenance fence uses the approved core deferred-retirement path. The old generation stays owned until the replacement FIFO generation has presented and the same image has been reacquired. Diagnostics report `same-surface-core-deferred-awaiting-fifo-reacquire`, then `same-surface-core-deferred-fifo-reacquire-retired` when that condition is met. If the queue result requires replacing a lost surface, or the one-retired-generation bound is reached, the renderer uses the scoped surface-replacement path.

Out-of-date and surface-lost results can follow an enqueued presentation. A maintenance present fence covers that presentation only when the renderer successfully creates and attaches the fence to the call. A renderer with the maintenance extension enabled can still use an unfenced fallback when fence creation fails; it follows core deferred retirement or scoped surface replacement according to the available evidence. Host or device out-of-memory results mean the present was not enqueued. Because that leaves the acquired image and render-finished semaphore without a safe reuse path, the renderer stops and retains their owners. Unknown queue results and device loss also stop reuse and retain the affected resources. Diagnostics report `present-not-enqueued-acquired-image-retained`, `unknown-present-result-resources-retained`, or `device-lost-during-present-resources-retained`. These failure paths do not destroy or reuse the acquired image. If creating a maintenance present fence fails, its output handle is ignored; fallback presentation is classified without taking ownership of that output. The failed frame still invalidates measurement.

For surface replacement and terminal teardown, the approved D4-A accommodation may use `vkDeviceWaitIdle` before cleanup. This is a conventional teardown aid, not proof that the presentation engine has stopped reading an image. The corresponding paths report `surface-teardown-device-idle-no-present-engine-proof` or `terminal-teardown-device-idle-no-present-engine-proof`. If an intermediate retirement wait fails, the renderer becomes terminal and measurement readiness stays invalid while the existing runtime remains exclusive through shutdown cleanup. A successful final cleanup releases all owners and allows a later Activity runtime to start with a fresh black baseline. If cleanup leaves resources unresolved, the runtime retains their owner and sets the process restart-required gate; Activity recreation in that process is denied until the app process restarts. Diagnostics report `surface-teardown-idle-failed-resources-retained` or `terminal-teardown-idle-failed-resources-retained`. A record or submit failure invalidates the attempt. Maintenance recovery first asks Vulkan to release the acquired image with `vkReleaseSwapchainImagesKHR`. It then consumes the image-acquired semaphore with an empty queue submission and keeps the frame-slot fence as the completion signal before reuse or teardown. If image release or semaphore consumption fails, the affected resources remain retained.

The native loop stops scheduling frames when the Activity has no valid window or is no longer foregrounded. A new window creates a fresh surface and swapchain generation. Surface loss, out-of-date presentation, failed acquisition, and failed submission invalidate active evidence. Cleanup destroys synchronization and swapchain resources before the surface and instance; no old frame can make a later attempt valid.

## Software validation

The host test target exercises input validation, duplicates and ordering, acknowledgement and USB reconciliation, queued-input drain before sealing, lifecycle invalidation, missing-frame invalidation, timestamp conversion and the arm boundary, bounded diagnostics, and repeated frame sampling. The fake presentation backend records acquire, sample, record, submit, and present order. It verifies that input does not submit a frame and that continuous FIFO sampling keeps the current target visible across frames. Retirement-policy tests classify queue-present results, select fence or core-deferred paths only when their evidence permits them, and retain resources when the present result or acquired-image state is unsafe.

On API 36, `GameActivitySmokeTest` launches the regular Activity, waits for window focus, and enters software-only fullscreen mode. It recreates the native surface on the renderer thread, waits for stable FIFO frames, and checks the retirement diagnostics. The test injects a gamepad A-button down/up pair through `UiAutomation.injectInputEvent`; Android routes those events through `MainActivity` into GameActivity's native input buffer. It verifies both input edges, the white-to-black transition, successful Vulkan FIFO frames, and the retirement path. Only the `softwareSmoke` build includes the fixture-association bypass, and that variant sends no USB command. Emulator results cover Android input and renderer integration, not physical gamepads, panel response, latency, or measurement.

Before each injected press, the smoke waits up to 50 ms for a whole-millisecond uptime timestamp later than the native nanosecond arm time. Native input validation stays strict, and the fixed 500 ms deadline still covers acknowledgement through the final native input drain.

Run the applicable checks from the repository root:

```sh
cmake -S android/app/src/main/cpp -B /tmp/screen-latency-native -DCMAKE_BUILD_TYPE=Debug
cmake --build /tmp/screen-latency-native --parallel
ctest --test-dir /tmp/screen-latency-native --output-on-failure
```

```sh
./android/gradlew -p android test assembleDebug
./android/gradlew -p android assembleRelease
```

## API 36 software smoke

Run the bounded instrumentation smoke only on one of these disposable AVDs:

- Local: `screen-latency-api36-arm64` with ABI `arm64-v8a`.
- Hosted CI: `screen-latency-api36` with ABI `x86_64`.

Set `ANDROID_SERIAL` to the selected emulator and make sure it is the only connected ADB device. The setup script checks the serial, AVD name, API level, ABI, and emulator identity; writes the immersive-confirmation setting; reboots; waits for Android to finish booting; and verifies the setting and identity again. Run setup before each positive smoke so SystemUI loads the saved confirmation state before the app starts:

```sh
ANDROID_SERIAL=emulator-5554 ./.github/scripts/prepare_smoke_immersive_confirmation.sh
ANDROID_SERIAL=emulator-5554 ./android/gradlew -p android connectedSoftwareSmokeAndroidTest
```

For a local-only unconfirmed-start check, the instrumentation runner argument below clears the setting, verifies that starting software stimulus is rejected before immersive entry, and restores the setting. It is restricted to `screen-latency-api36-arm64`; run it only on that local disposable AVD, then run the setup script again before a positive smoke:

```sh
ANDROID_SERIAL=emulator-5554 ./android/gradlew -p android connectedSoftwareSmokeAndroidTest \
  -Pandroid.testInstrumentationRunnerArguments.unconfirmed_start_only=true
```

The `softwareSmoke` variant is test-only. Standard Debug and Release APKs do not include the fixture-association bypass, and the smoke sends no USB command. Do not run these instrumentation commands or the setup script on a physical device or a personal AVD. Emulator output does not count as physical measurement evidence.

## Request-ID persistence

`UsbProbeCoordinator` requires a request-ID provider; it has no in-memory default. The Android adapter supplies a provider backed by app-private preferences keyed by the validated fixture serial. It commits the next ID before sending a command. The in-memory provider lives in probe test sources only. Valid counters continue across attach and detach notifications, coordinator and process recreation, USB resets, endpoint reconfiguration, and physical reconnection. Firmware clears its replay cache when `PORTSC1.CCS` reports zero. Android's detach event and an absent device-list entry only invalidate the logical session; neither initializes nor resets request-ID state.

If a fixture's stored counter is missing or corrupt, the probe sends no vendor command. The app cannot infer from USB removal and re-enumeration whether firmware cleared its replay cache. After connecting to the validated fixture, the engineering screen offers **Initialize IDs after full firmware restart**. Use this action only after separate owner authorization, Stage-B electrical safety release, and a complete firmware restart that clears the fixture's replay cache or a full power cycle. A USB reset, detach, or re-enumeration alone is insufficient. The confirmation preserves any valid stored counter and sends no USB command. It records the owner's attestation; the app cannot verify the restart.

An owner-confirmed restart initializes only missing or corrupt state to ID 1 for the currently connected fixture. A valid counter is never reset, and each replacement fixture has separate state keyed by its validated serial. If the owner cannot confirm a complete firmware restart or power cycle, the app stays fail-closed. The current 32-byte `ENGINEERING_INFO` response does not expose the firmware request-ID epoch or high-water mark, so automatic recovery after host-state loss would require a separately approved, versioned read-only handshake. No protocol command or packet field was added for this candidate.

Normal process restart preserves the counter while app data remains available. Lost acknowledgements within an active exchange retry the exact ID and request bytes. If the process stops after sending a command, the next process uses the already advanced ID, so an earlier cached acknowledgement cannot count as a new operation; the earlier operation's outcome may remain unknown. Clearing app data or reinstalling removes the host-side counter. Do not initialize it from a detach event.

## Gamepad event provenance

`associateGamepadEvent` inspects events from the host Activity's normal dispatch. A match requires a system `KeyEvent` with a positive device ID, then one current external, non-virtual gamepad with the expected source, VID/PID, and product name. Source membership checks allow composite Android source flags. Multiple matching devices, unknown IDs, key events that cannot be tied to the selected device, and events without system provenance are ambiguous. Non-key `MotionEvent`s from gamepad or joystick sources are ignored by the press/release matcher so motion cannot poison a button sequence.

Call `observeGamepadEvent` for each gamepad event while the pulse runs. Events received after the pulse is armed are buffered until `onSequenceAccepted` provides the firmware sequence, because the button-down event can arrive before the USB acknowledgement. Events created before capture was armed are ignored. Firmware Button usage `0x09:0x0001` maps to Android `KEYCODE_BUTTON_A` (96); the matcher accepts one Button A down followed by one up from the same uniquely associated device. It rejects ambiguous identities, repeated keys, other buttons, duplicates, missing events, out-of-order events, and stale events. Actual OS input reception and key mapping still require physical qualification. These results are diagnostic and do not set T0.

`Matched` means a unique logical input-device association. It does not prove that the event came from the selected USB device: Android's public input-device metadata does not expose the USB serial or bus path, and `isExternal()` also includes Bluetooth and other peripheral buses. Unit tests cannot qualify physical input. Physical evidence still requires observing an actual button press from the selected fixture without injected or simulated events, after the hardware safety gates are released.

The event checks use Android's [`InputEvent.getDeviceId`](https://developer.android.com/reference/android/view/InputEvent#getDeviceId()), [`InputDevice.isExternal`](https://developer.android.com/reference/android/view/InputDevice#isExternal()), [`InputDevice.isVirtual`](https://developer.android.com/reference/android/view/InputDevice#isVirtual()), and [`KeyEvent.FLAG_FROM_SYSTEM`](https://developer.android.com/reference/android/view/KeyEvent#FLAG_FROM_SYSTEM). A system-origin flag and a matching VID/PID are diagnostic signals, not proof of the USB fixture's physical identity.

## Scope

The probe implements USB discovery, permission, identity validation, engineering commands, and gamepad event association. The native path adds a fullscreen engineering stimulus and software-visible state only. It does not produce display-response measurements, establish fixture T0, qualify the physical gamepad-to-panel path, or replace the safety gates in [REF-WIRE-001](../docs/reference/REF-WIRE-001-usb-and-control-contract.md). Those physical obligations remain unqualified by host tests and emulators.
