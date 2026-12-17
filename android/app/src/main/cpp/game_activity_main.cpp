#include "native_runtime.h"
#include "native_input_identity.h"
#include "renderer_process_admission.h"

#include <android/log.h>
#include <android/input.h>
#include <android/looper.h>

#include <pthread.h>
#include <time.h>

#include <memory>
#include <mutex>
#include <utility>

namespace screen_latency {
namespace {

constexpr char kLogTag[] = "ScreenLatencyGameActivity";
std::mutex runtimeMutex;
std::shared_ptr<NativeRuntime> runtimeInstance;
#if defined(SCREEN_LATENCY_TEST_SMOKE)
std::atomic<bool> smokeModeRequested{false};
#endif

std::shared_ptr<NativeRuntime>& retainedRendererRuntime() {
    static auto* runtime = new std::shared_ptr<NativeRuntime>();
    return *runtime;
}

std::int64_t uptimeNanos() {
    timespec now{};
    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) return 0;
    return static_cast<std::int64_t>(now.tv_sec) * 1'000'000'000 + now.tv_nsec;
}

LifecycleInvalidationContext invalidationContext(
    const VulkanRenderer& renderer, LifecycleInvalidationOrigin origin) {
    return {origin, renderer.monotonicUptimeNanos(), renderer.swapchainGeneration(), false, 0};
}

bool isGamepadSource(int source) {
    constexpr int kSourceGamepad = 0x00000401;
    constexpr int kSourceJoystick = 0x01000010;
    return (source & kSourceGamepad) == kSourceGamepad ||
           (source & kSourceJoystick) == kSourceJoystick;
}

}  // namespace

NativeRuntime::NativeRuntime(android_app* app) : app_(app), renderer_(stimulusState_) {}

void NativeRuntime::run() {
    if (app_ == nullptr) return;
    app_->userData = this;
    app_->onAppCmd = &NativeRuntime::handleAppCommand;
    android_app_set_key_event_filter(app_, nullptr);
    android_app_set_motion_event_filter(app_, nullptr);
    choreographer_ = AChoreographer_getInstance();
    if (choreographer_ == nullptr) {
        __android_log_print(ANDROID_LOG_ERROR, kLogTag, "Android Choreographer is unavailable");
    }
    setSoftwareSmokeMode(softwareSmokeRequested());

    while (app_->destroyRequested == 0) {
        int events = 0;
        android_poll_source* source = nullptr;
        const int identifier = ALooper_pollOnce(-1, nullptr, &events,
                                                reinterpret_cast<void**>(&source));
        if (identifier >= 0 && source != nullptr && source->process != nullptr) {
            source->process(app_, source);
        }
        if (app_->destroyRequested != 0) break;
        processInputBuffer();
        const std::uint64_t readinessGeneration =
            stimulusState_.pendingInputReadinessGeneration();
        if (readinessGeneration != 0) {
            if (drainInputBeforeReadinessAcknowledgement(
                    stimulusState_, readinessGeneration,
                    [this]() { processInputBuffer(); })) {
#if defined(SCREEN_LATENCY_TEST_SMOKE)
                inputReadinessAcknowledgedAtUptimeNsForSmoke_.store(
                    uptimeNanos(), std::memory_order_relaxed);
                inputReadinessAcknowledgedGenerationForSmoke_.store(
                    readinessGeneration, std::memory_order_release);
#endif
                notifyInputReadinessAcknowledged(readinessGeneration);
            }
        }
        const std::uint64_t drainGeneration =
            inputDrainGeneration_.exchange(0, std::memory_order_acq_rel);
        if (drainGeneration != 0) {
#if defined(SCREEN_LATENCY_TEST_SMOKE)
            stimulusState_.recordSoftwareSmokeTrace(
                drainGeneration, SoftwareSmokeTraceStage::InputDrainGenerationConsumed,
                uptimeNanos());
            const std::uint64_t eventCountBeforeDrain =
                nativeInputEventCount_.load(std::memory_order_relaxed);
#endif
            // MainActivity first stops forwarding new key events. Drain again after
            // the looper wake so already queued GameActivity events are validated
            // before the state machine closes ingress and seals the attempt.
            processInputBuffer();
#if defined(SCREEN_LATENCY_TEST_SMOKE)
            const std::uint64_t eventCountAfterDrain =
                nativeInputEventCount_.load(std::memory_order_relaxed);
            stimulusState_.recordSoftwareSmokeTrace(
                drainGeneration, SoftwareSmokeTraceStage::InputEventsDrained,
                uptimeNanos(), eventCountAfterDrain - eventCountBeforeDrain);
#endif
            const std::int64_t closeObservedAtUptimeNs = uptimeNanos();
            const bool sealed = stimulusState_.closeInputIngressAfterDrain(
                drainGeneration, closeObservedAtUptimeNs);
#if defined(SCREEN_LATENCY_TEST_SMOKE)
            stimulusState_.recordSoftwareSmokeTrace(
                drainGeneration, SoftwareSmokeTraceStage::InputIngressClosed,
                closeObservedAtUptimeNs, 0, sealed);
#else
            (void)sealed;
#endif
        }
        drawScheduledFrame();
    }

    stimulusState_.lifecycleChanged(
        invalidationContext(renderer_, LifecycleInvalidationOrigin::NativeRuntimeExit));
    renderer_.shutdown();
}

