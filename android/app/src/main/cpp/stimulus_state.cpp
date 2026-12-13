#include "stimulus_state.h"

#include <sstream>
#include <stdexcept>
#include <limits>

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

bool gameActivityEventTimeToUptimeNanos(std::int64_t eventTimeNs,
                                        std::int64_t currentUptimeNs,
                                        std::int64_t* eventTimeUptimeNs) {
    if (eventTimeUptimeNs == nullptr || eventTimeNs < 0 || currentUptimeNs < 0 ||
        eventTimeNs > currentUptimeNs) return false;
    *eventTimeUptimeNs = eventTimeNs;
    return true;
}

bool StimulusState::arm(std::uint64_t generation, std::int64_t armedAtUptimeMs,
                        bool fifoReady, bool blackBaselinePresented,
                        std::uint64_t fixtureLifecycleGeneration,
                        std::uint64_t usbSessionGeneration) {
    std::lock_guard<std::mutex> guard(mutex_);
    if (generation == 0 || generation <= lastGeneration_ || armedAtUptimeMs < 0 || !fifoReady ||
        !blackBaselinePresented || !blackBaselinePresented_) {
        return false;
    }
    if (phase_ != AttemptPhase::Idle && phase_ != AttemptPhase::Sealed &&
        phase_ != AttemptPhase::Invalid) {
        return false;
    }

    phase_ = AttemptPhase::AwaitingAcknowledgement;
    failure_ = AttemptFailure::None;
    generation_ = generation;
    fixtureLifecycleGeneration_ = fixtureLifecycleGeneration;
    usbSessionGeneration_ = usbSessionGeneration;
    lastGeneration_ = generation;
    acknowledgedSequence_ = 0;
    armedAtUptimeMs_ = armedAtUptimeMs;
    downAtUptimeNs_ = 0;
    reconciliationDeadlineUptimeMs_ = 0;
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
    if (phase_ == AttemptPhase::Reconciling &&
        receivedAtUptimeNs / 1'000'000 >= reconciliationDeadlineUptimeMs_) {
        appendInputDiagnosticLocked(event, false, receivedAtUptimeNs);
        invalidateLocked(AttemptFailure::ReconciliationTimedOut);
        return;
    }

    const bool validSource = hasSource(event.source, kGamepadSource) ||
                             hasSource(event.source, kJoystickSource);
    const bool basicInputValid = event.eventTimeUptimeNs >= 0 &&
                                 event.eventTimeUptimeNs / 1'000'000 > armedAtUptimeMs_ &&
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
        if (event.eventTimeUptimeNs < downAtUptimeNs_) {
            appendInputDiagnosticLocked(event, false, receivedAtUptimeNs);
            invalidateLocked(AttemptFailure::DuplicateOrOutOfOrderInput);
            return;
        }
        appendInputDiagnosticLocked(event, true, receivedAtUptimeNs);
        upSeen_ = true;
        trySealLocked();
        return;
    }

    appendInputDiagnosticLocked(event, false, receivedAtUptimeNs);
    invalidateLocked(AttemptFailure::InvalidInput);
}

bool StimulusState::acknowledge(std::uint64_t generation, std::uint64_t sequence) {
    std::lock_guard<std::mutex> guard(mutex_);
    if (generation == 0 || generation != generation_) return false;
    if (sequence == 0 || !isAttemptOpenLocked()) {
        invalidateLocked(AttemptFailure::InvalidAcknowledgement);
        return false;
    }
    if (acknowledgedSequence_ != 0) {
        if (acknowledgedSequence_ == sequence) return true;
        invalidateLocked(AttemptFailure::InvalidAcknowledgement);
        return false;
    }
    acknowledgedSequence_ = sequence;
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
    trySealLocked();
    return true;
}

