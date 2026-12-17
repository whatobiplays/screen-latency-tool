#include "stimulus_state.h"

#include <sstream>
#include <stdexcept>
#include <time.h>
#include <utility>

namespace screen_latency {
namespace {

constexpr int kActionDown = 0;
constexpr int kActionUp = 1;

bool hasSource(int sources, int expected) {
    return (sources & expected) == expected;
}

bool isUsableAcquire(PresentOutcome outcome) {
    return outcome == PresentOutcome::Success || outcome == PresentOutcome::Suboptimal;
}

}  // namespace

std::int64_t monotonicUptimeNanos() {
    timespec now{};
    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) return 0;
    return static_cast<std::int64_t>(now.tv_sec) * 1'000'000'000 + now.tv_nsec;
}

StimulusState::StimulusState(UptimeClock authoritativeClock)
    : authoritativeClock_(std::move(authoritativeClock)) {}

std::int64_t StimulusState::currentUptimeLocked(
    std::int64_t observedAtUptimeNs) const {
    if (!authoritativeClock_) return observedAtUptimeNs;
    const std::int64_t current = authoritativeClock_();
    return current > 0 ? current : -1;
}

bool gameActivityEventTimeToUptimeNanos(std::int64_t eventTimeNs,
                                        std::int64_t currentUptimeNs,
                                        std::int64_t* eventTimeUptimeNs) {
    if (eventTimeUptimeNs == nullptr || eventTimeNs < 0 || currentUptimeNs < 0 ||
        eventTimeNs > currentUptimeNs) return false;
    *eventTimeUptimeNs = eventTimeNs;
    return true;
}

bool StimulusState::arm(std::uint64_t generation, std::int64_t armedAtUptimeNs,
                        bool fifoReady, bool blackBaselinePresented,
                        std::uint64_t fixtureLifecycleGeneration,
                        std::uint64_t usbSessionGeneration,
                        const std::string& presentationConfiguration) {
    std::lock_guard<std::mutex> guard(mutex_);
    if (generation == 0 || generation <= lastGeneration_ || armedAtUptimeNs < 0 || !fifoReady ||
        !blackBaselinePresented || !blackBaselinePresented_ ||
        acknowledgedReadinessGeneration_ != generation) {
        return false;
    }
    if (phase_ != AttemptPhase::Idle && phase_ != AttemptPhase::Sealed &&
        phase_ != AttemptPhase::Invalid) {
        return false;
    }

    retainCurrentSummaryLocked();
    currentAttemptSummary_ = AttemptSummary{};
    currentAttemptSummary_.generation = generation;
    currentAttemptSummary_.fixtureLifecycleGeneration = fixtureLifecycleGeneration;
    currentAttemptSummary_.usbSessionGeneration = usbSessionGeneration;
    currentAttemptSummary_.phase = AttemptPhase::AwaitingAcknowledgement;
    currentAttemptSummary_.presentationConfiguration = presentationConfiguration;
    if (currentAttemptSummary_.presentationConfiguration.size() > kAttemptConfigurationLimit) {
        currentAttemptSummary_.presentationConfiguration.resize(kAttemptConfigurationLimit);
        currentAttemptSummary_.presentationConfiguration += "[truncated]";
    }

    phase_ = AttemptPhase::AwaitingAcknowledgement;
    failure_ = AttemptFailure::None;
    generation_ = generation;
    fixtureLifecycleGeneration_ = fixtureLifecycleGeneration;
    usbSessionGeneration_ = usbSessionGeneration;
    lastGeneration_ = generation;
    acknowledgedReadinessGeneration_ = 0;
    acknowledgedSequence_ = 0;
    armedAtUptimeNs_ = armedAtUptimeNs;
    armedAtUptimeMs_ = armedAtUptimeNs / 1'000'000;
    downAtUptimeNs_ = 0;
    reconciliationDeadlineUptimeNs_ = 0;
    downDeviceId_ = 0;
    downSeen_ = false;
    upSeen_ = false;
    usbSucceeded_ = false;
    whitePresented_ = false;
    blackPresentedAfterWhite_ = false;
    whiteFrameNumber_ = 0;
    successfulFrames_ = 0;
    inputIngressOpen_ = true;
    return true;
}

bool StimulusState::requestInputReadinessDrain(std::uint64_t generation) {
    std::lock_guard<std::mutex> guard(mutex_);
    if (generation == 0 || generation <= lastGeneration_ ||
        generation <= lastReadinessGeneration_ || isAttemptOpenLocked() ||
        !blackBaselinePresented_) {
        return false;
    }
    lastReadinessGeneration_ = generation;
    pendingInputReadinessGeneration_ = generation;
    acknowledgedReadinessGeneration_ = 0;
    return true;
}

std::uint64_t StimulusState::pendingInputReadinessGeneration() const {
    std::lock_guard<std::mutex> guard(mutex_);
    return pendingInputReadinessGeneration_;
}

bool StimulusState::acknowledgeInputReadinessAfterDrain(std::uint64_t generation) {
    std::lock_guard<std::mutex> guard(mutex_);
    if (generation == 0 || pendingInputReadinessGeneration_ != generation ||
        isAttemptOpenLocked() || !blackBaselinePresented_) {
        return false;
    }
    pendingInputReadinessGeneration_ = 0;
    acknowledgedReadinessGeneration_ = generation;
    return true;
}

bool StimulusState::inputReadinessAcknowledged(std::uint64_t generation) const {
    std::lock_guard<std::mutex> guard(mutex_);
    return generation != 0 && acknowledgedReadinessGeneration_ == generation;
}

bool drainInputBeforeReadinessAcknowledgement(StimulusState& state,
                                             std::uint64_t generation,
                                             const std::function<void()>& drain) {
    if (generation == 0 || !drain ||
        state.pendingInputReadinessGeneration() != generation) {
        return false;
    }
    drain();
    return state.acknowledgeInputReadinessAfterDrain(generation);
}

void StimulusState::acceptInput(const NativeKeyEvent& event) {
    acceptInput(event, event.eventTimeUptimeNs);
}

