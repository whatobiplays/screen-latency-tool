package io.screenlatency.tool;

/** JNI boundary for the native GameActivity input loop and Vulkan stimulus. */
public final class NativeStimulusBridge {
    static {
        System.loadLibrary("screen_latency");
    }

    private NativeStimulusBridge() {}

    public static native boolean armAttempt(long generation, long armedAtUptimeMs,
                                            long fixtureLifecycleGeneration,
                                            long usbSessionGeneration);

    public static native boolean acknowledgeSequence(long generation, long sequence);

    public static native boolean finishUsbAttempt(long generation, boolean succeeded,
                                                  long finishedAtUptimeMs);

    public static native boolean requestInputDrain(long generation);

    public static native void invalidateAttempt();

    public static native boolean invalidateAttemptForGeneration(long generation);

    public static NativeAttemptSnapshot attemptSnapshot() {
        return NativeAttemptSnapshot.fromNativeValues(attemptSnapshotValues());
    }

    private static native long[] attemptSnapshotValues();

    public static native String attemptDiagnostics();

    public static native void setSoftwareSmokeMode(boolean enabled);

    public static native boolean beginSoftwareSmoke(long generation, long armedAtUptimeMs);

    public static native boolean acknowledgeSoftwareSmokeForTest();

    public static native boolean requestSurfaceRecreationForTest();
}
