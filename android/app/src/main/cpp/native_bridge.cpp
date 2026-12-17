#include "native_runtime.h"

#include <array>

namespace {

jlongArray snapshotArray(JNIEnv* env, screen_latency::NativeRuntime& runtime) {
    const screen_latency::AttemptSnapshot snapshot = runtime.attemptSnapshot();
    const std::array<jlong, 17> values{
        static_cast<jlong>(snapshot.phase),
        static_cast<jlong>(snapshot.failure),
        static_cast<jlong>(snapshot.generation),
        static_cast<jlong>(snapshot.acknowledgedSequence),
        snapshot.downSeen ? 1 : 0,
        snapshot.upSeen ? 1 : 0,
        snapshot.whitePresented ? 1 : 0,
        snapshot.blackPresentedAfterWhite ? 1 : 0,
        snapshot.ingressOpen ? 1 : 0,
        static_cast<jlong>(snapshot.successfulFrames),
        static_cast<jlong>(snapshot.droppedDiagnosticEvents),
        static_cast<jlong>(runtime.nativeInputEventCount()),
        static_cast<jlong>(runtime.softwareSmokeDownCount()),
        static_cast<jlong>(runtime.softwareSmokeUpCount()),
        static_cast<jlong>(runtime.successfulVulkanFrameCount()),
        runtime.fifoReady() ? 1 : 0,
        snapshot.readyForInputDrain ? 1 : 0,
    };
    jlongArray result = env->NewLongArray(static_cast<jsize>(values.size()));
    if (result != nullptr) {
        env->SetLongArrayRegion(result, 0, static_cast<jsize>(values.size()), values.data());
    }
    return result;
}

}  // namespace

extern "C" JNIEXPORT jboolean JNICALL
Java_io_screenlatency_tool_NativeStimulusBridge_armAttempt(JNIEnv*, jclass, jlong generation,
                                                           jlong armedAtUptimeNs,
                                                           jlong fixtureLifecycleGeneration,
                                                           jlong usbSessionGeneration) {
    const auto runtime = screen_latency::activeRuntime();
    return runtime != nullptr && generation > 0 && armedAtUptimeNs >= 0 &&
                   fixtureLifecycleGeneration >= 0 && usbSessionGeneration >= 0 &&
                   runtime->armAttempt(static_cast<std::uint64_t>(generation),
                                       static_cast<std::int64_t>(armedAtUptimeNs),
                                       static_cast<std::uint64_t>(fixtureLifecycleGeneration),
                                       static_cast<std::uint64_t>(usbSessionGeneration))
               ? JNI_TRUE
               : JNI_FALSE;
}

extern "C" JNIEXPORT jboolean JNICALL
Java_io_screenlatency_tool_NativeStimulusBridge_acknowledgeSequence(JNIEnv*, jclass,
                                                                    jlong generation,
                                                                    jlong sequence) {
    const auto runtime = screen_latency::activeRuntime();
    return runtime != nullptr && generation > 0 && sequence > 0 &&
                   runtime->acknowledgeSequence(static_cast<std::uint64_t>(generation),
                                                static_cast<std::uint64_t>(sequence))
               ? JNI_TRUE
               : JNI_FALSE;
}

extern "C" JNIEXPORT jboolean JNICALL
Java_io_screenlatency_tool_NativeStimulusBridge_finishUsbAttempt(JNIEnv*, jclass, jlong generation,
                                                                 jboolean succeeded,
                                                                 jlong finishedAtUptimeMs) {
    const auto runtime = screen_latency::activeRuntime();
    return runtime != nullptr && generation > 0 &&
                   runtime->finishUsbAttempt(static_cast<std::uint64_t>(generation),
                                             succeeded == JNI_TRUE,
                                             static_cast<std::int64_t>(finishedAtUptimeMs))
               ? JNI_TRUE
               : JNI_FALSE;
}

extern "C" JNIEXPORT jboolean JNICALL
Java_io_screenlatency_tool_NativeStimulusBridge_requestInputReadiness(JNIEnv*, jclass,
                                                                      jlong generation) {
    const auto runtime = screen_latency::activeRuntime();
    return runtime != nullptr && generation > 0 &&
                   runtime->requestInputReadiness(static_cast<std::uint64_t>(generation))
               ? JNI_TRUE
               : JNI_FALSE;
}

extern "C" JNIEXPORT jboolean JNICALL
Java_io_screenlatency_tool_NativeStimulusBridge_inputReadinessAcknowledged(
    JNIEnv*, jclass, jlong generation) {
    const auto runtime = screen_latency::activeRuntime();
    return runtime != nullptr && generation > 0 &&
                   runtime->inputReadinessAcknowledged(static_cast<std::uint64_t>(generation))
               ? JNI_TRUE
               : JNI_FALSE;
}