void StimulusState::acceptInput(const NativeKeyEvent& event, std::int64_t receivedAtUptimeNs) {
    std::lock_guard<std::mutex> guard(mutex_);
    if (!isAttemptOpenLocked()) return;

    if (event.eventTimeUptimeNs < 0 || receivedAtUptimeNs < event.eventTimeUptimeNs) {
        appendInputDiagnosticLocked(event, false, receivedAtUptimeNs);
        invalidateLocked(AttemptFailure::InvalidTimestamp);
        return;
    }
    const std::int64_t currentUptimeNs = currentUptimeLocked(receivedAtUptimeNs);
    if (currentUptimeNs < 0) {
        appendInputDiagnosticLocked(event, false, receivedAtUptimeNs);
        invalidateLocked(AttemptFailure::InvalidTimestamp);
        return;
    }
    if (usbSucceeded_ && reconciliationDeadlineUptimeNs_ != 0 &&
        currentUptimeNs >= reconciliationDeadlineUptimeNs_) {
        appendInputDiagnosticLocked(event, false, receivedAtUptimeNs);
        expireReconciliationLocked(currentUptimeNs);
        return;
    }

    const bool validSource = hasSource(event.source, kGamepadSource) ||
                             hasSource(event.source, kJoystickSource);
    const bool basicInputValid = event.eventTimeUptimeNs >= 0 &&
                                 event.eventTimeUptimeNs > armedAtUptimeNs_ &&
                                 event.deviceId > 0 && event.keyCode == kButtonAKeyCode &&
                                 event.repeatCount == 0 && event.fromSystem &&
                                 event.associatedWithValidatedFixture && validSource;
    if (!basicInputValid) {
        appendInputDiagnosticLocked(event, false, receivedAtUptimeNs);
        invalidateLocked(AttemptFailure::InvalidInput);
        return;
    }

    if (event.action == kActionDown) {
        if (downSeen_ || upSeen_) {
            appendInputDiagnosticLocked(event, false, receivedAtUptimeNs);
            invalidateLocked(AttemptFailure::DuplicateOrOutOfOrderInput);
            return;
        }
        appendInputDiagnosticLocked(event, true, receivedAtUptimeNs);
        downSeen_ = true;
        downAtUptimeNs_ = event.eventTimeUptimeNs;
        downDeviceId_ = event.deviceId;
        return;
    }

    if (event.action == kActionUp) {
        if (!downSeen_ || upSeen_) {
            appendInputDiagnosticLocked(event, false, receivedAtUptimeNs);
            invalidateLocked(AttemptFailure::DuplicateOrOutOfOrderInput);
            return;
        }
        if (event.deviceId != downDeviceId_) {
            appendInputDiagnosticLocked(event, false, receivedAtUptimeNs);
            invalidateLocked(AttemptFailure::DeviceChanged);
            return;
        }
        if (event.eventTimeUptimeNs <= downAtUptimeNs_) {
            appendInputDiagnosticLocked(event, false, receivedAtUptimeNs);
            invalidateLocked(AttemptFailure::DuplicateOrOutOfOrderInput);
            return;
        }
        appendInputDiagnosticLocked(event, true, receivedAtUptimeNs);
        upSeen_ = true;
        trySealLocked(currentUptimeNs);
        return;
    }

    appendInputDiagnosticLocked(event, false, receivedAtUptimeNs);
    invalidateLocked(AttemptFailure::InvalidInput);
}

bool StimulusState::acknowledge(std::uint64_t generation, std::uint64_t sequence,
                                std::int64_t observedAtUptimeNs) {
    std::lock_guard<std::mutex> guard(mutex_);
    if (generation == 0 || generation != generation_) return false;
    if (!isAttemptOpenLocked()) return false;
    const std::int64_t currentUptimeNs = currentUptimeLocked(observedAtUptimeNs);
    if (observedAtUptimeNs < 0 || currentUptimeNs < 0) {
        invalidateLocked(AttemptFailure::InvalidTimestamp);
        return false;
    }
    if (expireReconciliationLocked(currentUptimeNs)) return false;
    if (sequence == 0) {
        invalidateLocked(AttemptFailure::InvalidAcknowledgement);
        return false;
    }
    if (acknowledgedSequence_ != 0) {
        if (acknowledgedSequence_ == sequence) return true;
        invalidateLocked(AttemptFailure::InvalidAcknowledgement);
        return false;
    }
    acknowledgedSequence_ = sequence;
    currentAttemptSummary_.acknowledgedSequence = sequence;
    const auto bindAcknowledgement = [generation, sequence](auto& events) {
      for (DiagnosticRecord& event : events) {
        const bool acceptedEvent = event.kind == DiagnosticKind::Input
                                       ? event.accepted
                                       : event.submitted && event.presentation == PresentOutcome::Success;
        if (event.generation == generation && event.acknowledgedSequence == 0 && acceptedEvent) {
            event.acknowledgedSequence = sequence;
        }
      }
    };
    bindAcknowledgement(criticalDiagnosticEvents_);
    bindAcknowledgement(frameDiagnosticEvents_);
    phase_ = usbSucceeded_ ? AttemptPhase::Reconciling : AttemptPhase::Active;
    currentAttemptSummary_.phase = phase_;
    trySealLocked(currentUptimeNs);
    return true;
}

bool StimulusState::finishUsb(std::uint64_t generation, bool succeeded,
                              std::int64_t completedAtUptimeMs) {
    std::lock_guard<std::mutex> guard(mutex_);
    if (generation == 0 || generation != generation_ || !isAttemptOpenLocked()) return false;
    const std::int64_t maximumCompletionUptimeMs =
        (std::numeric_limits<std::int64_t>::max() - kReconciliationWindowNs) /
        kNanosecondsPerMillisecond;
    if (completedAtUptimeMs < 0 || completedAtUptimeMs > maximumCompletionUptimeMs) {
        invalidateLocked(AttemptFailure::InvalidTimestamp);
        return false;
    }
    if (usbSucceeded_) {
        const std::int64_t observedAtUptimeNs =
            completedAtUptimeMs * kNanosecondsPerMillisecond;
        const std::int64_t currentUptimeNs = currentUptimeLocked(observedAtUptimeNs);
        if (currentUptimeNs < 0) {
            invalidateLocked(AttemptFailure::InvalidTimestamp);
        } else {
            expireReconciliationLocked(currentUptimeNs);
        }
        return false;
    }
    if (completedAtUptimeMs < armedAtUptimeMs_) {
        invalidateLocked(AttemptFailure::InvalidTimestamp);
        return false;
    }
    const std::int64_t completedAtUptimeNs =
        completedAtUptimeMs * kNanosecondsPerMillisecond;
#if defined(SCREEN_LATENCY_TEST_SMOKE)
    auto& smokeTrace = currentAttemptSummary_.softwareSmokeTrace;
    if (!smokeTrace.hasUsbCompletion) {
        smokeTrace.hasUsbCompletion = true;
        smokeTrace.usbCompletedAtUptimeNs = completedAtUptimeNs;
        smokeTrace.usbCompletionSucceeded = succeeded;
    }
#endif
    if (!succeeded) {
        invalidateLocked(AttemptFailure::UsbFailed);
        return false;
    }
    usbSucceeded_ = true;
    reconciliationDeadlineUptimeNs_ = completedAtUptimeNs + kReconciliationWindowNs;
#if defined(SCREEN_LATENCY_TEST_SMOKE)
    if (!smokeTrace.hasReconciliationDeadline) {
        smokeTrace.hasReconciliationDeadline = true;
        smokeTrace.reconciliationDeadlineUptimeNs = reconciliationDeadlineUptimeNs_;
    }
#endif
    if (acknowledgedSequence_ != 0) phase_ = AttemptPhase::Reconciling;
    currentAttemptSummary_.phase = phase_;
    trySealLocked(completedAtUptimeNs);
    return true;
}

