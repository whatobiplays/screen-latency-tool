package io.screenlatency.tool;

import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertTrue;

import org.junit.Test;

public class NativeAttemptSnapshotTest {
    @Test
    public void mapsNativeValuesToNamedFields() {
        NativeAttemptSnapshot snapshot = NativeAttemptSnapshot.fromNativeValues(new long[] {
                5, 6, 7, 8, 1, 1, 1, 1, 1, 10, 11, 12, 13, 14, 15, 1, 1,
        });

        assertTrue(snapshot.available);
        assertEquals(5, snapshot.phase);
        assertEquals(6, snapshot.failure);
        assertEquals(7L, snapshot.generation);
        assertEquals(8L, snapshot.acknowledgedSequence);
        assertTrue(snapshot.downSeen);
        assertTrue(snapshot.upSeen);
        assertTrue(snapshot.whitePresented);
        assertTrue(snapshot.blackPresentedAfterWhite);
        assertTrue(snapshot.inputIngressOpen);
        assertEquals(10L, snapshot.successfulFrames);
        assertEquals(11L, snapshot.droppedDiagnosticEvents);
        assertEquals(12L, snapshot.nativeInputEventCount);
        assertEquals(13L, snapshot.softwareSmokeDownCount);
        assertEquals(14L, snapshot.softwareSmokeUpCount);
        assertEquals(15L, snapshot.successfulVulkanFrameCount);
        assertTrue(snapshot.fifoReady);
        assertTrue(snapshot.readyForInputDrain);
    }

    @Test
    public void marksUnexpectedNativeValueCountsUnavailable() {
        assertFalse(NativeAttemptSnapshot.fromNativeValues(new long[16]).available);
        assertFalse(NativeAttemptSnapshot.fromNativeValues(null).available);
    }
}
