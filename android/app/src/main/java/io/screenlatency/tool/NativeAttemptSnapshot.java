package io.screenlatency.tool;

/** Named view of one native attempt snapshot returned across the JNI boundary. */
public final class NativeAttemptSnapshot {
    private static final int VALUE_COUNT = 17;

    public final boolean available;
    public final int phase;
    public final int failure;
    public final long generation;
    public final long acknowledgedSequence;
    public final boolean downSeen;
    public final boolean upSeen;
    public final boolean whitePresented;
    public final boolean blackPresentedAfterWhite;
    public final boolean inputIngressOpen;
    public final long successfulFrames;
    public final long droppedDiagnosticEvents;
    public final long nativeInputEventCount;
    public final long softwareSmokeDownCount;
    public final long softwareSmokeUpCount;
    public final long successfulVulkanFrameCount;
    public final boolean fifoReady;
    public final boolean readyForInputDrain;

    private NativeAttemptSnapshot() {
        available = false;
        phase = 0;
        failure = 0;
        generation = 0;
        acknowledgedSequence = 0;
        downSeen = false;
        upSeen = false;
        whitePresented = false;
        blackPresentedAfterWhite = false;
        inputIngressOpen = false;
        successfulFrames = 0;
        droppedDiagnosticEvents = 0;
        nativeInputEventCount = 0;
        softwareSmokeDownCount = 0;
        softwareSmokeUpCount = 0;
        successfulVulkanFrameCount = 0;
        fifoReady = false;
        readyForInputDrain = false;
    }

    private NativeAttemptSnapshot(long[] values) {
        available = true;
        phase = Math.toIntExact(values[0]);
        failure = Math.toIntExact(values[1]);
        generation = values[2];
        acknowledgedSequence = values[3];
        downSeen = values[4] != 0;
        upSeen = values[5] != 0;
        whitePresented = values[6] != 0;
        blackPresentedAfterWhite = values[7] != 0;
        inputIngressOpen = values[8] != 0;
        successfulFrames = values[9];
        droppedDiagnosticEvents = values[10];
        nativeInputEventCount = values[11];
        softwareSmokeDownCount = values[12];
        softwareSmokeUpCount = values[13];
        successfulVulkanFrameCount = values[14];
        fifoReady = values[15] != 0;
        readyForInputDrain = values[16] != 0;
    }

    static NativeAttemptSnapshot fromNativeValues(long[] values) {
        if (values == null || values.length != VALUE_COUNT) return new NativeAttemptSnapshot();
        return new NativeAttemptSnapshot(values);
    }

    @Override
    public String toString() {
        return "NativeAttemptSnapshot{" +
                "available=" + available +
                ", phase=" + phase +
                ", failure=" + failure +
                ", generation=" + generation +
                ", acknowledgedSequence=" + acknowledgedSequence +
                ", downSeen=" + downSeen +
                ", upSeen=" + upSeen +
                ", whitePresented=" + whitePresented +
                ", blackPresentedAfterWhite=" + blackPresentedAfterWhite +
                ", inputIngressOpen=" + inputIngressOpen +
                ", successfulFrames=" + successfulFrames +
                ", droppedDiagnosticEvents=" + droppedDiagnosticEvents +
                ", nativeInputEventCount=" + nativeInputEventCount +
                ", softwareSmokeDownCount=" + softwareSmokeDownCount +
                ", softwareSmokeUpCount=" + softwareSmokeUpCount +
                ", successfulVulkanFrameCount=" + successfulVulkanFrameCount +
                ", fifoReady=" + fifoReady +
                ", readyForInputDrain=" + readyForInputDrain +
                '}';
    }
}
