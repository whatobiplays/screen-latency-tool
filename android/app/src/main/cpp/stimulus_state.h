#pragma once

#include <cstdint>
#include <cstddef>
#include <deque>
#include <functional>
#include <mutex>
#include <sstream>
#include <string>

namespace screen_latency {

inline constexpr std::uint32_t kFrameSlotCount = 1;

enum class StimulusColor { Black, White };
enum class AttemptPhase { Idle, AwaitingAcknowledgement, Active, Reconciling, Sealed, Invalid };
enum class AttemptFailure {
    None,
    InvalidInput,
    DuplicateOrOutOfOrderInput,
    DeviceChanged,
    InvalidAcknowledgement,
    InvalidTimestamp,
    UsbFailed,
    LifecycleChanged,
    MissingWhitePresentation,
    MissingBlackPresentation,
    ReconciliationTimedOut,
    InputDrainBeforeReady,
};
enum class KeyAction { Down, Up, Other };
enum class PresentOutcome { Success, Suboptimal, OutOfDate, SurfaceLost, Error };

// Identifies the production boundary that invalidated an active measurement.
enum class LifecycleInvalidationOrigin {
    Unspecified,
    AndroidInitWindowFailure,
    AndroidTermWindow,
    AndroidWindowResized,
    AndroidContentRectChanged,
    AndroidConfigChanged,
    AndroidPause,
    AndroidStop,
    AndroidLostFocus,
    NativeRuntimeExit,
    ExplicitJniInvalidation,
    ExplicitJniGenerationInvalidation,
    SurfaceRecreationRequested,
    SurfaceRecreationFailed,
    FrameSlotWait,
    VulkanAcquire,
    VulkanRender,
    VulkanSubmit,
    VulkanPresent,
};

// Timestamps use the same monotonic nanosecond clock as GameActivity input.
struct LifecycleInvalidationContext {
    LifecycleInvalidationOrigin origin = LifecycleInvalidationOrigin::Unspecified;
    std::int64_t uptimeNs = 0;
    std::uint64_t swapchainGeneration = 0;
    bool hasVulkanResult = false;
    std::int32_t vulkanResult = 0;
    bool hasFallbackVulkanResult = false;
    std::int32_t fallbackVulkanResult = 0;
};

// The coordinator records the failed stage with its Vulkan result when available.
struct PresentationOperationResult {
    PresentOutcome outcome = PresentOutcome::Success;
    bool hasVulkanResult = false;
    std::int32_t vulkanResult = 0;
    bool hasFallbackVulkanResult = false;
    std::int32_t fallbackVulkanResult = 0;
};

std::int64_t monotonicUptimeNanos();
const char* lifecycleInvalidationOriginName(LifecycleInvalidationOrigin origin);

struct NativeKeyEvent {
    std::int64_t eventTimeUptimeNs;
    int action;
    int keyCode;
    int deviceId;
    int source;
    int repeatCount;
    bool fromSystem;
    bool associatedWithValidatedFixture;
};

struct FrameSample {
    std::uint64_t attemptGeneration;
    std::uint64_t frameNumber;
    std::int64_t sampledAtUptimeNs;
    StimulusColor color;
};

struct AttemptSnapshot {
    AttemptPhase phase;
    AttemptFailure failure;
    std::uint64_t generation;
    std::uint64_t acknowledgedSequence;
    bool downSeen;
    bool upSeen;
    bool whitePresented;
    bool blackPresentedAfterWhite;
    bool ingressOpen;
    bool readyForInputDrain;
    std::uint64_t successfulFrames;
    std::uint64_t droppedDiagnosticEvents;
};

#if defined(SCREEN_LATENCY_TEST_SMOKE)
enum class SoftwareSmokeTraceStage : int {
    InputReadinessAcknowledged = 1,
    InputDrainReadyObserved = 2,
    InputDrainRequested = 3,
    InputDrainGenerationConsumed = 4,
    InputEventsDrained = 5,
    InputIngressClosed = 6,
    BlackFrameFlagObserved = 7,
};
#endif

// GameActivity supplies eventTime in CLOCK_MONOTONIC nanoseconds. Keep that
// timestamp in its native unit for evidence; validate it against the same clock.
bool gameActivityEventTimeToUptimeNanos(std::int64_t eventTimeNs,
                                       std::int64_t currentUptimeNs,
                                       std::int64_t* eventTimeUptimeNs);

class StimulusState {
  public:
using UptimeClock = std::function<std::int64_t()>;