bool NativeRuntime::armAttempt(std::uint64_t generation, std::int64_t armedAtUptimeNs,
                               std::uint64_t fixtureLifecycleGeneration,
                               std::uint64_t usbSessionGeneration) {
    return rendererProcessAdmission().tryArmWhileAdmitted([&]() {
        if (!renderer_.readyForArm() || !renderer_.fifoReady() ||
            !stimulusState_.blackBaselinePresented()) {
            return false;
        }
        if (!softwareSmokeMode_.load(std::memory_order_acquire) &&
            (fixtureLifecycleGeneration == 0 || usbSessionGeneration == 0)) return false;
        std::string presentationConfiguration = renderer_.configurationDiagnostics();
        presentationConfiguration += "\nmaintenance=";
        presentationConfiguration += renderer_.maintenanceVariant();
        const bool armed = stimulusState_.arm(
            generation, armedAtUptimeNs, renderer_.fifoReady(),
            stimulusState_.blackBaselinePresented(), fixtureLifecycleGeneration,
            usbSessionGeneration, presentationConfiguration);
#if defined(SCREEN_LATENCY_TEST_SMOKE)
        if (armed && inputReadinessAcknowledgedGenerationForSmoke_.load(
                         std::memory_order_acquire) == generation) {
            stimulusState_.recordSoftwareSmokeTrace(
                generation, SoftwareSmokeTraceStage::InputReadinessAcknowledged,
                inputReadinessAcknowledgedAtUptimeNsForSmoke_.load(
                    std::memory_order_relaxed));
        }
#endif
        return armed;
    });
}

bool NativeRuntime::acknowledgeSequence(std::uint64_t generation, std::uint64_t sequence) {
    return stimulusState_.acknowledge(generation, sequence, uptimeNanos());
}

bool NativeRuntime::finishUsbAttempt(std::uint64_t generation, bool succeeded,
                                     std::int64_t finishedAtUptimeMs) {
    return stimulusState_.finishUsb(generation, succeeded, finishedAtUptimeMs);
}

bool NativeRuntime::requestInputReadiness(std::uint64_t generation) {
    if (app_ == nullptr || app_->looper == nullptr || app_->destroyRequested != 0 ||
        !renderer_.readyForArm() || !renderer_.fifoReady() ||
        !stimulusState_.blackBaselinePresented()) {
        return false;
    }
    if (!stimulusState_.requestInputReadinessDrain(generation)) return false;
    ALooper_wake(app_->looper);
    return true;
}

bool NativeRuntime::inputReadinessAcknowledged(std::uint64_t generation) const {
    return stimulusState_.inputReadinessAcknowledged(generation);
}

bool NativeRuntime::requestInputDrain(std::uint64_t generation) {
#if defined(SCREEN_LATENCY_TEST_SMOKE)
    const std::int64_t requestedAtUptimeNs = uptimeNanos();
    const auto recordRequest = [this, generation, requestedAtUptimeNs](bool accepted) {
        stimulusState_.recordSoftwareSmokeTrace(
            generation, SoftwareSmokeTraceStage::InputDrainRequested,
            requestedAtUptimeNs, 0, accepted);
    };
#endif
    if (app_ == nullptr || app_->looper == nullptr || app_->destroyRequested != 0) {
#if defined(SCREEN_LATENCY_TEST_SMOKE)
        recordRequest(false);
#endif
        return false;
    }
    const AttemptSnapshot snapshot = stimulusState_.snapshot();
    if (generation == 0 || generation != snapshot.generation ||
        !snapshot.readyForInputDrain || !snapshot.ingressOpen) {
#if defined(SCREEN_LATENCY_TEST_SMOKE)
        recordRequest(false);
#endif
        return false;
    }
    inputDrainGeneration_.store(generation, std::memory_order_release);
    ALooper_wake(app_->looper);
#if defined(SCREEN_LATENCY_TEST_SMOKE)
    recordRequest(true);
#endif
    return true;
}