bool StimulusState::closeInputIngressAfterDrain(std::uint64_t generation,
                                               std::int64_t observedAtUptimeNs) {
    std::lock_guard<std::mutex> guard(mutex_);
    if (generation == 0 || generation != generation_) return false;
    if (!isAttemptOpenLocked()) return false;
    const std::int64_t currentUptimeNs = currentUptimeLocked(observedAtUptimeNs);
    if (observedAtUptimeNs < 0 || currentUptimeNs < 0) {
        invalidateLocked(AttemptFailure::InvalidTimestamp);
        return false;
    }
    if (expireReconciliationLocked(currentUptimeNs)) return false;
    if (!readyForInputDrainLocked()) {
        invalidateLocked(AttemptFailure::InputDrainBeforeReady);
        return false;
    }
    inputIngressOpen_ = false;
    trySealLocked(currentUptimeNs);
    return phase_ == AttemptPhase::Sealed;
}

void StimulusState::invalidate(AttemptFailure failure,
                               const LifecycleInvalidationContext& context) {
    std::lock_guard<std::mutex> guard(mutex_);
    invalidateLocked(failure == AttemptFailure::None ? AttemptFailure::UsbFailed : failure,
                     context);
}

bool StimulusState::invalidate(std::uint64_t generation, AttemptFailure failure,
                               const LifecycleInvalidationContext& context) {
    std::lock_guard<std::mutex> guard(mutex_);
    if (generation == 0 || generation != generation_ ||
        (!isAttemptOpenLocked() && phase_ != AttemptPhase::Sealed)) {
        return false;
    }
    const AttemptFailure reason = failure == AttemptFailure::None
                                      ? AttemptFailure::LifecycleChanged
                                      : failure;
    if (phase_ == AttemptPhase::Sealed) {
        if (reason == AttemptFailure::LifecycleChanged) {
            recordLifecycleInvalidationLocked(context);
        }
        phase_ = AttemptPhase::Invalid;
        failure_ = reason;
        inputIngressOpen_ = false;
        blackBaselinePresented_ = false;
        updateSummaryTerminalLocked();
    } else {
        invalidateLocked(reason, context);
    }
    return true;
}

void StimulusState::lifecycleChanged(const LifecycleInvalidationContext& context) {
    std::lock_guard<std::mutex> guard(mutex_);
    invalidateLocked(AttemptFailure::LifecycleChanged, context);
    pendingInputReadinessGeneration_ = 0;
    acknowledgedReadinessGeneration_ = 0;
    blackBaselinePresented_ = false;
}

void StimulusState::advanceTime(std::int64_t nowUptimeNs) {
    std::lock_guard<std::mutex> guard(mutex_);
    if (!isAttemptOpenLocked()) return;
    const std::int64_t currentUptimeNs = currentUptimeLocked(nowUptimeNs);
    if (currentUptimeNs < 0) {
        invalidateLocked(AttemptFailure::InvalidTimestamp);
        return;
    }
    if (!expireReconciliationLocked(currentUptimeNs)) trySealLocked(currentUptimeNs);
}

FrameSample StimulusState::sampleForFrame(std::int64_t sampledAtUptimeNs) {
    std::lock_guard<std::mutex> guard(mutex_);
    ++frameNumber_;
    if (isAttemptOpenLocked()) {
        const std::int64_t currentUptimeNs = currentUptimeLocked(sampledAtUptimeNs);
        if (sampledAtUptimeNs < 0 || currentUptimeNs < 0) {
            invalidateLocked(AttemptFailure::InvalidTimestamp);
        } else {
            expireReconciliationLocked(currentUptimeNs);
        }
    }
    const bool open = isAttemptOpenLocked();
    return FrameSample{
        open ? generation_ : 0,
        frameNumber_,
        sampledAtUptimeNs,
        colorLocked(),
    };
}

void StimulusState::noteFrameResult(const FrameSample& sample,
                                    std::int64_t submissionCallUptimeNs,
                                    bool submitted, PresentOutcome presentation,
                                    const LifecycleInvalidationContext& context) {
    noteFrameResult(sample, submissionCallUptimeNs, submitted, presentation,
                    submissionCallUptimeNs, context);
}