    static constexpr int kButtonAKeyCode = 96;
    static constexpr int kGamepadSource = 0x00000401;
    static constexpr int kJoystickSource = 0x01000010;
    static constexpr std::size_t kDiagnosticEventCapacity = 256;
    static constexpr std::size_t kCriticalDiagnosticEventCapacity = 16;
    static constexpr std::size_t kRetainedAttemptSummaryCapacity = 4;
    static constexpr std::size_t kAttemptConfigurationLimit = 1024;
    static constexpr std::int64_t kReconciliationWindowMs = 500;
    static constexpr std::int64_t kNanosecondsPerMillisecond = 1'000'000;
    static constexpr std::int64_t kReconciliationWindowNs =
        kReconciliationWindowMs * kNanosecondsPerMillisecond;

// Production supplies a monotonic clock. Host tests can inject a controlled clock.
explicit StimulusState(UptimeClock authoritativeClock = {});

    bool arm(std::uint64_t generation, std::int64_t armedAtUptimeNs, bool fifoReady,
             bool blackBaselinePresented,
             std::uint64_t fixtureLifecycleGeneration = 0,
             std::uint64_t usbSessionGeneration = 0,
             const std::string& presentationConfiguration = {});
    // Increasing generations keep a delayed drain from satisfying newer readiness.
    bool requestInputReadinessDrain(std::uint64_t generation);
    std::uint64_t pendingInputReadinessGeneration() const;
    bool acknowledgeInputReadinessAfterDrain(std::uint64_t generation);
    bool inputReadinessAcknowledged(std::uint64_t generation) const;
    // Accepted down and up edges must have strictly increasing monotonic timestamps after arming.
    void acceptInput(const NativeKeyEvent& event);
    void acceptInput(const NativeKeyEvent& event, std::int64_t receivedAtUptimeNs);
    bool acknowledge(std::uint64_t generation, std::uint64_t sequence,
                     std::int64_t nowUptimeNs);
    bool finishUsb(std::uint64_t generation, bool succeeded,
                   std::int64_t completedAtUptimeMs);
    bool closeInputIngressAfterDrain(std::uint64_t generation,
                                     std::int64_t nowUptimeNs);
    void invalidate(AttemptFailure failure,
                    const LifecycleInvalidationContext& context = {});
    bool invalidate(std::uint64_t generation, AttemptFailure failure,
                    const LifecycleInvalidationContext& context = {});
    // Revokes readiness and requires a newly presented black baseline before arming.
    void lifecycleChanged(const LifecycleInvalidationContext& context = {});
    void advanceTime(std::int64_t nowUptimeNs);

    // Check the fixed USB reconciliation deadline before selecting a frame color.
    FrameSample sampleForFrame(std::int64_t sampledAtUptimeNs);
    void noteFrameResult(const FrameSample& sample,
                         std::int64_t submissionCallUptimeNs,
                         bool submitted, PresentOutcome presentation,
                         const LifecycleInvalidationContext& context = {});
    // Keep call-start diagnostics separate from the time the presentation call returns.
    void noteFrameResult(const FrameSample& sample,
                         std::int64_t submissionCallUptimeNs,
                         bool submitted, PresentOutcome presentation,
                         std::int64_t resultObservedAtUptimeNs,
                         const LifecycleInvalidationContext& context = {});
    AttemptSnapshot snapshot() const;
    std::size_t diagnosticEventCount() const;
    std::string diagnostics() const;
    std::string criticalSummary() const;
#if defined(SCREEN_LATENCY_TEST_SMOKE)
    void recordSoftwareSmokeTrace(std::uint64_t generation,
                                  SoftwareSmokeTraceStage stage,
                                  std::int64_t observedAtUptimeNs,
                                  std::uint64_t value = 0,
                                  bool accepted = false);
#endif
    bool blackBaselinePresented() const;