void NativeRuntime::recordSoftwareSmokeObservation(std::uint64_t generation, int stage,
                                                   std::int64_t observedAtUptimeNs) {
#if defined(SCREEN_LATENCY_TEST_SMOKE)
    if (!softwareSmokeMode_.load(std::memory_order_acquire)) return;
    if (stage == 1) {
        stimulusState_.recordSoftwareSmokeTrace(
            generation, SoftwareSmokeTraceStage::InputDrainReadyObserved,
            observedAtUptimeNs);
    } else if (stage == 2) {
        stimulusState_.recordSoftwareSmokeTrace(
            generation, SoftwareSmokeTraceStage::BlackFrameFlagObserved,
            observedAtUptimeNs);
    }
#else
    (void)generation;
    (void)stage;
    (void)observedAtUptimeNs;
#endif
}

void NativeRuntime::invalidateAttempt() {
    stimulusState_.lifecycleChanged(invalidationContext(
        renderer_, LifecycleInvalidationOrigin::ExplicitJniInvalidation));
}

bool NativeRuntime::invalidateAttemptForGeneration(std::uint64_t generation) {
    return stimulusState_.invalidate(
        generation, AttemptFailure::LifecycleChanged,
        invalidationContext(renderer_,
                            LifecycleInvalidationOrigin::ExplicitJniGenerationInvalidation));
}

AttemptSnapshot NativeRuntime::attemptSnapshot() {
    stimulusState_.advanceTime(uptimeNanos());
    return stimulusState_.snapshot();
}

std::string NativeRuntime::attemptDiagnostics() const {
    std::string output = stimulusState_.diagnostics();
    output += renderer_.configurationDiagnostics();
    output += "\nmaintenance=";
    output += renderer_.maintenanceVariant();
    return output;
}

std::string NativeRuntime::attemptSummary() const {
    return stimulusState_.criticalSummary();
}

void NativeRuntime::setSoftwareSmokeMode(bool enabled) {
#if defined(SCREEN_LATENCY_TEST_SMOKE)
    softwareSmokeMode_.store(enabled, std::memory_order_release);
#else
    (void)enabled;
#endif
}

bool NativeRuntime::beginSoftwareSmoke(std::uint64_t generation,
                                       std::int64_t armedAtUptimeNs) {
#if defined(SCREEN_LATENCY_TEST_SMOKE)
    if (!softwareSmokeMode_.load(std::memory_order_acquire) ||
        !armAttempt(generation, armedAtUptimeNs)) {
        return false;
    }
    return true;
#else
    (void)generation;
    (void)armedAtUptimeNs;
    return false;
#endif
}

bool NativeRuntime::acknowledgeSoftwareSmokeForTest() {
#if defined(SCREEN_LATENCY_TEST_SMOKE)
    if (!softwareSmokeMode_.load(std::memory_order_acquire)) return false;
    const AttemptSnapshot snapshot = stimulusState_.snapshot();
    return snapshot.generation != 0 &&
           stimulusState_.acknowledge(snapshot.generation, 1, uptimeNanos());
#else
    return false;
#endif
}

bool NativeRuntime::requestSurfaceRecreationForTest() {
#if defined(SCREEN_LATENCY_TEST_SMOKE)
    if (!softwareSmokeMode_.load(std::memory_order_acquire)) return false;
    bool expected = false;
    return surfaceRecreationRequestedForTest_.compare_exchange_strong(
        expected, true, std::memory_order_release, std::memory_order_relaxed);
#else
    return false;
#endif
}

std::uint64_t NativeRuntime::nativeInputEventCount() const {
    return nativeInputEventCount_.load(std::memory_order_relaxed);
}

std::uint64_t NativeRuntime::softwareSmokeDownCount() const {
    return softwareSmokeDownCount_.load(std::memory_order_relaxed);
}