void StimulusState::noteFrameResult(const FrameSample& sample,
                                    std::int64_t submissionCallUptimeNs,
                                    bool submitted, PresentOutcome presentation,
                                    std::int64_t resultObservedAtUptimeNs,
                                    const LifecycleInvalidationContext& context) {
    std::lock_guard<std::mutex> guard(mutex_);
    const bool currentAttemptSample = sample.attemptGeneration != 0 &&
                                      sample.attemptGeneration == generation_;
#if defined(SCREEN_LATENCY_TEST_SMOKE)
    if (currentAttemptSample && sample.color == StimulusColor::Black &&
        whiteFrameNumber_ != 0 && sample.frameNumber > whiteFrameNumber_) {
        auto& smokeTrace = currentAttemptSummary_.softwareSmokeTrace;
        if (!smokeTrace.hasBlackFrameResult) {
            smokeTrace.hasBlackFrameResult = true;
            smokeTrace.blackFrameResultObservedAtUptimeNs = resultObservedAtUptimeNs;
            smokeTrace.blackFrameResultSubmitted = submitted;
            smokeTrace.blackFrameResultSuccessful =
                submitted && presentation == PresentOutcome::Success;
        }
    }
#endif
    if (!submitted || presentation != PresentOutcome::Success) {
        if (currentAttemptSample) {
            appendFrameDiagnosticLocked(sample, submissionCallUptimeNs, submitted,
                                        presentation, false);
        }
        if (isAttemptOpenLocked()) {
            invalidateLocked(AttemptFailure::LifecycleChanged, context);
        }
        return;
    }
    if (sample.attemptGeneration == 0) {
        if (sample.color == StimulusColor::Black) blackBaselinePresented_ = true;
        return;
    }
    if (!currentAttemptSample) return;
    if (!isAttemptOpenLocked()) {
        appendFrameDiagnosticLocked(sample, submissionCallUptimeNs, submitted,
                                    presentation, false);
        return;
    }
    if (resultObservedAtUptimeNs < 0 ||
        resultObservedAtUptimeNs < submissionCallUptimeNs) {
        appendFrameDiagnosticLocked(sample, submissionCallUptimeNs, submitted,
                                    presentation, false);
        invalidateLocked(AttemptFailure::InvalidTimestamp);
        return;
    }
    const std::int64_t currentUptimeNs =
        currentUptimeLocked(resultObservedAtUptimeNs);
    if (currentUptimeNs < 0) {
        appendFrameDiagnosticLocked(sample, submissionCallUptimeNs, submitted,
                                    presentation, false);
        invalidateLocked(AttemptFailure::InvalidTimestamp);
        return;
    }
    if (expireReconciliationLocked(currentUptimeNs)) {
        appendFrameDiagnosticLocked(sample, submissionCallUptimeNs, submitted,
                                    presentation, false);
        return;
    }

    appendFrameDiagnosticLocked(sample, submissionCallUptimeNs, submitted,
                                presentation, true);
    ++successfulFrames_;
    if (sample.color == StimulusColor::White && downSeen_) {
        whitePresented_ = true;
        whiteFrameNumber_ = sample.frameNumber;
    } else if (sample.color == StimulusColor::Black && whitePresented_ &&
               sample.frameNumber > whiteFrameNumber_) {
        blackPresentedAfterWhite_ = true;
#if defined(SCREEN_LATENCY_TEST_SMOKE)
        currentAttemptSummary_.softwareSmokeTrace.blackTransitionAccepted = true;
#endif
    }
    trySealLocked(currentUptimeNs);
}

AttemptSnapshot StimulusState::snapshot() const {
    std::lock_guard<std::mutex> guard(mutex_);
    return AttemptSnapshot{
        phase_,
        failure_,
        generation_,
        acknowledgedSequence_,
        downSeen_,
        upSeen_,
        whitePresented_,
        blackPresentedAfterWhite_,
        inputIngressOpen_,
        readyForInputDrainLocked(),
        successfulFrames_,
        droppedDiagnosticEvents_,
    };
}

std::size_t StimulusState::diagnosticEventCount() const {
    std::lock_guard<std::mutex> guard(mutex_);
    return criticalDiagnosticEvents_.size() + frameDiagnosticEvents_.size();
}

std::string StimulusState::diagnostics() const {
    std::lock_guard<std::mutex> guard(mutex_);
    std::ostringstream output;
    output << "attempt generation=" << generation_
           << " sequence=" << acknowledgedSequence_
           << " fixture_lifecycle_generation=" << fixtureLifecycleGeneration_
           << " usb_session_generation=" << usbSessionGeneration_
           << " phase=" << phaseName(phase_)
           << " failure=" << failureName(failure_)
           << " ingress_open=" << (inputIngressOpen_ ? "true" : "false")
           << " frames=" << successfulFrames_
           << " dropped=" << droppedDiagnosticEvents_
           << " dropped_attempt_summaries=" << droppedAttemptSummaries_ << '\n';
    const auto appendEvents = [&output](const auto& events) {
      for (const DiagnosticRecord& event : events) {
        output << "generation=" << event.generation
               << " sequence=" << event.acknowledgedSequence;
        if (event.kind == DiagnosticKind::Input) {
            output << " input event_uptime_ns=" << event.eventTimeUptimeNs
                   << " received_at_uptime_ns=" << event.receivedAtUptimeNs
                   << " action=" << event.action
                   << " key=" << event.keyCode
                   << " device=" << event.deviceId
                   << " source=" << event.source
                   << " repeat=" << event.repeatCount
                   << " system=" << (event.fromSystem ? "true" : "false")
                   << " fixture=" << (event.associatedWithValidatedFixture ? "true" : "false")
                   << " accepted=" << (event.accepted ? "true" : "false");
        } else {
            const char* color = event.sampledColor == StimulusColor::White ? "white" : "black";
            const char* result = "error";
            switch (event.presentation) {
                case PresentOutcome::Success: result = "success"; break;
                case PresentOutcome::Suboptimal: result = "suboptimal"; break;
                case PresentOutcome::OutOfDate: result = "out-of-date"; break;
                case PresentOutcome::SurfaceLost: result = "surface-lost"; break;
                case PresentOutcome::Error: result = "error"; break;
            }
            output << " frame number=" << event.frameNumber
                   << " sample_uptime_ns=" << event.sampledAtUptimeNs
                   << " sampled_color=" << color
                   << " submit_call_uptime_ns=" << event.submissionCallUptimeNs
                   << " submitted=" << (event.submitted ? "true" : "false")
                   << " presentation=" << result;
        }
        output << '\n';
      }
    };
    appendEvents(criticalDiagnosticEvents_);
    appendEvents(frameDiagnosticEvents_);
    output << "critical_attempt_summaries dropped=" << droppedAttemptSummaries_ << '\n';
    for (const AttemptSummary& summary : retainedAttemptSummaries_) {
        appendSummaryLocked(output, summary);
    }
    appendSummaryLocked(output, currentAttemptSummary_);
    return output.str();
}

std::string StimulusState::criticalSummary() const {
    std::lock_guard<std::mutex> guard(mutex_);
    std::ostringstream output;
    output << "critical_attempt_summaries dropped=" << droppedAttemptSummaries_ << '\n';
    for (const AttemptSummary& summary : retainedAttemptSummaries_) {
        appendSummaryLocked(output, summary);
    }
    appendSummaryLocked(output, currentAttemptSummary_);
    return output.str();
}