  private:
    enum class DiagnosticKind { Input, Frame };
    struct DiagnosticRecord {
        DiagnosticKind kind;
        std::uint64_t generation;
        std::uint64_t acknowledgedSequence;
        std::int64_t eventTimeUptimeNs;
        std::int64_t receivedAtUptimeNs;
        int action;
        int keyCode;
        int deviceId;
        int source;
        int repeatCount;
        bool fromSystem;
        bool associatedWithValidatedFixture;
        bool accepted;
        std::uint64_t frameNumber;
        std::int64_t sampledAtUptimeNs;
        std::int64_t submissionCallUptimeNs;
        StimulusColor sampledColor;
        bool submitted;
        PresentOutcome presentation;
    };

#if defined(SCREEN_LATENCY_TEST_SMOKE)
    // Keeps the first timestamp for each smoke reconciliation stage in the bounded attempt summary.
    struct SoftwareSmokeTraceEvidence {
        bool hasReadinessAcknowledgement = false;
        std::int64_t readinessAcknowledgementUptimeNs = 0;
        bool hasInputDrainReadyObservation = false;
        std::int64_t inputDrainReadyObservedAtUptimeNs = 0;
        bool hasInputDrainRequest = false;
        std::int64_t inputDrainRequestedAtUptimeNs = 0;
        bool inputDrainRequestAccepted = false;
        bool hasDrainGenerationConsumption = false;
        std::int64_t drainGenerationConsumedAtUptimeNs = 0;
        bool hasDrainedInputEvents = false;
        std::int64_t inputDrainCompletedAtUptimeNs = 0;
        std::uint64_t drainedGamepadEventCount = 0;
        bool hasInputIngressClose = false;
        std::int64_t inputIngressClosedAtUptimeNs = 0;
        bool inputIngressCloseSealed = false;
        bool hasUsbCompletion = false;
        std::int64_t usbCompletedAtUptimeNs = 0;
        bool usbCompletionSucceeded = false;
        bool hasReconciliationDeadline = false;
        std::int64_t reconciliationDeadlineUptimeNs = 0;
        bool hasBlackFrameResult = false;
        std::int64_t blackFrameResultObservedAtUptimeNs = 0;
        bool blackFrameResultSubmitted = false;
        bool blackFrameResultSuccessful = false;
        bool blackTransitionAccepted = false;
        bool hasBlackFrameFlagObservation = false;
        std::int64_t blackFrameFlagObservedAtUptimeNs = 0;
    };
#endif

    struct AttemptSummary {
        struct LifecycleInvalidationEvidence {
            bool present = false;
            LifecycleInvalidationOrigin origin = LifecycleInvalidationOrigin::Unspecified;
            std::int64_t uptimeNs = 0;
            std::uint64_t attemptGeneration = 0;
            std::uint64_t swapchainGeneration = 0;
            bool hasVulkanResult = false;
            std::int32_t vulkanResult = 0;
        bool hasFallbackVulkanResult = false;
        std::int32_t fallbackVulkanResult = 0;
        };

        std::uint64_t generation = 0;
        std::uint64_t fixtureLifecycleGeneration = 0;
        std::uint64_t usbSessionGeneration = 0;
        std::uint64_t acknowledgedSequence = 0;
        AttemptPhase phase = AttemptPhase::Idle;
        AttemptFailure failure = AttemptFailure::None;
        bool terminal = false;
        bool hasAcceptedDown = false;
        bool hasAcceptedUp = false;
        bool hasRejectedInput = false;
        bool hasWhiteTransitionFrame = false;
        bool hasBlackTransitionFrame = false;
        DiagnosticRecord acceptedDown{};
        DiagnosticRecord acceptedUp{};
        DiagnosticRecord rejectedInput{};
        DiagnosticRecord whiteTransitionFrame{};
        DiagnosticRecord blackTransitionFrame{};
        // Later lifecycle callbacks must not replace the cause that invalidated this attempt.
        LifecycleInvalidationEvidence firstLifecycleInvalidation{};
        std::string presentationConfiguration;
#if defined(SCREEN_LATENCY_TEST_SMOKE)
        SoftwareSmokeTraceEvidence softwareSmokeTrace{};
#endif
    };

    bool isAttemptOpenLocked() const;
    bool readyForInputDrainLocked() const;
    std::int64_t currentUptimeLocked(std::int64_t observedAtUptimeNs) const;
    bool expireReconciliationLocked(std::int64_t nowUptimeNs);
    void invalidateLocked(AttemptFailure failure,
                          const LifecycleInvalidationContext& context = {});
    void recordLifecycleInvalidationLocked(const LifecycleInvalidationContext& context);
    void trySealLocked(std::int64_t nowUptimeNs);
    StimulusColor colorLocked() const;
    void appendInputDiagnosticLocked(const NativeKeyEvent& event, bool accepted,
                                     std::int64_t receivedAtUptimeNs);
    void appendFrameDiagnosticLocked(const FrameSample& sample,
                                     std::int64_t submissionCallUptimeNs,
                                     bool submitted, PresentOutcome presentation,
                                     bool acceptedTransitionEvidence);
    void retainCurrentSummaryLocked();
    void updateSummaryTerminalLocked();
    static void appendSummaryLocked(std::ostringstream& output,
                                    const AttemptSummary& summary);