std::uint64_t NativeRuntime::softwareSmokeUpCount() const {
    return softwareSmokeUpCount_.load(std::memory_order_relaxed);
}

std::uint64_t NativeRuntime::successfulVulkanFrameCount() const {
    return renderer_.renderedFrameCount();
}

bool NativeRuntime::fifoReady() const {
    return renderer_.fifoReady();
}

bool NativeRuntime::hasUnretiredRendererResources() const {
    return renderer_.hasUnretiredResources();
}

void NativeRuntime::handleAppCommand(android_app* app, std::int32_t command) {
    if (app == nullptr || app->userData == nullptr) return;
    auto* runtime = static_cast<NativeRuntime*>(app->userData);
    runtime->handleCommand(command);
}

void NativeRuntime::onChoreographerFrame(long, void* context) {
    auto* runtime = static_cast<NativeRuntime*>(context);
    if (runtime == nullptr) return;
    runtime->framePending_.store(true, std::memory_order_release);
}

void NativeRuntime::handleCommand(std::int32_t command) {
    switch (command) {
        case APP_CMD_INIT_WINDOW:
            if (!renderer_.onWindowAvailable(app_->window)) {
                __android_log_print(ANDROID_LOG_ERROR, kLogTag, "Vulkan could not initialize the GameActivity surface");
                stimulusState_.lifecycleChanged(invalidationContext(
                    renderer_, LifecycleInvalidationOrigin::AndroidInitWindowFailure));
            }
            scheduleFrame();
            break;
        case APP_CMD_TERM_WINDOW:
            stimulusState_.lifecycleChanged(invalidationContext(
                renderer_, LifecycleInvalidationOrigin::AndroidTermWindow));
            renderer_.onWindowTerminated();
            framePending_.store(false, std::memory_order_release);
            break;
        case APP_CMD_WINDOW_RESIZED:
            stimulusState_.lifecycleChanged(invalidationContext(
                renderer_, LifecycleInvalidationOrigin::AndroidWindowResized));
            renderer_.requestRecreation();
            scheduleFrame();
            break;
        case APP_CMD_CONTENT_RECT_CHANGED:
            stimulusState_.lifecycleChanged(invalidationContext(
                renderer_, LifecycleInvalidationOrigin::AndroidContentRectChanged));
            renderer_.requestRecreation();
            scheduleFrame();
            break;
        case APP_CMD_CONFIG_CHANGED:
            stimulusState_.lifecycleChanged(invalidationContext(
                renderer_, LifecycleInvalidationOrigin::AndroidConfigChanged));
            renderer_.requestRecreation();
            scheduleFrame();
            break;
        case APP_CMD_PAUSE:
            foreground_ = false;
            stimulusState_.lifecycleChanged(
                invalidationContext(renderer_, LifecycleInvalidationOrigin::AndroidPause));
            framePending_.store(false, std::memory_order_release);
            break;
        case APP_CMD_STOP:
            foreground_ = false;
            stimulusState_.lifecycleChanged(
                invalidationContext(renderer_, LifecycleInvalidationOrigin::AndroidStop));
            framePending_.store(false, std::memory_order_release);
            break;
        case APP_CMD_LOST_FOCUS:
            foreground_ = false;
            stimulusState_.lifecycleChanged(
                invalidationContext(renderer_, LifecycleInvalidationOrigin::AndroidLostFocus));
            framePending_.store(false, std::memory_order_release);
            break;
        case APP_CMD_START:
        case APP_CMD_RESUME:
        case APP_CMD_GAINED_FOCUS:
            foreground_ = true;
            scheduleFrame();
            break;
        default:
            break;
    }
}

void NativeRuntime::scheduleFrame() {
    if (choreographer_ == nullptr || !foreground_ || app_->window == nullptr ||
        app_->destroyRequested != 0) {
        return;
    }
    AChoreographer_postFrameCallback64(choreographer_, &NativeRuntime::onChoreographerFrame, this);
}

void NativeRuntime::processInputBuffer() {
    android_input_buffer* buffer = android_app_swap_input_buffers(app_);
    if (buffer == nullptr) return;
    for (std::uint64_t index = 0; index < buffer->keyEventsCount; ++index) {
        processKeyEvent(buffer->keyEvents[index]);
    }
    android_app_clear_key_events(buffer);
    android_app_clear_motion_events(buffer);
}