#if defined(SCREEN_LATENCY_TEST_SMOKE)
void StimulusState::recordSoftwareSmokeTrace(std::uint64_t generation,
                                             SoftwareSmokeTraceStage stage,
                                             std::int64_t observedAtUptimeNs,
                                             std::uint64_t value,
                                             bool accepted) {
    std::lock_guard<std::mutex> guard(mutex_);
    if (generation == 0 || generation != generation_ ||
        generation != currentAttemptSummary_.generation || observedAtUptimeNs < 0) {
        return;
    }

    SoftwareSmokeTraceEvidence& trace = currentAttemptSummary_.softwareSmokeTrace;
    switch (stage) {
        case SoftwareSmokeTraceStage::InputReadinessAcknowledged:
            if (!trace.hasReadinessAcknowledgement) {
                trace.hasReadinessAcknowledgement = true;
                trace.readinessAcknowledgementUptimeNs = observedAtUptimeNs;
            }
            break;
        case SoftwareSmokeTraceStage::InputDrainReadyObserved:
            if (!trace.hasInputDrainReadyObservation) {
                trace.hasInputDrainReadyObservation = true;
                trace.inputDrainReadyObservedAtUptimeNs = observedAtUptimeNs;
            }
            break;
        case SoftwareSmokeTraceStage::InputDrainRequested:
            if (!trace.hasInputDrainRequest) {
                trace.hasInputDrainRequest = true;
                trace.inputDrainRequestedAtUptimeNs = observedAtUptimeNs;
                trace.inputDrainRequestAccepted = accepted;
            }
            break;
        case SoftwareSmokeTraceStage::InputDrainGenerationConsumed:
            if (!trace.hasDrainGenerationConsumption) {
                trace.hasDrainGenerationConsumption = true;
                trace.drainGenerationConsumedAtUptimeNs = observedAtUptimeNs;
            }
            break;
        case SoftwareSmokeTraceStage::InputEventsDrained:
            if (!trace.hasDrainedInputEvents) {
                trace.hasDrainedInputEvents = true;
                trace.inputDrainCompletedAtUptimeNs = observedAtUptimeNs;
                trace.drainedGamepadEventCount = value;
            }
            break;
        case SoftwareSmokeTraceStage::InputIngressClosed:
            if (!trace.hasInputIngressClose) {
                trace.hasInputIngressClose = true;
                trace.inputIngressClosedAtUptimeNs = observedAtUptimeNs;
                trace.inputIngressCloseSealed = accepted;
            }
            break;
        case SoftwareSmokeTraceStage::BlackFrameFlagObserved:
            if (!trace.hasBlackFrameFlagObservation) {
                trace.hasBlackFrameFlagObservation = true;
                trace.blackFrameFlagObservedAtUptimeNs = observedAtUptimeNs;
            }
            break;
    }
}
#endif

bool StimulusState::blackBaselinePresented() const {
    std::lock_guard<std::mutex> guard(mutex_);
    return blackBaselinePresented_;
}

bool StimulusState::isAttemptOpenLocked() const {
    return phase_ == AttemptPhase::AwaitingAcknowledgement || phase_ == AttemptPhase::Active ||
           phase_ == AttemptPhase::Reconciling;
}

bool StimulusState::readyForInputDrainLocked() const {
    return isAttemptOpenLocked() && usbSucceeded_ && acknowledgedSequence_ != 0 &&
           downSeen_ && upSeen_ && whitePresented_ && blackPresentedAfterWhite_;
}

bool StimulusState::expireReconciliationLocked(std::int64_t nowUptimeNs) {
    if (!usbSucceeded_ || reconciliationDeadlineUptimeNs_ == 0 || nowUptimeNs < 0 ||
        nowUptimeNs < reconciliationDeadlineUptimeNs_) {
        return false;
    }
    if (!downSeen_ || !upSeen_) {
        invalidateLocked(AttemptFailure::ReconciliationTimedOut);
    } else if (!whitePresented_) {
        invalidateLocked(AttemptFailure::MissingWhitePresentation);
    } else if (!blackPresentedAfterWhite_) {
        invalidateLocked(AttemptFailure::MissingBlackPresentation);
    } else {
        invalidateLocked(AttemptFailure::ReconciliationTimedOut);
    }
    return true;
}

void StimulusState::invalidateLocked(AttemptFailure failure,
                                     const LifecycleInvalidationContext& context) {
    if (!isAttemptOpenLocked()) return;
    if (failure == AttemptFailure::LifecycleChanged) {
        recordLifecycleInvalidationLocked(context);
    }
    phase_ = AttemptPhase::Invalid;
    failure_ = failure;
    inputIngressOpen_ = false;
    blackBaselinePresented_ = false;
    updateSummaryTerminalLocked();
}

void StimulusState::recordLifecycleInvalidationLocked(
    const LifecycleInvalidationContext& context) {
    auto& first = currentAttemptSummary_.firstLifecycleInvalidation;
    if (first.present || currentAttemptSummary_.generation == 0) return;
    first.present = true;
    first.origin = context.origin;
    first.uptimeNs = context.uptimeNs > 0 ? context.uptimeNs : monotonicUptimeNanos();
    first.attemptGeneration = generation_;
    first.swapchainGeneration = context.swapchainGeneration;
    first.hasVulkanResult = context.hasVulkanResult;
    first.vulkanResult = context.vulkanResult;
    first.hasFallbackVulkanResult = context.hasFallbackVulkanResult;
    first.fallbackVulkanResult = context.fallbackVulkanResult;
}

void StimulusState::trySealLocked(std::int64_t nowUptimeNs) {
    const std::int64_t currentUptimeNs = currentUptimeLocked(nowUptimeNs);
    if (currentUptimeNs < 0) {
        invalidateLocked(AttemptFailure::InvalidTimestamp);
        return;
    }
    if (expireReconciliationLocked(currentUptimeNs)) return;
    if (!readyForInputDrainLocked() || inputIngressOpen_) {
        return;
    }
    phase_ = AttemptPhase::Sealed;
    failure_ = AttemptFailure::None;
    updateSummaryTerminalLocked();
}

StimulusColor StimulusState::colorLocked() const {
    if (isAttemptOpenLocked() && downSeen_ && !upSeen_) return StimulusColor::White;
    return StimulusColor::Black;
}