    mutable std::mutex mutex_;
    UptimeClock authoritativeClock_;
    AttemptPhase phase_ = AttemptPhase::Idle;
    AttemptFailure failure_ = AttemptFailure::None;
    std::uint64_t generation_ = 0;
    std::uint64_t fixtureLifecycleGeneration_ = 0;
    std::uint64_t usbSessionGeneration_ = 0;
    std::uint64_t lastGeneration_ = 0;
    std::uint64_t lastReadinessGeneration_ = 0;
    std::uint64_t pendingInputReadinessGeneration_ = 0;
    std::uint64_t acknowledgedReadinessGeneration_ = 0;
    std::uint64_t acknowledgedSequence_ = 0;
    std::int64_t armedAtUptimeNs_ = 0;
    std::int64_t armedAtUptimeMs_ = 0;
    std::int64_t downAtUptimeNs_ = 0;
    std::int64_t reconciliationDeadlineUptimeNs_ = 0;
    int downDeviceId_ = 0;
    bool downSeen_ = false;
    bool upSeen_ = false;
    bool usbSucceeded_ = false;
    bool blackBaselinePresented_ = false;
    bool inputIngressOpen_ = false;
    bool whitePresented_ = false;
    bool blackPresentedAfterWhite_ = false;
    std::uint64_t whiteFrameNumber_ = 0;
    std::uint64_t frameNumber_ = 0;
    std::uint64_t successfulFrames_ = 0;
    std::uint64_t droppedDiagnosticEvents_ = 0;
    std::uint64_t droppedAttemptSummaries_ = 0;
    // Frame history may be truncated by load; compact input evidence is retained
    // separately so continuous rendering cannot evict press/release records.
    std::deque<DiagnosticRecord> criticalDiagnosticEvents_;
    std::deque<DiagnosticRecord> frameDiagnosticEvents_;
    std::deque<AttemptSummary> retainedAttemptSummaries_;
    AttemptSummary currentAttemptSummary_;
};

// Run the native input-queue drain before making readiness visible to Kotlin.
bool drainInputBeforeReadinessAcknowledgement(StimulusState& state,
                                             std::uint64_t generation,
                                             const std::function<void()>& drain);

class PresentationBackend {
  public:
    virtual ~PresentationBackend() = default;
    virtual PresentationOperationResult waitForFrameSlot(std::uint32_t frameSlot) = 0;
    virtual PresentationOperationResult acquire(std::uint32_t frameSlot,
                                                std::uint32_t* imageIndex) = 0;
    virtual PresentationOperationResult record(std::uint32_t frameSlot,
                                               std::uint32_t imageIndex,
                                               StimulusColor color) = 0;
    virtual void retireAfterRecordFailure(std::uint32_t frameSlot,
                                          std::uint32_t imageIndex) = 0;
    virtual PresentationOperationResult submit(std::uint32_t frameSlot,
                                               std::uint32_t imageIndex) = 0;
    virtual void retireAfterSubmitFailure(std::uint32_t frameSlot,
                                          std::uint32_t imageIndex) = 0;
    virtual PresentationOperationResult present(std::uint32_t frameSlot,
                                                std::uint32_t imageIndex) = 0;
    virtual std::int64_t monotonicUptimeNanos() const = 0;
    virtual std::uint64_t swapchainGeneration() const = 0;
};

class FrameCoordinator {
  public:
    explicit FrameCoordinator(std::uint32_t frameSlotCount = kFrameSlotCount);
    PresentOutcome draw(PresentationBackend& backend, StimulusState& state);
    std::uint32_t currentFrameSlot() const { return currentFrameSlot_; }

  private:
    std::uint32_t frameSlotCount_;
    std::uint32_t currentFrameSlot_ = 0;
};

const char* phaseName(AttemptPhase phase);
const char* failureName(AttemptFailure failure);

}  // namespace screen_latency