void NativeRuntime::processKeyEvent(const GameActivityKeyEvent& event) {
    if (!isGamepadSource(event.source)) return;
    nativeInputEventCount_.fetch_add(1, std::memory_order_relaxed);
    const std::int64_t receivedAtUptimeNs = uptimeNanos();
    std::int64_t eventTimeUptimeNs = -1;
    if (!gameActivityEventTimeToUptimeNanos(event.eventTime, receivedAtUptimeNs,
                                            &eventTimeUptimeNs)) {
        eventTimeUptimeNs = -1;
    }

    const bool fromSystem = (event.flags & AKEY_EVENT_FLAG_FROM_SYSTEM) != 0;
    NativeInputIdentity identity{event.deviceId, fromSystem, false};
#if defined(SCREEN_LATENCY_TEST_SMOKE)
    const bool smokeMode = softwareSmokeMode_.load(std::memory_order_acquire);
    if (smokeMode) {
        identity = applySoftwareSmokeIdentityOverride(identity, true);
    } else {
        identity.fixtureAssociated = associateWithFixture(event);
    }
#else
    identity.fixtureAssociated = associateWithFixture(event);
#endif
    stimulusState_.acceptInput(NativeKeyEvent{
        eventTimeUptimeNs,
        event.action,
        event.keyCode,
        identity.deviceId,
        event.source,
        event.repeatCount,
        identity.fromSystem,
        identity.fixtureAssociated,
    }, receivedAtUptimeNs);
#if defined(SCREEN_LATENCY_TEST_SMOKE)
    if (smokeMode && event.keyCode == StimulusState::kButtonAKeyCode && event.repeatCount == 0) {
        if (event.action == AKEY_EVENT_ACTION_DOWN) {
            softwareSmokeDownCount_.fetch_add(1, std::memory_order_relaxed);
        } else if (event.action == AKEY_EVENT_ACTION_UP) {
            softwareSmokeUpCount_.fetch_add(1, std::memory_order_relaxed);
        }
    }
#endif
}

bool NativeRuntime::associateWithFixture(const GameActivityKeyEvent& event) {
    if (app_ == nullptr || app_->activity == nullptr || app_->activity->javaGameActivity == nullptr) {
        return false;
    }
    JavaVM* vm = app_->activity->vm;
    if (vm == nullptr) return false;
    JNIEnv* env = nullptr;
    bool attachedHere = false;
    const jint environmentStatus = vm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6);
    if (environmentStatus == JNI_EDETACHED) {
        if (vm->AttachCurrentThread(&env, nullptr) != JNI_OK) return false;
        attachedHere = true;
    } else if (environmentStatus != JNI_OK || env == nullptr) {
        return false;
    }

    jobject activity = env->NewLocalRef(app_->activity->javaGameActivity);
    bool matched = false;
    if (activity != nullptr) {
        jclass activityClass = env->GetObjectClass(activity);
        if (activityClass != nullptr) {
            if (associateGamepadMethod_ == nullptr) {
                associateGamepadMethod_ = env->GetMethodID(activityClass,
                                                           "associateNativeGamepadEvent",
                                                           "(IIZ)Z");
            }
            if (associateGamepadMethod_ != nullptr) {
                const jboolean result = env->CallBooleanMethod(
                    activity, associateGamepadMethod_, static_cast<jint>(event.deviceId),
                    static_cast<jint>(event.source),
                    (event.flags & AKEY_EVENT_FLAG_FROM_SYSTEM) != 0 ? JNI_TRUE : JNI_FALSE);
                if (!env->ExceptionCheck()) matched = result == JNI_TRUE;
                else env->ExceptionClear();
            }
            env->DeleteLocalRef(activityClass);
        }
        env->DeleteLocalRef(activity);
    }
    if (attachedHere) vm->DetachCurrentThread();
    return matched;
}