bool StimulusState::finishUsb(std::uint64_t generation, bool succeeded,
                              std::int64_t completedAtUptimeMs) {
    std::lock_guard<std::mutex> guard(mutex_);
    if (generation == 0 || generation != generation_ || !isAttemptOpenLocked()) return false;
    if (completedAtUptimeMs < armedAtUptimeMs_) {
        invalidateLocked(AttemptFailure::InvalidTimestamp);
        return false;
    }
    if (!succeeded) {
        invalidateLocked(AttemptFailure::UsbFailed);
        return false;
    }
    if (completedAtUptimeMs < 0 ||
        completedAtUptimeMs > std::numeric_limits<std::int64_t>::max() -
                                  kReconciliationWindowMs) {
        invalidateLocked(AttemptFailure::InvalidTimestamp);
        return false;
    }
    usbSucceeded_ = true;
    reconciliationDeadlineUptimeMs_ = completedAtUptimeMs + kReconciliationWindowMs;
    if (acknowledgedSequence_ != 0) phase_ = AttemptPhase::Reconciling;
    trySealLocked();
    return true;
}

bool StimulusState::closeInputIngressAfterDrain(std::uint64_t generation) {
    std::lock_guard<std::mutex> guard(mutex_);
    if (generation == 0 || generation != generation_) return false;
    if (!isAttemptOpenLocked()) return false;
    if (!readyForInputDrainLocked()) {
        invalidateLocked(AttemptFailure::InputDrainBeforeReady);
        return false;
    }
    inputIngressOpen_ = false;
    trySealLocked();
    return phase_ == AttemptPhase::Sealed;
}

void StimulusState::invalidate(AttemptFailure failure) {
    std::lock_guard<std::mutex> guard(mutex_);
    invalidateLocked(failure == AttemptFailure::None ? AttemptFailure::UsbFailed : failure);
}

bool StimulusState::invalidate(std::uint64_t generation, AttemptFailure failure) {
    std::lock_guard<std::mutex> guard(mutex_);
    if (generation == 0 || generation != generation_ ||
        (!isAttemptOpenLocked() && phase_ != AttemptPhase::Sealed)) {
        return false;
    }
    const AttemptFailure reason = failure == AttemptFailure::None
                                      ? AttemptFailure::LifecycleChanged
                                      : failure;
    if (phase_ == AttemptPhase::Sealed) {
        phase_ = AttemptPhase::Invalid;
        failure_ = reason;
        inputIngressOpen_ = false;
        blackBaselinePresented_ = false;
    } else {
        invalidateLocked(reason);
    }
    return true;
}

void StimulusState::lifecycleChanged() {
    std::lock_guard<std::mutex> guard(mutex_);
    invalidateLocked(AttemptFailure::LifecycleChanged);
    blackBaselinePresented_ = false;
}

void StimulusState::advanceTime(std::int64_t nowUptimeMs) {
    std::lock_guard<std::mutex> guard(mutex_);
    if (phase_ != AttemptPhase::Reconciling || reconciliationDeadlineUptimeMs_ == 0 ||
        nowUptimeMs < 0) return;
    trySealLocked();
    if (phase_ != AttemptPhase::Reconciling || nowUptimeMs < reconciliationDeadlineUptimeMs_) return;
    if (!downSeen_ || !upSeen_) {
        invalidateLocked(AttemptFailure::ReconciliationTimedOut);
    } else if (!whitePresented_) {
        invalidateLocked(AttemptFailure::MissingWhitePresentation);
    } else if (!blackPresentedAfterWhite_) {
        invalidateLocked(AttemptFailure::MissingBlackPresentation);
    } else if (inputIngressOpen_) {
        invalidateLocked(AttemptFailure::ReconciliationTimedOut);
    }
}