extern "C" JNIEXPORT jboolean JNICALL
Java_io_screenlatency_tool_NativeStimulusBridge_requestInputDrain(JNIEnv*, jclass, jlong generation) {
    const auto runtime = screen_latency::activeRuntime();
    return runtime != nullptr && generation > 0 &&
                   runtime->requestInputDrain(static_cast<std::uint64_t>(generation))
               ? JNI_TRUE
               : JNI_FALSE;
}

extern "C" JNIEXPORT void JNICALL
Java_io_screenlatency_tool_NativeStimulusBridge_recordSoftwareSmokeObservation(
    JNIEnv*, jclass, jlong generation, jint stage, jlong observedAtUptimeNs) {
    const auto runtime = screen_latency::activeRuntime();
    if (runtime != nullptr && generation > 0 && observedAtUptimeNs >= 0) {
        runtime->recordSoftwareSmokeObservation(
            static_cast<std::uint64_t>(generation), static_cast<int>(stage),
            static_cast<std::int64_t>(observedAtUptimeNs));
    }
}

extern "C" JNIEXPORT void JNICALL
Java_io_screenlatency_tool_NativeStimulusBridge_invalidateAttempt(JNIEnv*, jclass) {
    if (const auto runtime = screen_latency::activeRuntime()) runtime->invalidateAttempt();
}

extern "C" JNIEXPORT jboolean JNICALL
Java_io_screenlatency_tool_NativeStimulusBridge_invalidateAttemptForGeneration(
    JNIEnv*, jclass, jlong generation) {
    const auto runtime = screen_latency::activeRuntime();
    return runtime != nullptr && generation > 0 &&
                   runtime->invalidateAttemptForGeneration(static_cast<std::uint64_t>(generation))
               ? JNI_TRUE
               : JNI_FALSE;
}

extern "C" JNIEXPORT jlongArray JNICALL
Java_io_screenlatency_tool_NativeStimulusBridge_attemptSnapshotValues(JNIEnv* env, jclass) {
    const auto runtime = screen_latency::activeRuntime();
    if (runtime == nullptr) return env->NewLongArray(0);
    return snapshotArray(env, *runtime);
}

extern "C" JNIEXPORT jstring JNICALL
Java_io_screenlatency_tool_NativeStimulusBridge_attemptDiagnostics(JNIEnv* env, jclass) {
    const auto runtime = screen_latency::activeRuntime();
    if (runtime == nullptr) return env->NewStringUTF("native_runtime=unavailable");
    const std::string diagnostics = runtime->attemptDiagnostics();
    return env->NewStringUTF(diagnostics.c_str());
}

extern "C" JNIEXPORT jstring JNICALL
Java_io_screenlatency_tool_NativeStimulusBridge_attemptSummary(JNIEnv* env, jclass) {
    const auto runtime = screen_latency::activeRuntime();
    if (runtime == nullptr) return env->NewStringUTF("native_runtime=unavailable");
    const std::string summary = runtime->attemptSummary();
    return env->NewStringUTF(summary.c_str());
}

extern "C" JNIEXPORT void JNICALL
Java_io_screenlatency_tool_NativeStimulusBridge_setSoftwareSmokeMode(JNIEnv*, jclass,
                                                                     jboolean enabled) {
    screen_latency::setSoftwareSmokeRequested(enabled == JNI_TRUE);
}

extern "C" JNIEXPORT jboolean JNICALL
Java_io_screenlatency_tool_NativeStimulusBridge_beginSoftwareSmoke(JNIEnv*, jclass,
                                                                  jlong generation,
                                                                  jlong armedAtUptimeNs) {
    const auto runtime = screen_latency::activeRuntime();
    return runtime != nullptr && generation > 0 && armedAtUptimeNs >= 0 &&
                   runtime->beginSoftwareSmoke(static_cast<std::uint64_t>(generation),
                                               static_cast<std::int64_t>(armedAtUptimeNs))
               ? JNI_TRUE
               : JNI_FALSE;
}

extern "C" JNIEXPORT jboolean JNICALL
Java_io_screenlatency_tool_NativeStimulusBridge_acknowledgeSoftwareSmokeForTest(JNIEnv*, jclass) {
    const auto runtime = screen_latency::activeRuntime();
    return runtime != nullptr && runtime->acknowledgeSoftwareSmokeForTest()
               ? JNI_TRUE
               : JNI_FALSE;
}

extern "C" JNIEXPORT jboolean JNICALL
Java_io_screenlatency_tool_NativeStimulusBridge_requestSurfaceRecreationForTest(JNIEnv*, jclass) {
    const auto runtime = screen_latency::activeRuntime();
    return runtime != nullptr && runtime->requestSurfaceRecreationForTest() ? JNI_TRUE : JNI_FALSE;
}