void StimulusState::appendInputDiagnosticLocked(const NativeKeyEvent& event, bool accepted,
                                                std::int64_t receivedAtUptimeNs) {
    if (criticalDiagnosticEvents_.size() == kCriticalDiagnosticEventCapacity) {
        criticalDiagnosticEvents_.pop_front();
        ++droppedDiagnosticEvents_;
    }
    criticalDiagnosticEvents_.push_back(DiagnosticRecord{
        DiagnosticKind::Input,
        generation_,
        acknowledgedSequence_,
        event.eventTimeUptimeNs,
        receivedAtUptimeNs,
        event.action,
        event.keyCode,
        event.deviceId,
        event.source,
        event.repeatCount,
        event.fromSystem,
        event.associatedWithValidatedFixture,
        accepted,
        0,
        0,
        0,
        StimulusColor::Black,
        false,
        PresentOutcome::Error,
    });
    const DiagnosticRecord& record = criticalDiagnosticEvents_.back();
    if (record.generation != currentAttemptSummary_.generation) return;
    if (!accepted && !currentAttemptSummary_.hasRejectedInput) {
        currentAttemptSummary_.hasRejectedInput = true;
        currentAttemptSummary_.rejectedInput = record;
    } else if (accepted && record.action == kActionDown &&
               !currentAttemptSummary_.hasAcceptedDown) {
        currentAttemptSummary_.hasAcceptedDown = true;
        currentAttemptSummary_.acceptedDown = record;
    } else if (accepted && record.action == kActionUp &&
               !currentAttemptSummary_.hasAcceptedUp) {
        currentAttemptSummary_.hasAcceptedUp = true;
        currentAttemptSummary_.acceptedUp = record;
    }
}

void StimulusState::appendFrameDiagnosticLocked(const FrameSample& sample,
                                                 std::int64_t submissionCallUptimeNs,
                                                 bool submitted,
                                                 PresentOutcome presentation,
                                                 bool acceptedTransitionEvidence) {
    if (frameDiagnosticEvents_.size() == kDiagnosticEventCapacity) {
        frameDiagnosticEvents_.pop_front();
        ++droppedDiagnosticEvents_;
    }
    frameDiagnosticEvents_.push_back(DiagnosticRecord{
        DiagnosticKind::Frame,
        sample.attemptGeneration,
        acknowledgedSequence_,
        0,
        0,
        0,
        0,
        0,
        0,
        0,
        false,
        false,
        false,
        sample.frameNumber,
        sample.sampledAtUptimeNs,
        submissionCallUptimeNs,
        sample.color,
        submitted,
        presentation,
    });
    const DiagnosticRecord& record = frameDiagnosticEvents_.back();
    if (!acceptedTransitionEvidence ||
        record.generation != currentAttemptSummary_.generation || !submitted ||
        presentation != PresentOutcome::Success) return;
    if (record.sampledColor == StimulusColor::White && downSeen_ &&
        !currentAttemptSummary_.hasWhiteTransitionFrame) {
        currentAttemptSummary_.hasWhiteTransitionFrame = true;
        currentAttemptSummary_.whiteTransitionFrame = record;
    } else if (record.sampledColor == StimulusColor::Black && whitePresented_ &&
               record.frameNumber > whiteFrameNumber_ &&
               !currentAttemptSummary_.hasBlackTransitionFrame) {
        currentAttemptSummary_.hasBlackTransitionFrame = true;
        currentAttemptSummary_.blackTransitionFrame = record;
    }
}

void StimulusState::retainCurrentSummaryLocked() {
    if (currentAttemptSummary_.generation == 0) return;
    if (retainedAttemptSummaries_.size() == kRetainedAttemptSummaryCapacity) {
        retainedAttemptSummaries_.pop_front();
        ++droppedAttemptSummaries_;
    }
    retainedAttemptSummaries_.push_back(currentAttemptSummary_);
}

void StimulusState::updateSummaryTerminalLocked() {
    currentAttemptSummary_.phase = phase_;
    currentAttemptSummary_.failure = failure_;
    currentAttemptSummary_.acknowledgedSequence = acknowledgedSequence_;
    currentAttemptSummary_.terminal = phase_ == AttemptPhase::Sealed ||
                                      phase_ == AttemptPhase::Invalid;
}

