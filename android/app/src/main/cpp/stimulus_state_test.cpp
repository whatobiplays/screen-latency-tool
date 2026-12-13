#include "stimulus_state.h"

#include <algorithm>
#include <cassert>
#include <stdexcept>
#include <cstdint>
#include <limits>
#include <string>
#include <vector>

using namespace screen_latency;

namespace {

constexpr std::int64_t kArmMs = 1'000;
constexpr int kSource = StimulusState::kGamepadSource;

std::int64_t uptimeNs(std::int64_t timeMs) {
    return timeMs * 1'000'000;
}

NativeKeyEvent key(int action, std::int64_t timeMs, int deviceId = 4, int keyCode = 96,
                   int repeat = 0, bool system = true, bool associated = true,
                   int source = kSource) {
    return NativeKeyEvent{uptimeNs(timeMs), action, keyCode, deviceId, source, repeat, system, associated};
}

NativeKeyEvent keyAtUptimeNs(int action, std::int64_t timeNs, int deviceId = 4,
                             int keyCode = 96, int repeat = 0, bool system = true,
                             bool associated = true, int source = kSource) {
    return NativeKeyEvent{timeNs, action, keyCode, deviceId, source, repeat, system, associated};
}

void presentBaseline(StimulusState& state) {
    const FrameSample sample = state.sampleForFrame(uptimeNs(kArmMs - 20));
    assert(sample.color == StimulusColor::Black);
    state.noteFrameResult(sample, uptimeNs(kArmMs - 19), true, PresentOutcome::Success);
}

void acknowledgeInputReadiness(StimulusState& state, std::uint64_t generation) {
    assert(state.requestInputReadinessDrain(generation));
    assert(state.pendingInputReadinessGeneration() == generation);
    assert(state.acknowledgeInputReadinessAfterDrain(generation));
}

void arm(StimulusState& state, std::uint64_t generation = 1,
         const std::string& configuration = {}) {
    presentBaseline(state);
    acknowledgeInputReadiness(state, generation);
    assert(state.inputReadinessAcknowledged(generation));
    assert(state.arm(generation, uptimeNs(kArmMs), true, true, 0, 0, configuration));
}

void testInputReadinessAcknowledgementIsGenerationBound() {
    StimulusState state;
    presentBaseline(state);
    assert(state.requestInputReadinessDrain(4));
    assert(state.pendingInputReadinessGeneration() == 4);
    assert(!state.acknowledgeInputReadinessAfterDrain(5));
    assert(!state.inputReadinessAcknowledged(4));
    assert(!state.arm(4, uptimeNs(kArmMs), true, true));
    assert(state.acknowledgeInputReadinessAfterDrain(4));
    assert(state.inputReadinessAcknowledged(4));
    assert(state.arm(4, uptimeNs(kArmMs), true, true));
    assert(!state.requestInputReadinessDrain(4));
}

void testQueuedInputDrainsBeforeReadinessBecomesVisible() {
    StimulusState state;
    presentBaseline(state);
    assert(state.requestInputReadinessDrain(1));
    bool drainRan = false;
    assert(drainInputBeforeReadinessAcknowledgement(state, 1, [&] {
        drainRan = true;
        assert(!state.inputReadinessAcknowledged(1));
        state.acceptInput(key(0, kArmMs - 1));
        assert(!state.snapshot().downSeen);
    }));
    assert(drainRan);
    assert(state.inputReadinessAcknowledged(1));
    assert(state.arm(1, uptimeNs(kArmMs), true, true));
    assert(!state.snapshot().downSeen);
    state.acceptInput(key(0, kArmMs + 1));
    assert(state.snapshot().downSeen);
}

void testProvisionalEventsChangeTargetBeforeAcknowledgement() {
    StimulusState state;
    arm(state);
    assert(!state.acknowledge(2, 17));
    assert(!state.finishUsb(2, true, kArmMs + 1));
    assert(state.snapshot().phase == AttemptPhase::AwaitingAcknowledgement);
    state.acceptInput(key(0, kArmMs + 1));
    assert(state.snapshot().phase == AttemptPhase::AwaitingAcknowledgement);
    const FrameSample white = state.sampleForFrame(uptimeNs(kArmMs + 2));
    assert(white.color == StimulusColor::White);
    state.noteFrameResult(white, uptimeNs(kArmMs + 2), true, PresentOutcome::Success);

    state.acceptInput(key(1, kArmMs + 3));
    const FrameSample black = state.sampleForFrame(uptimeNs(kArmMs + 4));
    assert(black.color == StimulusColor::Black);
    state.noteFrameResult(black, uptimeNs(kArmMs + 4), true, PresentOutcome::Success);

    const std::string provisionalDiagnostics = state.diagnostics();
    assert(provisionalDiagnostics.find("generation=1 sequence=0 input") != std::string::npos);
    assert(provisionalDiagnostics.find("generation=1 sequence=0 frame") != std::string::npos);
    assert(state.acknowledge(1, 17));
    const std::string acknowledgedDiagnostics = state.diagnostics();
    assert(acknowledgedDiagnostics.find("generation=1 sequence=17 input") != std::string::npos);
    assert(acknowledgedDiagnostics.find("generation=1 sequence=17 frame") != std::string::npos);
    assert(acknowledgedDiagnostics.find("generation=1 sequence=0 input") == std::string::npos);
    assert(acknowledgedDiagnostics.find("generation=1 sequence=0 frame") == std::string::npos);
    const AttemptSnapshot beforeRetry = state.snapshot();
    const std::string diagnosticsBeforeRetry = state.diagnostics();
    assert(state.acknowledge(1, 17));
    const AttemptSnapshot afterRetry = state.snapshot();
    assert(afterRetry.generation == beforeRetry.generation);
    assert(afterRetry.downSeen && afterRetry.upSeen);
    assert(state.diagnostics() == diagnosticsBeforeRetry);
    assert(state.snapshot().whitePresented && state.snapshot().blackPresentedAfterWhite);

    assert(state.finishUsb(1, true, kArmMs + 5));
    assert(state.snapshot().phase == AttemptPhase::Reconciling);
    assert(state.snapshot().readyForInputDrain);
    assert(state.snapshot().ingressOpen);
    assert(state.closeInputIngressAfterDrain(1));
    assert(state.snapshot().phase == AttemptPhase::Sealed);
    assert(!state.snapshot().ingressOpen);
}

void testRejectedProvisionalDiagnosticsKeepZeroSequence() {
    StimulusState state;
    arm(state);
    state.acceptInput(key(0, kArmMs + 1, 4, 96, 0, true, true, 0));
    assert(state.snapshot().phase == AttemptPhase::Invalid);
    assert(!state.acknowledge(1, 17));

    const std::string diagnostics = state.diagnostics();
    assert(diagnostics.find("generation=1 sequence=0 input") != std::string::npos);
    assert(diagnostics.find("accepted=false") != std::string::npos);
    assert(diagnostics.find("generation=1 sequence=17 input") == std::string::npos);
}

void testQueuedDuplicateInputPreventsSealAndEarlyDrainInvalidates() {
    {
        StimulusState state;
        arm(state);
        assert(state.acknowledge(1, 17));
        state.acceptInput(key(0, kArmMs + 1));
        auto white = state.sampleForFrame(uptimeNs(kArmMs + 2));
        state.noteFrameResult(white, uptimeNs(kArmMs + 2), true, PresentOutcome::Success);
        state.acceptInput(key(1, kArmMs + 3));
        auto black = state.sampleForFrame(uptimeNs(kArmMs + 4));
        state.noteFrameResult(black, uptimeNs(kArmMs + 4), true, PresentOutcome::Success);
        assert(state.finishUsb(1, true, kArmMs + 5));
        assert(state.snapshot().readyForInputDrain);
        assert(!state.closeInputIngressAfterDrain(2));
        assert(state.snapshot().ingressOpen);

        // Represents a duplicate that was already queued when the UI closed forwarding.
        state.acceptInput(key(0, kArmMs + 6));
        assert(state.snapshot().phase == AttemptPhase::Invalid);
        assert(state.snapshot().failure == AttemptFailure::DuplicateOrOutOfOrderInput);
        assert(!state.closeInputIngressAfterDrain(1));
    }
    {
        StimulusState state;
        arm(state);
        assert(!state.closeInputIngressAfterDrain(1));
        assert(state.snapshot().failure == AttemptFailure::InputDrainBeforeReady);
    }
}

void testInvalidInputInvalidatesAttempt() {
    const std::vector<NativeKeyEvent> invalidEvents = {
        key(0, kArmMs - 1, 4),
        key(0, kArmMs + 1, 0),
        key(0, kArmMs + 1, 4, 96, 1),
        key(0, kArmMs + 1, 4, 96, 0, false),
        key(0, kArmMs + 1, 4, 96, 0, true, false),
        key(0, kArmMs + 1, 4, 97),
        key(0, kArmMs + 1, 4, 96, 0, true, true, 0x00000001),
    };
    for (const auto& event : invalidEvents) {
        StimulusState state;
        arm(state);
        state.acceptInput(event);
        assert(state.snapshot().phase == AttemptPhase::Invalid);
        assert(state.snapshot().failure == AttemptFailure::InvalidInput);
        assert(!state.snapshot().ingressOpen);
    }
}

void testOrderingAndDeviceChangesAreRejected() {
    {
        StimulusState state;
        arm(state);
        state.acceptInput(key(1, kArmMs + 1));
        assert(state.snapshot().failure == AttemptFailure::DuplicateOrOutOfOrderInput);
    }
    {
        StimulusState state;
        arm(state);
        state.acceptInput(key(0, kArmMs + 1));
        state.acceptInput(key(0, kArmMs + 2));
        assert(state.snapshot().failure == AttemptFailure::DuplicateOrOutOfOrderInput);
    }
    {
        StimulusState state;
        arm(state);
        state.acceptInput(key(0, kArmMs + 1));
        state.acceptInput(key(1, kArmMs + 2, 5));
        assert(state.snapshot().failure == AttemptFailure::DeviceChanged);
    }
    {
        StimulusState state;
        arm(state);
        state.acceptInput(key(0, kArmMs + 2));
        state.acceptInput(key(1, kArmMs + 1));
        assert(state.snapshot().failure == AttemptFailure::DuplicateOrOutOfOrderInput);
    }
}

void testAcknowledgementUsbAndLifecycleFailures() {
    {
        StimulusState state;
        arm(state);
        assert(!state.acknowledge(1, 0));
        assert(state.snapshot().failure == AttemptFailure::InvalidAcknowledgement);
    }
    {
        StimulusState state;
        arm(state);
        assert(state.acknowledge(1, 17));
        assert(!state.acknowledge(1, 18));
        assert(state.snapshot().failure == AttemptFailure::InvalidAcknowledgement);
    }
    {
        StimulusState state;
        arm(state);
        assert(!state.finishUsb(1, false, kArmMs + 1));
        assert(state.snapshot().failure == AttemptFailure::UsbFailed);
    }
    {
        StimulusState state;
        arm(state);
        state.lifecycleChanged();
        assert(state.snapshot().failure == AttemptFailure::LifecycleChanged);
        assert(!state.blackBaselinePresented());
    }
}

void testInvalidationRequiresFreshPresentedBlackBaseline() {
    StimulusState state;
    arm(state);
    state.invalidate(AttemptFailure::UsbFailed);
    assert(!state.blackBaselinePresented());
    assert(!state.arm(2, uptimeNs(kArmMs + 10), true, true));

    const FrameSample failedBaseline = state.sampleForFrame(uptimeNs(kArmMs + 11));
    assert(failedBaseline.attemptGeneration == 0);
    assert(failedBaseline.color == StimulusColor::Black);
    state.noteFrameResult(failedBaseline, uptimeNs(kArmMs + 11), false, PresentOutcome::Error);
    assert(!state.blackBaselinePresented());

    const FrameSample presentedBaseline = state.sampleForFrame(uptimeNs(kArmMs + 12));
    state.noteFrameResult(presentedBaseline, uptimeNs(kArmMs + 12), true,
                          PresentOutcome::Success);
    assert(state.blackBaselinePresented());
    assert(state.requestInputReadinessDrain(2));
    assert(state.acknowledgeInputReadinessAfterDrain(2));
    assert(state.arm(2, uptimeNs(kArmMs + 13), true, true));
}

void testReconciliationRequiresWhiteThenLaterBlackAndTimesOut() {
    {
        StimulusState state;
        arm(state);
        state.acknowledge(1, 17);
        state.acceptInput(key(0, kArmMs + 1));
        state.acceptInput(key(1, kArmMs + 2));
        assert(state.finishUsb(1, true, kArmMs + 3));
        state.advanceTime(kArmMs + 3 + StimulusState::kReconciliationWindowMs);
        assert(state.snapshot().phase == AttemptPhase::Invalid);
        assert(state.snapshot().failure == AttemptFailure::MissingWhitePresentation);
    }
    {
        StimulusState state;
        arm(state);
        state.acknowledge(1, 17);
        state.acceptInput(key(0, kArmMs + 1));
        const auto white = state.sampleForFrame(uptimeNs(kArmMs + 2));
        state.noteFrameResult(white, uptimeNs(kArmMs + 2), true, PresentOutcome::Success);
        state.acceptInput(key(1, kArmMs + 3));
        assert(state.finishUsb(1, true, kArmMs + 4));
        state.advanceTime(kArmMs + 4 + StimulusState::kReconciliationWindowMs);
        assert(state.snapshot().failure == AttemptFailure::MissingBlackPresentation);
    }
    {
        StimulusState state;
        arm(state);
        state.acknowledge(1, 17);
        state.acceptInput(key(0, kArmMs + 1));
        const auto white = state.sampleForFrame(uptimeNs(kArmMs + 2));
        state.noteFrameResult(white, uptimeNs(kArmMs + 2), true, PresentOutcome::Success);
        state.acceptInput(key(1, kArmMs + 3));
        const auto black = state.sampleForFrame(uptimeNs(kArmMs + 4));
        state.noteFrameResult(black, uptimeNs(kArmMs + 4), true, PresentOutcome::Success);
        assert(state.finishUsb(1, true, kArmMs + 5));
        state.advanceTime(kArmMs + 5 + StimulusState::kReconciliationWindowMs);
        assert(state.snapshot().phase == AttemptPhase::Invalid);
        assert(state.snapshot().failure == AttemptFailure::ReconciliationTimedOut);
    }
}

void testReconciliationDeadlineRejectsOverflow() {
    const auto maximum = std::numeric_limits<std::int64_t>::max();
    {
        StimulusState state;
        arm(state);
        assert(state.finishUsb(1, true,
                               maximum - StimulusState::kReconciliationWindowMs));
        assert(state.snapshot().failure == AttemptFailure::None);
    }
    {
        StimulusState state;
        arm(state);
        assert(!state.finishUsb(1, true,
                                maximum - StimulusState::kReconciliationWindowMs + 1));
        assert(state.snapshot().phase == AttemptPhase::Invalid);
        assert(state.snapshot().failure == AttemptFailure::InvalidTimestamp);
        assert(state.diagnostics().find("failure=invalid-timestamp") != std::string::npos);
    }
    {
        StimulusState state;
        arm(state);
        assert(!state.finishUsb(1, true, -1));
        assert(state.snapshot().failure == AttemptFailure::InvalidTimestamp);
    }
}

class FakeBackend final : public PresentationBackend {
  public:
    bool waitForFrameSlot(std::uint32_t slot) override {
        operations.push_back("wait:" + std::to_string(slot));
        return waitSucceeds;
    }
    PresentOutcome acquire(std::uint32_t slot, std::uint32_t* imageIndex) override {
        operations.push_back("acquire:" + std::to_string(slot));
        *imageIndex = nextImage++ % 3;
        return acquireOutcome;
    }
    bool record(std::uint32_t slot, std::uint32_t imageIndex, StimulusColor color) override {
        operations.push_back(std::string("record:") + std::to_string(slot) + ":" +
                             std::to_string(imageIndex) + ":" +
                             (color == StimulusColor::White ? "white" : "black"));
        return recordSucceeds;
    }
    void retireAfterRecordFailure(std::uint32_t slot, std::uint32_t imageIndex) override {
        operations.push_back("retire:" + std::to_string(slot) + ":" + std::to_string(imageIndex));
    }
    bool submit(std::uint32_t slot, std::uint32_t imageIndex) override {
        operations.push_back("submit:" + std::to_string(slot) + ":" + std::to_string(imageIndex));
        return submitSucceeds;
    }
    void retireAfterSubmitFailure(std::uint32_t slot, std::uint32_t imageIndex) override {
        operations.push_back("retire-submit:" + std::to_string(slot) + ":" +
                             std::to_string(imageIndex));
    }
    PresentOutcome present(std::uint32_t slot, std::uint32_t imageIndex) override {
        operations.push_back("present:" + std::to_string(slot) + ":" + std::to_string(imageIndex));
        return presentOutcome;
    }
    std::int64_t monotonicUptimeNanos() const override {
        if (trackClockReads) operations.push_back("clock");
        return ++clockNowNs;
    }