void NativeRuntime::notifyInputReadinessAcknowledged(std::uint64_t generation) {
    if (generation == 0 || app_ == nullptr || app_->activity == nullptr ||
        app_->activity->javaGameActivity == nullptr) {
        return;
    }
    JavaVM* vm = app_->activity->vm;
    if (vm == nullptr) return;
    JNIEnv* env = nullptr;
    bool attachedHere = false;
    const jint environmentStatus = vm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6);
    if (environmentStatus == JNI_EDETACHED) {
        if (vm->AttachCurrentThread(&env, nullptr) != JNI_OK) return;
        attachedHere = true;
    } else if (environmentStatus != JNI_OK || env == nullptr) {
        return;
    }

    jobject activity = env->NewLocalRef(app_->activity->javaGameActivity);
    if (activity != nullptr) {
        jclass activityClass = env->GetObjectClass(activity);
        if (activityClass != nullptr) {
            if (inputReadinessAcknowledgedMethod_ == nullptr) {
                inputReadinessAcknowledgedMethod_ = env->GetMethodID(
                    activityClass, "onNativeInputReadinessAcknowledged", "(J)V");
            }
            if (inputReadinessAcknowledgedMethod_ != nullptr) {
                env->CallVoidMethod(activity, inputReadinessAcknowledgedMethod_,
                                    static_cast<jlong>(generation));
                if (env->ExceptionCheck()) env->ExceptionClear();
            } else if (env->ExceptionCheck()) {
                env->ExceptionClear();
            }
            env->DeleteLocalRef(activityClass);
        } else if (env->ExceptionCheck()) {
            env->ExceptionClear();
        }
        env->DeleteLocalRef(activity);
    } else if (env->ExceptionCheck()) {
        env->ExceptionClear();
    }
    if (attachedHere) vm->DetachCurrentThread();
}

void NativeRuntime::drawScheduledFrame() {
    if (!framePending_.exchange(false, std::memory_order_acq_rel)) return;
    if (!foreground_ || app_->window == nullptr || app_->destroyRequested != 0) return;
#if defined(SCREEN_LATENCY_TEST_SMOKE)
    if (surfaceRecreationRequestedForTest_.exchange(false, std::memory_order_acq_rel)) {
        renderer_.onWindowTerminated();
        if (!renderer_.onWindowAvailable(app_->window)) {
            stimulusState_.lifecycleChanged(invalidationContext(
                renderer_, LifecycleInvalidationOrigin::SurfaceRecreationFailed));
            __android_log_print(ANDROID_LOG_ERROR, kLogTag,
                                "Software smoke could not recreate the native Vulkan surface");
            scheduleFrame();
            return;
        }
    }
#endif
    renderer_.drawFrame();
    scheduleFrame();
}

std::shared_ptr<NativeRuntime> activeRuntime() {
    std::lock_guard<std::mutex> guard(runtimeMutex);
    return runtimeInstance;
}

void publishRuntime(std::shared_ptr<NativeRuntime> runtime) {
    std::lock_guard<std::mutex> guard(runtimeMutex);
    runtimeInstance = std::move(runtime);
}

void setSoftwareSmokeRequested(bool enabled) {
#if defined(SCREEN_LATENCY_TEST_SMOKE)
    smokeModeRequested.store(enabled, std::memory_order_release);
    if (auto runtime = activeRuntime()) runtime->setSoftwareSmokeMode(enabled);
#else
    (void)enabled;
#endif
}

bool softwareSmokeRequested() {
#if defined(SCREEN_LATENCY_TEST_SMOKE)
    return smokeModeRequested.load(std::memory_order_acquire);
#else
    return false;
#endif
}

}  // namespace screen_latency

extern "C" void android_main(android_app* app) {
    auto& admission = screen_latency::rendererProcessAdmission();
    if (!admission.enterRuntime()) {
        __android_log_print(ANDROID_LOG_ERROR, "ScreenLatencyGameActivity",
                            "renderer_process_disposition=restart-required; runtime admission denied");
        return;
    }
    auto runtime = std::make_shared<screen_latency::NativeRuntime>(app);
    screen_latency::publishRuntime(runtime);
    runtime->setSoftwareSmokeMode(screen_latency::softwareSmokeRequested());
    runtime->run();
    screen_latency::publishRuntime(nullptr);
    const bool retainedUnresolvedRendererOwner = runtime->hasUnretiredRendererResources();
    if (retainedUnresolvedRendererOwner) {
        auto& retained = screen_latency::retainedRendererRuntime();
        if (!retained) retained = std::move(runtime);
        __android_log_print(ANDROID_LOG_ERROR, "ScreenLatencyGameActivity",
                            "renderer_process_disposition=restart-required; renderer owner retained");
    }
    runtime.reset();
    admission.releaseRuntime(retainedUnresolvedRendererOwner
                                ? screen_latency::RuntimeOwnerDisposition::RetainedUnresolved
                                : screen_latency::RuntimeOwnerDisposition::Released);
}