void StimulusState::appendSummaryLocked(std::ostringstream& output,
                                        const AttemptSummary& summary) {
    if (summary.generation == 0) return;
    output << "attempt_summary_begin generation=" << summary.generation
           << " sequence=" << summary.acknowledgedSequence
           << " fixture_lifecycle_generation=" << summary.fixtureLifecycleGeneration
           << " usb_session_generation=" << summary.usbSessionGeneration
           << " phase=" << phaseName(summary.phase)
           << " failure=" << failureName(summary.failure)
           << " terminal=" << (summary.terminal ? "true" : "false") << '\n';
    const auto& invalidation = summary.firstLifecycleInvalidation;
    if (invalidation.present) {
        output << "summary_first_lifecycle_invalidation origin="
               << lifecycleInvalidationOriginName(invalidation.origin)
               << " uptime_ns=" << invalidation.uptimeNs
               << " attempt_generation=" << invalidation.attemptGeneration
               << " swapchain_generation=" << invalidation.swapchainGeneration
               << " vulkan_result=";
        if (invalidation.hasVulkanResult) {
            output << invalidation.vulkanResult;
        } else {
            output << "none";
        }
        output << " fallback_vulkan_result=";
        if (invalidation.hasFallbackVulkanResult) {
            output << invalidation.fallbackVulkanResult;
        } else {
            output << "none";
        }
        output << '\n';
    }
    if (summary.hasAcceptedDown) {
        const DiagnosticRecord& event = summary.acceptedDown;
        output << "summary_input_down event_uptime_ns=" << event.eventTimeUptimeNs
               << " received_at_uptime_ns=" << event.receivedAtUptimeNs
               << " device=" << event.deviceId << " source=" << event.source
               << " repeat=" << event.repeatCount
               << " from_system=" << (event.fromSystem ? "true" : "false")
               << " fixture_associated="
               << (event.associatedWithValidatedFixture ? "true" : "false") << '\n';
    }
    if (summary.hasAcceptedUp) {
        const DiagnosticRecord& event = summary.acceptedUp;
        output << "summary_input_up event_uptime_ns=" << event.eventTimeUptimeNs
               << " received_at_uptime_ns=" << event.receivedAtUptimeNs
               << " device=" << event.deviceId << " source=" << event.source
               << " repeat=" << event.repeatCount
               << " from_system=" << (event.fromSystem ? "true" : "false")
               << " fixture_associated="
               << (event.associatedWithValidatedFixture ? "true" : "false") << '\n';
    }
    if (summary.hasRejectedInput) {
        const DiagnosticRecord& event = summary.rejectedInput;
        output << "summary_input_rejected event_uptime_ns=" << event.eventTimeUptimeNs
               << " received_at_uptime_ns=" << event.receivedAtUptimeNs
               << " action=" << event.action << " key=" << event.keyCode
               << " device=" << event.deviceId << " source=" << event.source
               << " repeat=" << event.repeatCount
               << " from_system=" << (event.fromSystem ? "true" : "false")
               << " fixture_associated="
               << (event.associatedWithValidatedFixture ? "true" : "false") << '\n';
    }
    if (summary.hasWhiteTransitionFrame) {
        const DiagnosticRecord& frame = summary.whiteTransitionFrame;
        output << "summary_white_transition_frame number=" << frame.frameNumber
               << " sample_uptime_ns=" << frame.sampledAtUptimeNs
               << " submit_call_uptime_ns=" << frame.submissionCallUptimeNs << '\n';
    }
    if (summary.hasBlackTransitionFrame) {
        const DiagnosticRecord& frame = summary.blackTransitionFrame;
        output << "summary_black_transition_frame number=" << frame.frameNumber
               << " sample_uptime_ns=" << frame.sampledAtUptimeNs
               << " submit_call_uptime_ns=" << frame.submissionCallUptimeNs << '\n';
    }
#if defined(SCREEN_LATENCY_TEST_SMOKE)
    const SoftwareSmokeTraceEvidence& trace = summary.softwareSmokeTrace;
    if (trace.hasReadinessAcknowledgement || trace.hasInputDrainReadyObservation ||
        trace.hasInputDrainRequest || trace.hasDrainGenerationConsumption ||
        trace.hasDrainedInputEvents || trace.hasInputIngressClose ||
        trace.hasUsbCompletion || trace.hasBlackFrameResult ||
        trace.hasBlackFrameFlagObservation) {
        const auto appendTimestamp = [&output](bool present, std::int64_t value) {
            if (present) output << value;
            else output << "none";
        };
        const auto appendBoolean = [&output](bool present, bool value) {
            if (present) output << (value ? "true" : "false");
            else output << "none";
        };
        output << "summary_reconciliation_trace generation=" << summary.generation
               << " readiness_ack_uptime_ns=";
        appendTimestamp(trace.hasReadinessAcknowledgement,
                        trace.readinessAcknowledgementUptimeNs);
        output << " input_drain_ready_observed_uptime_ns=";
        appendTimestamp(trace.hasInputDrainReadyObservation,
                        trace.inputDrainReadyObservedAtUptimeNs);
        output << " usb_completion_uptime_ns=";
        appendTimestamp(trace.hasUsbCompletion, trace.usbCompletedAtUptimeNs);
        output << " usb_succeeded=";
        appendBoolean(trace.hasUsbCompletion, trace.usbCompletionSucceeded);
        output << " reconciliation_deadline_uptime_ns=";
        appendTimestamp(trace.hasReconciliationDeadline,
                        trace.reconciliationDeadlineUptimeNs);
        output << " input_drain_request_uptime_ns=";
        appendTimestamp(trace.hasInputDrainRequest, trace.inputDrainRequestedAtUptimeNs);
        output << " input_drain_request_accepted=";
        appendBoolean(trace.hasInputDrainRequest, trace.inputDrainRequestAccepted);
        output << " drain_generation_consumed_uptime_ns=";
        appendTimestamp(trace.hasDrainGenerationConsumption,
                        trace.drainGenerationConsumedAtUptimeNs);
        output << " drained_gamepad_events=";
        if (trace.hasDrainedInputEvents) output << trace.drainedGamepadEventCount;
        else output << "none";
        output << " input_drain_completed_uptime_ns=";
        appendTimestamp(trace.hasDrainedInputEvents, trace.inputDrainCompletedAtUptimeNs);
        output << " ingress_close_uptime_ns=";
        appendTimestamp(trace.hasInputIngressClose, trace.inputIngressClosedAtUptimeNs);
        output << " ingress_close_sealed=";
        appendBoolean(trace.hasInputIngressClose, trace.inputIngressCloseSealed);
        output << " black_frame_result_observed_uptime_ns=";
        appendTimestamp(trace.hasBlackFrameResult,
                        trace.blackFrameResultObservedAtUptimeNs);
        output << " black_frame_submitted=";
        appendBoolean(trace.hasBlackFrameResult, trace.blackFrameResultSubmitted);
        output << " black_frame_present_success=";
        appendBoolean(trace.hasBlackFrameResult, trace.blackFrameResultSuccessful);
        output << " black_transition_accepted=";
        appendBoolean(trace.hasBlackFrameResult, trace.blackTransitionAccepted);
        output << " black_flag_observed_uptime_ns=";
        appendTimestamp(trace.hasBlackFrameFlagObservation,
                        trace.blackFrameFlagObservedAtUptimeNs);
        output << '\n';
    }
#endif
    output << "summary_presentation_configuration_begin\n"
           << summary.presentationConfiguration
           << (summary.presentationConfiguration.empty() ||
                       summary.presentationConfiguration.back() == '\n'
                   ? ""
                   : "\n")
           << "summary_presentation_configuration_end\n"
           << "attempt_summary_end generation=" << summary.generation << '\n';
}

FrameCoordinator::FrameCoordinator(std::uint32_t frameSlotCount) : frameSlotCount_(frameSlotCount) {
    if (frameSlotCount_ != kFrameSlotCount) {
        throw std::invalid_argument("the approved renderer policy allows one frame in flight");
    }
}