FrameSample StimulusState::sampleForFrame(std::int64_t sampledAtUptimeNs) {
    std::lock_guard<std::mutex> guard(mutex_);
    ++frameNumber_;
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
                                    bool submitted, PresentOutcome presentation) {
    std::lock_guard<std::mutex> guard(mutex_);
    if (sample.attemptGeneration != 0 && sample.attemptGeneration == generation_) {
        appendFrameDiagnosticLocked(sample, submissionCallUptimeNs, submitted, presentation);
    }
    if (!submitted || presentation != PresentOutcome::Success) {
        if (isAttemptOpenLocked()) invalidateLocked(AttemptFailure::LifecycleChanged);
        return;
    }
    if (sample.attemptGeneration == 0) {
        if (sample.color == StimulusColor::Black) blackBaselinePresented_ = true;
        return;
    }
    if (sample.attemptGeneration != generation_ || !isAttemptOpenLocked()) return;

    ++successfulFrames_;
    if (sample.color == StimulusColor::White && downSeen_) {
        whitePresented_ = true;
        whiteFrameNumber_ = sample.frameNumber;
    } else if (sample.color == StimulusColor::Black && whitePresented_ &&
               sample.frameNumber > whiteFrameNumber_) {
        blackPresentedAfterWhite_ = true;
    }
    trySealLocked();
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
           << " dropped=" << droppedDiagnosticEvents_ << '\n';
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
    return output.str();
}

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

void StimulusState::invalidateLocked(AttemptFailure failure) {
    if (!isAttemptOpenLocked()) return;
    phase_ = AttemptPhase::Invalid;
    failure_ = failure;
    inputIngressOpen_ = false;
    blackBaselinePresented_ = false;
}

void StimulusState::trySealLocked() {
    if (!readyForInputDrainLocked() || inputIngressOpen_) {
        return;
    }
    phase_ = AttemptPhase::Sealed;
    failure_ = AttemptFailure::None;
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
}

void StimulusState::appendFrameDiagnosticLocked(const FrameSample& sample,
                                                 std::int64_t submissionCallUptimeNs,
                                                 bool submitted,
                                                 PresentOutcome presentation) {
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
}

FrameCoordinator::FrameCoordinator(std::uint32_t frameSlotCount) : frameSlotCount_(frameSlotCount) {
    if (frameSlotCount_ != kFrameSlotCount) {
        throw std::invalid_argument("the approved renderer policy allows one frame in flight");
    }
}

PresentOutcome FrameCoordinator::draw(PresentationBackend& backend, StimulusState& state) {
    if (!backend.waitForFrameSlot(currentFrameSlot_)) {
        state.lifecycleChanged();
        return PresentOutcome::Error;
    }

    std::uint32_t imageIndex = 0;
    const PresentOutcome acquired = backend.acquire(currentFrameSlot_, &imageIndex);
    if (!isUsableAcquire(acquired)) {
        if (acquired == PresentOutcome::SurfaceLost || acquired == PresentOutcome::OutOfDate ||
            acquired == PresentOutcome::Error) {
            state.lifecycleChanged();
        }
        return acquired;
    }

    const bool acquireNeedsRecreation = acquired == PresentOutcome::Suboptimal;
    if (acquireNeedsRecreation) state.lifecycleChanged();
    const FrameSample sample = state.sampleForFrame(backend.monotonicUptimeNanos());
    if (!backend.record(currentFrameSlot_, imageIndex, sample.color)) {
        state.noteFrameResult(sample, 0, false, PresentOutcome::Error);
        state.lifecycleChanged();
        backend.retireAfterRecordFailure(currentFrameSlot_, imageIndex);
        return PresentOutcome::Error;
    }
    const std::int64_t submissionCallUptimeNs = backend.monotonicUptimeNanos();
    if (!backend.submit(currentFrameSlot_, imageIndex)) {
        state.noteFrameResult(sample, submissionCallUptimeNs, false, PresentOutcome::Error);
        state.lifecycleChanged();
        backend.retireAfterSubmitFailure(currentFrameSlot_, imageIndex);
        return PresentOutcome::Error;
    }
    const PresentOutcome presented = backend.present(currentFrameSlot_, imageIndex);
    state.noteFrameResult(sample, submissionCallUptimeNs, true, presented);
    if (presented != PresentOutcome::Success) state.lifecycleChanged();
    currentFrameSlot_ = (currentFrameSlot_ + 1) % frameSlotCount_;
    return acquireNeedsRecreation && presented == PresentOutcome::Success
               ? PresentOutcome::Suboptimal
               : presented;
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

}  // namespace screen_latency
