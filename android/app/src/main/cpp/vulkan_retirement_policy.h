#pragma once

#include "stimulus_state.h"

#include <cstdint>
#include <utility>

namespace screen_latency {

enum class DeviceIdleDisposition {
    Idle,
    DeviceLost,
    UnconfirmedFailure,
};

// Vulkan treats device-lost as success for resource-in-use checks. Other errors do not
// prove quiescence.
constexpr DeviceIdleDisposition classifyDeviceIdleResult(std::int32_t result,
                                                          std::int32_t successResult,
                                                          std::int32_t deviceLostResult) noexcept {
    if (result == successResult) return DeviceIdleDisposition::Idle;
    if (result == deviceLostResult) return DeviceIdleDisposition::DeviceLost;
    return DeviceIdleDisposition::UnconfirmedFailure;
}

constexpr bool permitsDeviceResourceRetirement(DeviceIdleDisposition disposition) noexcept {
    return disposition != DeviceIdleDisposition::UnconfirmedFailure;
}

constexpr bool isDeviceLostResult(std::int32_t result,
                                  std::int32_t deviceLostResult) noexcept {
    return result == deviceLostResult;
}

enum class AcquiredImageRecoveryPath {
    PresentBlackFallback,
    ReleaseWithoutPresent,
    RetainAndFail,
};

constexpr bool mayAttemptAcquiredImageRecovery(bool rendererTerminal) noexcept {
    return !rendererTerminal;
}

enum class PresentQueueDisposition {
    Enqueued,
    NotEnqueued,
    DeviceLost,
    Unknown,
};

constexpr PresentQueueDisposition classifyPresentQueueResult(
    std::int32_t result, std::int32_t successResult, std::int32_t suboptimalResult,
    std::int32_t outOfDateResult, std::int32_t surfaceLostResult,
    std::int32_t fullscreenExclusiveLostResult, std::int32_t presentTimingQueueFullResult,
    std::int32_t outOfHostMemoryResult, std::int32_t outOfDeviceMemoryResult,
    std::int32_t deviceLostResult) noexcept {
    if (result == deviceLostResult) return PresentQueueDisposition::DeviceLost;
    if (result == outOfHostMemoryResult || result == outOfDeviceMemoryResult) {
        return PresentQueueDisposition::NotEnqueued;
    }
    if (result == successResult || result == suboptimalResult || result == outOfDateResult ||
        result == surfaceLostResult || result == fullscreenExclusiveLostResult ||
        result == presentTimingQueueFullResult) {
        return PresentQueueDisposition::Enqueued;
    }
    return PresentQueueDisposition::Unknown;
}

enum class PresentRecoveryPath {
    WaitForPresentFence,
    CoreDeferredRetirement,
    RetainAcquiredImage,
    RetainUncertainPresentation,
};

constexpr PresentRecoveryPath choosePresentRecoveryPath(
    PresentQueueDisposition disposition, bool hasPresentFence) noexcept {
    switch (disposition) {
        case PresentQueueDisposition::Enqueued:
            return hasPresentFence ? PresentRecoveryPath::WaitForPresentFence
                                   : PresentRecoveryPath::CoreDeferredRetirement;
        case PresentQueueDisposition::NotEnqueued:
            return PresentRecoveryPath::RetainAcquiredImage;
        case PresentQueueDisposition::DeviceLost:
        case PresentQueueDisposition::Unknown:
            return PresentRecoveryPath::RetainUncertainPresentation;
    }
    return PresentRecoveryPath::RetainUncertainPresentation;
}

// Vulkan does not define an output handle after a failed create call. Read the
// output only after success so failed values can never become owned resources.
template <typename FenceHandle, typename ReadOutput>
FenceHandle takeFenceOutputOnSuccess(std::int32_t createResult,
                                     std::int32_t successResult,
                                     ReadOutput&& readOutput) {
    if (createResult != successResult) return FenceHandle{};
    return std::forward<ReadOutput>(readOutput)();
}

constexpr PresentationOperationResult maintenanceFenceFailureResult(
    std::int32_t fenceCreateResult,
    const PresentationOperationResult& fallbackPresentResult) noexcept {
    // Fence creation failure invalidates this frame; keep the queue result separately.
    return {PresentOutcome::Error, true, fenceCreateResult,
            fallbackPresentResult.hasVulkanResult,
            fallbackPresentResult.vulkanResult};
}

enum class PresentRetirementEvidence {
    EveryQueuedPresentHasFence,
    KnownQueuedPresentWithoutFence,
    UnknownQueueResult,
    PresentNotEnqueued,
    DeviceLost,
};

// Keep surface replacement required until Vulkan surface teardown succeeds.
class SurfaceReplacementState final {
  public:
    constexpr void requireReplacement() noexcept { required_ = true; }

    constexpr void onSurfaceTeardownResult(bool succeeded) noexcept {
        if (succeeded) required_ = false;
    }

    constexpr bool required() const noexcept { return required_; }

  private:
    bool required_ = false;
};

enum class SwapchainRecreationPath {
    PresentFenceRetirement,
    CoreDeferredRetirement,
    SurfaceReplacement,
    RetainAndFail,
};

constexpr SwapchainRecreationPath chooseSwapchainRecreationPath(
    bool maintenancePresentFencesAvailable, PresentRetirementEvidence evidence,
    std::uint32_t retiredGenerationCount, bool surfaceReplacementRequired = false) noexcept {
    if (evidence == PresentRetirementEvidence::UnknownQueueResult ||
        evidence == PresentRetirementEvidence::PresentNotEnqueued ||
        evidence == PresentRetirementEvidence::DeviceLost) {
        return SwapchainRecreationPath::RetainAndFail;
    }
    if (surfaceReplacementRequired || retiredGenerationCount >= 1) {
        return SwapchainRecreationPath::SurfaceReplacement;
    }
    return maintenancePresentFencesAvailable &&
                   evidence == PresentRetirementEvidence::EveryQueuedPresentHasFence
               ? SwapchainRecreationPath::PresentFenceRetirement
               : SwapchainRecreationPath::CoreDeferredRetirement;
}

constexpr bool coreDeferredRetirementProven(std::uint32_t firstPresentedImage,
                                            std::uint32_t acquiredImage,
                                            std::uint32_t noImage,
                                            bool acquisitionFenceSignaled) noexcept {
    return acquisitionFenceSignaled && firstPresentedImage != noImage &&
           firstPresentedImage == acquiredImage;
}

constexpr AcquiredImageRecoveryPath chooseAcquiredImageRecoveryPath(
    bool blackFallbackRecorded, bool blackFallbackSubmitted,
    bool maintenanceReleaseSupported) noexcept {
    if (blackFallbackRecorded && blackFallbackSubmitted) {
        return AcquiredImageRecoveryPath::PresentBlackFallback;
    }
    return maintenanceReleaseSupported
               ? AcquiredImageRecoveryPath::ReleaseWithoutPresent
               : AcquiredImageRecoveryPath::RetainAndFail;
}

}  // namespace screen_latency