PresentOutcome FrameCoordinator::draw(PresentationBackend& backend, StimulusState& state) {
    const auto invalidationContext = [&backend](LifecycleInvalidationOrigin origin,
                                                const PresentationOperationResult& result) {
        return LifecycleInvalidationContext{
            origin,
            screen_latency::monotonicUptimeNanos(),
            backend.swapchainGeneration(),
            result.hasVulkanResult,
            result.vulkanResult,
            result.hasFallbackVulkanResult,
            result.fallbackVulkanResult,
        };
    };

    const PresentationOperationResult waited = backend.waitForFrameSlot(currentFrameSlot_);
    if (waited.outcome != PresentOutcome::Success) {
        state.lifecycleChanged(
            invalidationContext(LifecycleInvalidationOrigin::FrameSlotWait, waited));
        return PresentOutcome::Error;
    }

    std::uint32_t imageIndex = 0;
    const PresentationOperationResult acquired = backend.acquire(currentFrameSlot_, &imageIndex);
    if (!isUsableAcquire(acquired.outcome)) {
        if (acquired.outcome == PresentOutcome::SurfaceLost ||
            acquired.outcome == PresentOutcome::OutOfDate ||
            acquired.outcome == PresentOutcome::Error) {
            state.lifecycleChanged(
                invalidationContext(LifecycleInvalidationOrigin::VulkanAcquire, acquired));
        }
        return acquired.outcome;
    }

    const bool acquireNeedsRecreation = acquired.outcome == PresentOutcome::Suboptimal;
    if (acquireNeedsRecreation) {
        state.lifecycleChanged(
            invalidationContext(LifecycleInvalidationOrigin::VulkanAcquire, acquired));
    }
    const FrameSample sample = state.sampleForFrame(backend.monotonicUptimeNanos());
    const PresentationOperationResult recorded =
        backend.record(currentFrameSlot_, imageIndex, sample.color);
    if (recorded.outcome != PresentOutcome::Success) {
        const LifecycleInvalidationContext context =
            invalidationContext(LifecycleInvalidationOrigin::VulkanRender, recorded);
        state.noteFrameResult(
            sample, 0, false, PresentOutcome::Error, context);
        state.lifecycleChanged(context);
        backend.retireAfterRecordFailure(currentFrameSlot_, imageIndex);
        return PresentOutcome::Error;
    }
    const std::int64_t submissionCallUptimeNs = backend.monotonicUptimeNanos();
    const PresentationOperationResult submitted =
        backend.submit(currentFrameSlot_, imageIndex);
    if (submitted.outcome != PresentOutcome::Success) {
        const LifecycleInvalidationContext context =
            invalidationContext(LifecycleInvalidationOrigin::VulkanSubmit, submitted);
        state.noteFrameResult(
            sample, submissionCallUptimeNs, false, PresentOutcome::Error, context);
        state.lifecycleChanged(context);
        backend.retireAfterSubmitFailure(currentFrameSlot_, imageIndex);
        return PresentOutcome::Error;
    }
    const PresentationOperationResult presented =
        backend.present(currentFrameSlot_, imageIndex);
    const std::int64_t resultObservedAtUptimeNs = backend.monotonicUptimeNanos();
    if (presented.outcome == PresentOutcome::Success) {
        state.noteFrameResult(sample, submissionCallUptimeNs, true, presented.outcome,
                              resultObservedAtUptimeNs);
    } else {
        const LifecycleInvalidationContext context =
            invalidationContext(LifecycleInvalidationOrigin::VulkanPresent, presented);
        state.noteFrameResult(
            sample, submissionCallUptimeNs, true, presented.outcome,
            resultObservedAtUptimeNs, context);
        state.lifecycleChanged(context);
    }
    currentFrameSlot_ = (currentFrameSlot_ + 1) % frameSlotCount_;
    return acquireNeedsRecreation && presented.outcome == PresentOutcome::Success
               ? PresentOutcome::Suboptimal
               : presented.outcome;
}

const char* phaseName(AttemptPhase phase) {
    switch (phase) {
        case AttemptPhase::Idle: return "idle";
        case AttemptPhase::AwaitingAcknowledgement: return "awaiting-acknowledgement";
        case AttemptPhase::Active: return "active";
        case AttemptPhase::Reconciling: return "reconciling";
        case AttemptPhase::Sealed: return "sealed";
        case AttemptPhase::Invalid: return "invalid";
    }
    return "unknown";
}

const char* failureName(AttemptFailure failure) {
    switch (failure) {
        case AttemptFailure::None: return "none";
        case AttemptFailure::InvalidInput: return "invalid-input";
        case AttemptFailure::DuplicateOrOutOfOrderInput: return "duplicate-or-out-of-order-input";
        case AttemptFailure::DeviceChanged: return "device-changed";
        case AttemptFailure::InvalidAcknowledgement: return "invalid-acknowledgement";
        case AttemptFailure::InvalidTimestamp: return "invalid-timestamp";
        case AttemptFailure::UsbFailed: return "usb-failed";
        case AttemptFailure::LifecycleChanged: return "lifecycle-changed";
        case AttemptFailure::MissingWhitePresentation: return "missing-white-presentation";
        case AttemptFailure::MissingBlackPresentation: return "missing-black-presentation";
        case AttemptFailure::ReconciliationTimedOut: return "reconciliation-timed-out";
        case AttemptFailure::InputDrainBeforeReady: return "input-drain-before-ready";
    }
    return "unknown";
}

const char* lifecycleInvalidationOriginName(LifecycleInvalidationOrigin origin) {
    switch (origin) {
        case LifecycleInvalidationOrigin::Unspecified: return "unspecified";
        case LifecycleInvalidationOrigin::AndroidInitWindowFailure:
            return "android-init-window-failure";
        case LifecycleInvalidationOrigin::AndroidTermWindow: return "android-term-window";
        case LifecycleInvalidationOrigin::AndroidWindowResized: return "android-window-resized";
        case LifecycleInvalidationOrigin::AndroidContentRectChanged:
            return "android-content-rect-changed";
        case LifecycleInvalidationOrigin::AndroidConfigChanged: return "android-config-changed";
        case LifecycleInvalidationOrigin::AndroidPause: return "android-pause";
        case LifecycleInvalidationOrigin::AndroidStop: return "android-stop";
        case LifecycleInvalidationOrigin::AndroidLostFocus: return "android-lost-focus";
        case LifecycleInvalidationOrigin::NativeRuntimeExit: return "native-runtime-exit";
        case LifecycleInvalidationOrigin::ExplicitJniInvalidation:
            return "explicit-jni-invalidation";
        case LifecycleInvalidationOrigin::ExplicitJniGenerationInvalidation:
            return "explicit-jni-generation-invalidation";
        case LifecycleInvalidationOrigin::SurfaceRecreationRequested:
            return "surface-recreation-requested";
        case LifecycleInvalidationOrigin::SurfaceRecreationFailed:
            return "surface-recreation-failed";
        case LifecycleInvalidationOrigin::FrameSlotWait: return "frame-slot-wait";
        case LifecycleInvalidationOrigin::VulkanAcquire: return "vulkan-acquire";
        case LifecycleInvalidationOrigin::VulkanRender: return "vulkan-render";
        case LifecycleInvalidationOrigin::VulkanSubmit: return "vulkan-submit";
        case LifecycleInvalidationOrigin::VulkanPresent: return "vulkan-present";
    }
    return "unknown";
}

}  // namespace screen_latency
