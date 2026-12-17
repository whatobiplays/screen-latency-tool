package io.screenlatency.tool;

import java.util.concurrent.ConcurrentHashMap;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.TimeUnit;

/** JNI boundary for the native GameActivity input loop and Vulkan stimulus. */
public final class NativeStimulusBridge {
    private static final ConcurrentHashMap<Long, CountDownLatch> INPUT_READINESS_ACKS =
            new ConcurrentHashMap<>();

    static {
        System.loadLibrary("screen_latency");
    }

    private NativeStimulusBridge() {}

    public static native boolean armAttempt(long generation, long armedAtUptimeNs,
                                            long fixtureLifecycleGeneration,
                                            long usbSessionGeneration);

    public static native boolean acknowledgeSequence(long generation, long sequence);

    public static native boolean finishUsbAttempt(long generation, boolean succeeded,
                                                  long finishedAtUptimeMs);

    /** Requests a native-looper drain before the generation can be armed. */
    public static native boolean requestInputReadiness(long generation);

    public static native boolean inputReadinessAcknowledged(long generation);

    public static boolean requestInputReadinessAndWait(long generation, long timeoutMs) {
        if (generation <= 0 || timeoutMs <= 0) return false;
        CountDownLatch acknowledgement = new CountDownLatch(1);
        if (INPUT_READINESS_ACKS.putIfAbsent(generation, acknowledgement) != null) return false;
        try {
            if (!requestInputReadiness(generation)) return false;
            return acknowledgement.await(timeoutMs, TimeUnit.MILLISECONDS);
        } catch (InterruptedException interrupted) {
            Thread.currentThread().interrupt();
            return false;
        } finally {
            INPUT_READINESS_ACKS.remove(generation, acknowledgement);
        }
    }

    /** Receives the generation-specific acknowledgement from the native looper. */
    public static void onNativeInputReadinessAcknowledged(long generation) {
        CountDownLatch acknowledgement = INPUT_READINESS_ACKS.get(generation);
        if (acknowledgement != null) acknowledgement.countDown();
    }

    static final int SOFTWARE_SMOKE_TRACE_INPUT_DRAIN_READY_OBSERVED = 1;
    static final int SOFTWARE_SMOKE_TRACE_BLACK_FRAME_FLAG_OBSERVED = 2;

    public static native boolean requestInputDrain(long generation);

    static native void recordSoftwareSmokeObservation(
            long generation, int stage, long observedAtUptimeNs);

    public static native void invalidateAttempt();

    public static native boolean invalidateAttemptForGeneration(long generation);

    public static NativeAttemptSnapshot attemptSnapshot() {
        return NativeAttemptSnapshot.fromNativeValues(attemptSnapshotValues());
    }

    private static native long[] attemptSnapshotValues();

    public static native String attemptDiagnostics();

    public static native String attemptSummary();

    public static native void setSoftwareSmokeMode(boolean enabled);

    public static native boolean beginSoftwareSmoke(long generation, long armedAtUptimeNs);

    public static native boolean acknowledgeSoftwareSmokeForTest();

    public static native boolean requestSurfaceRecreationForTest();
}