    bool waitSucceeds = true;
    bool recordSucceeds = true;
    bool submitSucceeds = true;
    bool trackClockReads = false;
    PresentOutcome acquireOutcome = PresentOutcome::Success;
    PresentOutcome presentOutcome = PresentOutcome::Success;
    std::uint32_t nextImage = 0;
    mutable std::int64_t clockNowNs = uptimeNs(kArmMs + 10);
    mutable std::vector<std::string> operations;
};

void testFrameCoordinatorSamplesOnlyAfterAcquireAndNeverOnInput() {
    FakeBackend backend;
    backend.trackClockReads = true;
    StimulusState failedAttempt;
    presentBaseline(failedAttempt);
    acknowledgeInputReadiness(failedAttempt, 1);
    assert(failedAttempt.arm(1, uptimeNs(kArmMs), true, true));
    FrameCoordinator failedFrames(1);

    backend.acquireOutcome = PresentOutcome::OutOfDate;
    const std::uint64_t beforeAcquireFailure = failedAttempt.snapshot().successfulFrames;
    assert(failedFrames.draw(backend, failedAttempt) == PresentOutcome::OutOfDate);
    assert(failedAttempt.snapshot().successfulFrames == beforeAcquireFailure);
    assert(backend.operations.size() == 2);
    assert(std::find(backend.operations.begin(), backend.operations.end(), "clock") ==
           backend.operations.end());

    StimulusState state;
    presentBaseline(state);
    acknowledgeInputReadiness(state, 1);
    assert(state.arm(1, uptimeNs(kArmMs), true, true));
    FrameCoordinator frames(1);
    backend.operations.clear();
    backend.acquireOutcome = PresentOutcome::Success;
    state.acceptInput(key(0, kArmMs + 2));
    assert(backend.operations.size() == 0);
    assert(frames.draw(backend, state) == PresentOutcome::Success);
    assert(backend.operations[0] == "wait:0");
    assert(backend.operations[1] == "acquire:0");
    assert(backend.operations[2] == "clock");
    assert(backend.operations[3].find("record:0:") == 0);
    assert(backend.operations[3].find(":white") != std::string::npos);
    assert(backend.operations[4] == "clock");
    assert(backend.operations[5].find("submit:0:") == 0);
    assert(backend.operations[6].find("present:0:") == 0);
    const std::int64_t expectedSampleTime = uptimeNs(kArmMs + 10) + 1;
    const std::int64_t expectedSubmitTime = expectedSampleTime + 1;
    assert(state.diagnostics().find("sample_uptime_ns=" + std::to_string(expectedSampleTime)) !=
           std::string::npos);
    assert(state.diagnostics().find("submit_call_uptime_ns=" + std::to_string(expectedSubmitTime)) !=
           std::string::npos);

    assert(frames.draw(backend, state) == PresentOutcome::Success);
    assert(backend.operations[9] == "clock");
    assert(backend.operations[10].find("record:0:") == 0);
    assert(backend.operations[10].find(":white") != std::string::npos);
    assert(state.snapshot().successfulFrames == 2);

    state.acceptInput(key(1, kArmMs + 5));
    const auto frameCount = state.snapshot().successfulFrames;
    const auto operationCount = backend.operations.size();
    assert(frames.draw(backend, state) == PresentOutcome::Success);
    assert(state.snapshot().successfulFrames == frameCount + 1);
    assert(backend.operations[operationCount].find("wait:") == 0);
    assert(backend.operations[operationCount + 2] == "clock");
    assert(backend.operations[operationCount + 3].find(":black") != std::string::npos);
    assert(state.diagnostics().find("sample_uptime_ns=") != std::string::npos);
    assert(state.diagnostics().find("submit_call_uptime_ns=") != std::string::npos);
    assert(state.diagnostics().find("presentation=success") != std::string::npos);
}

void testFrameFailuresStopBeforeInvalidEvidenceIsRecorded() {
    {
        StimulusState state;
        presentBaseline(state);
        acknowledgeInputReadiness(state, 1);
        assert(state.arm(1, uptimeNs(kArmMs), true, true));
        state.acceptInput(key(0, kArmMs + 1));
        FrameCoordinator frames(1);
        FakeBackend backend;
        backend.recordSucceeds = false;
        assert(frames.draw(backend, state) == PresentOutcome::Error);
        assert(backend.operations[2].find("record:") == 0);
        assert(backend.operations[3].find("retire:") == 0);
        assert(backend.operations.size() == 4);
        assert(state.snapshot().phase == AttemptPhase::Invalid);
        assert(!state.snapshot().whitePresented);
    }
    {
        StimulusState state;
        presentBaseline(state);
        acknowledgeInputReadiness(state, 1);
        assert(state.arm(1, uptimeNs(kArmMs), true, true));
        FrameCoordinator frames(1);
        FakeBackend backend;
        backend.submitSucceeds = false;
        assert(frames.draw(backend, state) == PresentOutcome::Error);
        assert(backend.operations[3].find("submit:") == 0);
        assert(backend.operations[4].find("retire-submit:") == 0);
        assert(backend.operations.size() == 5);
        assert(state.snapshot().phase == AttemptPhase::Invalid);
    }
    {
        StimulusState state;
        presentBaseline(state);
        acknowledgeInputReadiness(state, 1);
        assert(state.arm(1, uptimeNs(kArmMs), true, true));
        state.acceptInput(key(0, kArmMs + 1));
        FrameCoordinator frames(1);
        FakeBackend backend;
        backend.presentOutcome = PresentOutcome::SurfaceLost;
        assert(frames.draw(backend, state) == PresentOutcome::SurfaceLost);
        assert(state.snapshot().phase == AttemptPhase::Invalid);
        assert(!state.snapshot().whitePresented);
    }
}

void testFrameWaitTimeoutInvalidatesAndRecoversOnLaterPresentation() {
    StimulusState state;
    arm(state);
    state.acceptInput(key(0, kArmMs + 1));
    FrameCoordinator frames(1);
    FakeBackend backend;
    backend.waitSucceeds = false;

    assert(frames.draw(backend, state) == PresentOutcome::Error);
    assert(backend.operations.size() == 1);
    assert(state.snapshot().phase == AttemptPhase::Invalid);
    assert(state.snapshot().failure == AttemptFailure::LifecycleChanged);
    assert(!state.snapshot().whitePresented);
    assert(!state.blackBaselinePresented());

    backend.waitSucceeds = true;
    backend.operations.clear();
    assert(frames.draw(backend, state) == PresentOutcome::Success);
    assert(state.blackBaselinePresented());
    assert(!state.snapshot().whitePresented);
    assert(state.snapshot().successfulFrames == 0);
}

void testSuboptimalPresentationIsDiagnosticButInvalidatesMeasurement() {
    StimulusState state;
    arm(state);
    state.acceptInput(key(0, kArmMs + 1));
    FrameCoordinator frames(1);
    FakeBackend backend;
    backend.presentOutcome = PresentOutcome::Suboptimal;

    assert(frames.draw(backend, state) == PresentOutcome::Suboptimal);
    assert(state.snapshot().phase == AttemptPhase::Invalid);
    assert(state.snapshot().failure == AttemptFailure::LifecycleChanged);
    assert(!state.snapshot().whitePresented);
    assert(state.snapshot().successfulFrames == 0);
    assert(state.diagnostics().find("presentation=suboptimal") != std::string::npos);
}

void testBoundedDiagnosticEvents() {
    StimulusState state;
    arm(state);
    state.acceptInput(key(0, kArmMs + 1));
    state.acceptInput(key(1, kArmMs + 2));
    for (std::size_t i = 0; i < StimulusState::kDiagnosticEventCapacity + 3; ++i) {
        const FrameSample frame = state.sampleForFrame(uptimeNs(kArmMs + 3 + i));
        state.noteFrameResult(frame, frame.sampledAtUptimeNs + 1, true, PresentOutcome::Success);
    }
    assert(state.diagnosticEventCount() == StimulusState::kDiagnosticEventCapacity + 2);
    assert(state.snapshot().droppedDiagnosticEvents == 3);
    assert(state.snapshot().downSeen && state.snapshot().upSeen);
    assert(state.diagnostics().find("input event_uptime_ns=") != std::string::npos);
    assert(state.diagnostics().find("frame number=") != std::string::npos);
}

void testCriticalAttemptSummarySurvivesEventOverflowAndRetainsTerminalEvidence() {
    StimulusState state;
    arm(state, 1, "present_mode=VK_PRESENT_MODE_FIFO_KHR\nimage_count=3");
    state.acceptInput(key(0, kArmMs + 1));
    const FrameSample white = state.sampleForFrame(uptimeNs(kArmMs + 2));
    state.noteFrameResult(white, uptimeNs(kArmMs + 2) + 1, true, PresentOutcome::Success);
    for (std::size_t i = 0; i < StimulusState::kDiagnosticEventCapacity + 5; ++i) {
        const FrameSample frame = state.sampleForFrame(uptimeNs(kArmMs + 3 + i));
        state.noteFrameResult(frame, frame.sampledAtUptimeNs + 1, true, PresentOutcome::Success);
    }
    state.acceptInput(key(1, kArmMs + 400));
    const FrameSample black = state.sampleForFrame(uptimeNs(kArmMs + 401));
    state.noteFrameResult(black, uptimeNs(kArmMs + 401) + 1, true, PresentOutcome::Success);
    for (std::size_t i = 0; i < StimulusState::kDiagnosticEventCapacity + 5; ++i) {
        const FrameSample frame = state.sampleForFrame(uptimeNs(kArmMs + 402 + i));
        state.noteFrameResult(frame, frame.sampledAtUptimeNs + 1, true, PresentOutcome::Success);
    }
    assert(state.finishUsb(1, true, kArmMs + 700));
    assert(state.acknowledge(1, 51));
    assert(state.closeInputIngressAfterDrain(1));
    assert(state.snapshot().phase == AttemptPhase::Sealed);
    assert(state.snapshot().droppedDiagnosticEvents > 0);

    arm(state, 2, "present_mode=VK_PRESENT_MODE_FIFO_KHR\nimage_count=2");
    assert(state.invalidate(2, AttemptFailure::LifecycleChanged));
    const std::string summary = state.criticalSummary();
    assert(summary.find("attempt_summary_begin generation=1 sequence=51") != std::string::npos);
    assert(summary.find("summary_input_down event_uptime_ns=") != std::string::npos);
    assert(summary.find("summary_input_up event_uptime_ns=") != std::string::npos);
    assert(summary.find("summary_white_transition_frame number=") != std::string::npos);
    assert(summary.find("summary_black_transition_frame number=") != std::string::npos);
    assert(summary.find("phase=sealed failure=none terminal=true") != std::string::npos);
    assert(summary.find("present_mode=VK_PRESENT_MODE_FIFO_KHR") != std::string::npos);
    assert(summary.find("attempt_summary_begin generation=2") != std::string::npos);
    assert(summary.find("phase=invalid failure=lifecycle-changed terminal=true") != std::string::npos);
}

void testCriticalAttemptSummaryRetainsInputValidationFields() {
    StimulusState state;
    arm(state, 1, "present_mode=VK_PRESENT_MODE_FIFO_KHR");
    NativeKeyEvent rejected = key(0, kArmMs + 1);
    rejected.repeatCount = 2;
    rejected.fromSystem = false;
    rejected.associatedWithValidatedFixture = false;
    state.acceptInput(rejected);

    const std::string summary = state.criticalSummary();
    assert(summary.find("summary_input_rejected event_uptime_ns=") != std::string::npos);
    assert(summary.find("repeat=2 from_system=false fixture_associated=false") != std::string::npos);
    assert(summary.find("phase=invalid failure=invalid-input terminal=true") != std::string::npos);
}

void testCriticalAttemptSummaryHistoryIsBounded() {
    StimulusState state;
    for (std::uint64_t generation = 1; generation <= 6; ++generation) {
        arm(state, generation, "present_mode=VK_PRESENT_MODE_FIFO_KHR");
        assert(state.invalidate(generation, AttemptFailure::LifecycleChanged));
    }

    const std::string summary = state.criticalSummary();
    assert(summary.find("critical_attempt_summaries dropped=1") != std::string::npos);
    assert(summary.find("attempt_summary_begin generation=1 ") == std::string::npos);
    for (std::uint64_t generation = 2; generation <= 6; ++generation) {
        assert(summary.find("attempt_summary_begin generation=" + std::to_string(generation) + " ") !=
               std::string::npos);
    }
}

void testOneFrameInFlightAndAttemptScopedLifecycleInvalidation() {
    bool rejectedTwoSlots = false;
    try {
        FrameCoordinator invalid(2);
    } catch (const std::invalid_argument&) {
        rejectedTwoSlots = true;
    }
    assert(rejectedTwoSlots);

    StimulusState state;
    presentBaseline(state);
    acknowledgeInputReadiness(state, 1);
    assert(state.arm(1, uptimeNs(kArmMs), true, true, 7, 23));
    assert(!state.invalidate(2, AttemptFailure::LifecycleChanged));
    assert(state.snapshot().phase == AttemptPhase::AwaitingAcknowledgement);
    assert(state.diagnostics().find("fixture_lifecycle_generation=7") != std::string::npos);
    assert(state.diagnostics().find("usb_session_generation=23") != std::string::npos);
    assert(state.invalidate(1, AttemptFailure::LifecycleChanged));
    assert(state.snapshot().failure == AttemptFailure::LifecycleChanged);

    StimulusState sealingState;
    arm(sealingState);
    assert(sealingState.acknowledge(1, 29));
    sealingState.acceptInput(key(0, kArmMs + 1));
    const FrameSample white = sealingState.sampleForFrame(uptimeNs(kArmMs + 2));
    sealingState.noteFrameResult(white, white.sampledAtUptimeNs + 1, true,
                                 PresentOutcome::Success);
    sealingState.acceptInput(key(1, kArmMs + 3));
    const FrameSample black = sealingState.sampleForFrame(uptimeNs(kArmMs + 4));
    sealingState.noteFrameResult(black, black.sampledAtUptimeNs + 1, true,
                                 PresentOutcome::Success);
    assert(sealingState.finishUsb(1, true, kArmMs + 5));
    assert(sealingState.closeInputIngressAfterDrain(1));
    assert(sealingState.snapshot().phase == AttemptPhase::Sealed);
    assert(!sealingState.invalidate(2, AttemptFailure::LifecycleChanged));
    assert(sealingState.invalidate(1, AttemptFailure::LifecycleChanged));
    assert(sealingState.snapshot().phase == AttemptPhase::Invalid);
    assert(sealingState.snapshot().failure == AttemptFailure::LifecycleChanged);
}

void testInputReceiptAndUsbCompletionTimestampsAreValidated() {
    {
        StimulusState state;
        arm(state);
        state.acceptInput(key(0, kArmMs + 2), uptimeNs(kArmMs + 1));
        assert(state.snapshot().phase == AttemptPhase::Invalid);
        assert(state.snapshot().failure == AttemptFailure::InvalidTimestamp);
    }
    {
        StimulusState state;
        arm(state);
        assert(!state.finishUsb(1, true, kArmMs - 1));
        assert(state.snapshot().failure == AttemptFailure::InvalidTimestamp);
    }
    {
        StimulusState state;
        arm(state);
        assert(state.acknowledge(1, 9));
        assert(state.finishUsb(1, true, kArmMs + 10));
        state.acceptInput(key(0, kArmMs + 2), uptimeNs(kArmMs + 510));
        assert(state.snapshot().failure == AttemptFailure::ReconciliationTimedOut);
    }
}

void testPreAcknowledgementPressAndReleaseReconcileAfterUsbCompletion() {
    StimulusState state;
    arm(state);
    state.acceptInput(key(0, kArmMs + 2), uptimeNs(kArmMs + 3));
    const FrameSample white = state.sampleForFrame(uptimeNs(kArmMs + 4));
    assert(white.color == StimulusColor::White);
    state.noteFrameResult(white, white.sampledAtUptimeNs + 1, true, PresentOutcome::Success);
    state.acceptInput(key(1, kArmMs + 5), uptimeNs(kArmMs + 6));
    const FrameSample black = state.sampleForFrame(uptimeNs(kArmMs + 7));
    assert(black.color == StimulusColor::Black);
    state.noteFrameResult(black, black.sampledAtUptimeNs + 1, true, PresentOutcome::Success);

    assert(state.snapshot().phase == AttemptPhase::AwaitingAcknowledgement);
    assert(state.snapshot().acknowledgedSequence == 0);
    assert(state.snapshot().whitePresented && state.snapshot().blackPresentedAfterWhite);
    assert(state.finishUsb(1, true, kArmMs + 8));
    assert(state.acknowledge(1, 77));
    assert(state.snapshot().phase == AttemptPhase::Reconciling);
    assert(state.snapshot().readyForInputDrain);
    assert(state.closeInputIngressAfterDrain(1));
    assert(state.snapshot().phase == AttemptPhase::Sealed);
    assert(state.diagnostics().find("sequence=77 input event_uptime_ns=") != std::string::npos);
}

void testGameActivityTimestampConversion() {
    std::int64_t converted = -1;
    assert(gameActivityEventTimeToUptimeNanos(1'234'567'890, 1'234'567'890, &converted));
    assert(converted == 1'234'567'890);
    assert(!gameActivityEventTimeToUptimeNanos(1'234'567'891, 1'234'567'890, &converted));
    assert(!gameActivityEventTimeToUptimeNanos(-1, 1'234'567'890, &converted));
    assert(!gameActivityEventTimeToUptimeNanos(2'235'567'891, 1'234'567'890, &converted));
    assert(!gameActivityEventTimeToUptimeNanos(1, 1'234'567'890, nullptr));
}

void testArmBoundaryRequiresStrictlyOrderedNanosecondEdges() {
    const std::int64_t armedAtNs = uptimeNs(kArmMs);
    {
        StimulusState state;
        arm(state);
        state.acceptInput(keyAtUptimeNs(0, armedAtNs));
        const AttemptSnapshot snapshot = state.snapshot();
        assert(snapshot.phase == AttemptPhase::Invalid);
        assert(snapshot.failure == AttemptFailure::InvalidInput);
        assert(!snapshot.downSeen);
    }
    {
        StimulusState state;
        arm(state);
        state.acceptInput(keyAtUptimeNs(0, armedAtNs + 1));
        state.acceptInput(keyAtUptimeNs(1, armedAtNs + 1));
        const AttemptSnapshot snapshot = state.snapshot();
        assert(snapshot.phase == AttemptPhase::Invalid);
        assert(snapshot.failure == AttemptFailure::DuplicateOrOutOfOrderInput);
        assert(snapshot.downSeen && !snapshot.upSeen);
    }
    {
        StimulusState state;
        arm(state);
        state.acceptInput(keyAtUptimeNs(0, armedAtNs + 1));
        state.acceptInput(keyAtUptimeNs(1, armedAtNs + 2));
        const AttemptSnapshot snapshot = state.snapshot();
        assert(snapshot.phase == AttemptPhase::AwaitingAcknowledgement);
        assert(snapshot.downSeen && snapshot.upSeen);
    }
}

void testLifecycleChangeRevokesPendingReadinessUntilFreshBlackBaseline() {
    StimulusState state;
    presentBaseline(state);
    assert(state.requestInputReadinessDrain(1));
    assert(state.pendingInputReadinessGeneration() == 1);

    state.lifecycleChanged();

    assert(state.pendingInputReadinessGeneration() == 0);
    bool staleDrainRan = false;
    assert(!drainInputBeforeReadinessAcknowledgement(state, 1, [&] {
        staleDrainRan = true;
    }));
    assert(!staleDrainRan);
    assert(!state.acknowledgeInputReadinessAfterDrain(1));
    assert(!state.inputReadinessAcknowledged(1));
    assert(!state.blackBaselinePresented());
    assert(!state.arm(1, uptimeNs(kArmMs), true, true));

    const FrameSample baseline = state.sampleForFrame(uptimeNs(kArmMs + 1));
    assert(baseline.color == StimulusColor::Black);
    state.noteFrameResult(baseline, uptimeNs(kArmMs + 2), true, PresentOutcome::Success);
    assert(state.blackBaselinePresented());
    assert(!state.requestInputReadinessDrain(1));
    acknowledgeInputReadiness(state, 2);
    assert(state.arm(2, uptimeNs(kArmMs + 3), true, true));
}

void testLifecycleChangeRevokesAcknowledgedReadinessUntilFreshBlackBaseline() {
    StimulusState state;
    presentBaseline(state);
    acknowledgeInputReadiness(state, 1);
    assert(state.inputReadinessAcknowledged(1));

    state.lifecycleChanged();

    assert(!state.inputReadinessAcknowledged(1));
    assert(!state.blackBaselinePresented());
    assert(!state.arm(1, uptimeNs(kArmMs), true, true));

    const FrameSample baseline = state.sampleForFrame(uptimeNs(kArmMs + 1));
    assert(baseline.color == StimulusColor::Black);
    state.noteFrameResult(baseline, uptimeNs(kArmMs + 2), true, PresentOutcome::Success);
    assert(state.blackBaselinePresented());
    assert(!state.arm(1, uptimeNs(kArmMs + 3), true, true));
    acknowledgeInputReadiness(state, 2);
    assert(state.arm(2, uptimeNs(kArmMs + 4), true, true));
}

void testStaleDrainCannotAcknowledgeNewLifecycleGeneration() {
    StimulusState state;
    presentBaseline(state);
    assert(state.requestInputReadinessDrain(1));

    bool staleDrainRan = false;
    const bool staleAcknowledgement = drainInputBeforeReadinessAcknowledgement(
        state, 1, [&] {
            staleDrainRan = true;
            state.lifecycleChanged();

            const FrameSample baseline = state.sampleForFrame(uptimeNs(kArmMs + 1));
            assert(baseline.color == StimulusColor::Black);
            state.noteFrameResult(baseline, uptimeNs(kArmMs + 2), true,
                                  PresentOutcome::Success);
            assert(state.requestInputReadinessDrain(2));
        });

    assert(staleDrainRan);
    assert(!staleAcknowledgement);
    assert(!state.inputReadinessAcknowledged(1));
    assert(!state.inputReadinessAcknowledged(2));
    assert(state.pendingInputReadinessGeneration() == 2);
    assert(state.acknowledgeInputReadinessAfterDrain(2));
    assert(state.arm(2, uptimeNs(kArmMs + 3), true, true));
}

void testPreArmInputEarlierWithinSameMillisecondIsRejected() {
    StimulusState state;
    presentBaseline(state);
    acknowledgeInputReadiness(state, 1);
    const std::int64_t armedAtNs = uptimeNs(kArmMs) + 500'000;
    assert(state.arm(1, armedAtNs, true, true));

    NativeKeyEvent staleInput{armedAtNs - 1, 0, 96, 4, kSource, 0, true, true};
    state.acceptInput(staleInput);

    assert(state.snapshot().phase == AttemptPhase::Invalid);
    assert(state.snapshot().failure == AttemptFailure::InvalidInput);
    assert(state.diagnostics().find("event_uptime_ns=1000499999") != std::string::npos);
}

}  // namespace

int main() {
    testInputReadinessAcknowledgementIsGenerationBound();
    testQueuedInputDrainsBeforeReadinessBecomesVisible();
    testProvisionalEventsChangeTargetBeforeAcknowledgement();
    testRejectedProvisionalDiagnosticsKeepZeroSequence();
    testQueuedDuplicateInputPreventsSealAndEarlyDrainInvalidates();
    testInvalidInputInvalidatesAttempt();
    testOrderingAndDeviceChangesAreRejected();
    testAcknowledgementUsbAndLifecycleFailures();
    testInvalidationRequiresFreshPresentedBlackBaseline();
    testReconciliationRequiresWhiteThenLaterBlackAndTimesOut();
    testReconciliationDeadlineRejectsOverflow();
    testFrameCoordinatorSamplesOnlyAfterAcquireAndNeverOnInput();
    testFrameFailuresStopBeforeInvalidEvidenceIsRecorded();
    testFrameWaitTimeoutInvalidatesAndRecoversOnLaterPresentation();
    testSuboptimalPresentationIsDiagnosticButInvalidatesMeasurement();
    testBoundedDiagnosticEvents();
    testCriticalAttemptSummarySurvivesEventOverflowAndRetainsTerminalEvidence();
    testCriticalAttemptSummaryRetainsInputValidationFields();
    testCriticalAttemptSummaryHistoryIsBounded();
    testOneFrameInFlightAndAttemptScopedLifecycleInvalidation();
    testInputReceiptAndUsbCompletionTimestampsAreValidated();
    testPreAcknowledgementPressAndReleaseReconcileAfterUsbCompletion();
    testGameActivityTimestampConversion();
    testPreArmInputEarlierWithinSameMillisecondIsRejected();
    testArmBoundaryRequiresStrictlyOrderedNanosecondEdges();
    testLifecycleChangeRevokesPendingReadinessUntilFreshBlackBaseline();
    testLifecycleChangeRevokesAcknowledgedReadinessUntilFreshBlackBaseline();
    testStaleDrainCannotAcknowledgeNewLifecycleGeneration();
}
