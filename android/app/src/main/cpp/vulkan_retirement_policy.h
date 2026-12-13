#pragma once

#include <cstdint>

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

enum class SwapchainRecreationPath {
    PresentFenceRetirement,
    CoreDeferredRetirement,
    SurfaceReplacement,
};

constexpr SwapchainRecreationPath chooseSwapchainRecreationPath(
    bool maintenancePresentFencesAvailable, bool presentResultUncertain,
    std::uint32_t retiredGenerationCount) noexcept {
    if (presentResultUncertain || retiredGenerationCount >= 1) {
        return SwapchainRecreationPath::SurfaceReplacement;
    }
    return maintenancePresentFencesAvailable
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
