#include "vulkan_retirement_policy.h"

#include <cassert>
#include <cstdint>

int main() {
    using screen_latency::DeviceIdleDisposition;
    using screen_latency::AcquiredImageRecoveryPath;
    using screen_latency::PresentQueueDisposition;
    using screen_latency::PresentRecoveryPath;
    using screen_latency::PresentRetirementEvidence;
    using screen_latency::SurfaceReplacementState;
    using screen_latency::SwapchainRecreationPath;
    using screen_latency::classifyDeviceIdleResult;
    using screen_latency::chooseAcquiredImageRecoveryPath;
    using screen_latency::mayAttemptAcquiredImageRecovery;
    using screen_latency::chooseSwapchainRecreationPath;
    using screen_latency::coreDeferredRetirementProven;
    using screen_latency::isDeviceLostResult;
    using screen_latency::permitsDeviceResourceRetirement;
    using screen_latency::classifyPresentQueueResult;
    using screen_latency::choosePresentRecoveryPath;
    using screen_latency::maintenanceFenceFailureResult;
    using screen_latency::takeFenceOutputOnSuccess;

    constexpr std::int32_t kSuccess = 0;
    constexpr std::int32_t kSuboptimal = 1000001003;
    constexpr std::int32_t kDeviceLost = -4;
    constexpr std::int32_t kOtherFailure = -13;
    constexpr std::int32_t kOutOfDate = -1000001004;
    constexpr std::int32_t kSurfaceLost = -1000000000;
    constexpr std::int32_t kFullscreenExclusiveLost = -1000255000;
    constexpr std::int32_t kPresentTimingQueueFull = -1000208000;
    constexpr std::int32_t kOutOfHostMemory = -1;
    constexpr std::int32_t kOutOfDeviceMemory = -2;

    const auto presentDisposition = [&](std::int32_t result) {
        return classifyPresentQueueResult(
            result, kSuccess, kSuboptimal, kOutOfDate, kSurfaceLost,
            kFullscreenExclusiveLost, kPresentTimingQueueFull, kOutOfHostMemory,
            kOutOfDeviceMemory, kDeviceLost);
    };

    constexpr std::uint64_t kFailedFenceOutputSentinel = 0xF00D;
    std::uint64_t failedFenceOutput = kFailedFenceOutputSentinel;
    int failedFenceOutputReads = 0;
    const std::uint64_t failedCreateFence = takeFenceOutputOnSuccess<std::uint64_t>(
        kOutOfDeviceMemory, kSuccess, [&]() {
            ++failedFenceOutputReads;
            return failedFenceOutput;
        });
    assert(failedCreateFence == 0);
    assert(failedFenceOutputReads == 0);

    for (const std::int32_t fallbackResult : {
             kSuccess, kOutOfDate, kSurfaceLost, kOutOfHostMemory,
             kOutOfDeviceMemory, kOtherFailure, kDeviceLost}) {
        const PresentQueueDisposition disposition = presentDisposition(fallbackResult);
        const PresentRecoveryPath recovery =
            choosePresentRecoveryPath(disposition, failedCreateFence != 0);
        assert(recovery != PresentRecoveryPath::WaitForPresentFence);
        assert(failedCreateFence != kFailedFenceOutputSentinel);
        if (disposition == PresentQueueDisposition::Enqueued) {
            assert(recovery == PresentRecoveryPath::CoreDeferredRetirement);
        } else if (disposition == PresentQueueDisposition::NotEnqueued) {
            assert(recovery == PresentRecoveryPath::RetainAcquiredImage);
        } else {
            assert(recovery == PresentRecoveryPath::RetainUncertainPresentation);
        }
    }

    int successfulFenceOutputReads = 0;
    const std::uint64_t successfulFence = takeFenceOutputOnSuccess<std::uint64_t>(
        kSuccess, kSuccess, [&]() {
            ++successfulFenceOutputReads;
            return kFailedFenceOutputSentinel;
        });
    assert(successfulFence == kFailedFenceOutputSentinel);
    assert(successfulFenceOutputReads == 1);
    assert(choosePresentRecoveryPath(PresentQueueDisposition::Enqueued,
                                     successfulFence != 0) ==
           PresentRecoveryPath::WaitForPresentFence);

    if (presentDisposition(kSuccess) != PresentQueueDisposition::Enqueued ||
        presentDisposition(kSuboptimal) != PresentQueueDisposition::Enqueued ||
        presentDisposition(kOutOfDate) != PresentQueueDisposition::Enqueued ||
        presentDisposition(kSurfaceLost) != PresentQueueDisposition::Enqueued ||
        presentDisposition(kFullscreenExclusiveLost) != PresentQueueDisposition::Enqueued ||
        presentDisposition(kPresentTimingQueueFull) != PresentQueueDisposition::Enqueued ||
        presentDisposition(kOutOfHostMemory) != PresentQueueDisposition::NotEnqueued ||
        presentDisposition(kOutOfDeviceMemory) != PresentQueueDisposition::NotEnqueued ||
        presentDisposition(kDeviceLost) != PresentQueueDisposition::DeviceLost ||
        presentDisposition(kOtherFailure) != PresentQueueDisposition::Unknown) {
        return 1;
    }
    if (choosePresentRecoveryPath(PresentQueueDisposition::Enqueued, true) !=
            PresentRecoveryPath::WaitForPresentFence ||
        choosePresentRecoveryPath(PresentQueueDisposition::Enqueued, false) !=
            PresentRecoveryPath::CoreDeferredRetirement ||
        choosePresentRecoveryPath(PresentQueueDisposition::NotEnqueued, true) !=
            PresentRecoveryPath::RetainAcquiredImage ||
        choosePresentRecoveryPath(PresentQueueDisposition::Unknown, true) !=
            PresentRecoveryPath::RetainUncertainPresentation ||
        choosePresentRecoveryPath(PresentQueueDisposition::DeviceLost, false) !=
            PresentRecoveryPath::RetainUncertainPresentation) {
        return 1;
    }

    const DeviceIdleDisposition success =
        classifyDeviceIdleResult(kSuccess, kSuccess, kDeviceLost);
    const DeviceIdleDisposition deviceLost =
        classifyDeviceIdleResult(kDeviceLost, kSuccess, kDeviceLost);
    const DeviceIdleDisposition otherFailure =
        classifyDeviceIdleResult(kOtherFailure, kSuccess, kDeviceLost);

    if (success != DeviceIdleDisposition::Idle ||
        deviceLost != DeviceIdleDisposition::DeviceLost ||
        otherFailure != DeviceIdleDisposition::UnconfirmedFailure ||
        !permitsDeviceResourceRetirement(success) ||
        !permitsDeviceResourceRetirement(deviceLost) ||
        permitsDeviceResourceRetirement(otherFailure)) {
        return 1;
    }
if (!isDeviceLostResult(kDeviceLost, kDeviceLost) ||
    isDeviceLostResult(kOtherFailure, kDeviceLost)) {
    return 1;
}

for (const std::int32_t fallbackResult : {
         kSuccess, kOutOfDate, kSurfaceLost, kOutOfHostMemory, kOtherFailure,
         kDeviceLost}) {
    const auto measurementResult = maintenanceFenceFailureResult(
        kOutOfDeviceMemory,
        {screen_latency::PresentOutcome::Success, true, fallbackResult});
    assert(measurementResult.outcome == screen_latency::PresentOutcome::Error);
    assert(measurementResult.hasVulkanResult);
    assert(measurementResult.vulkanResult == kOutOfDeviceMemory);
    assert(measurementResult.hasFallbackVulkanResult);
    assert(measurementResult.fallbackVulkanResult == fallbackResult);
    const PresentQueueDisposition fallbackDisposition = presentDisposition(fallbackResult);
    const PresentRecoveryPath fallbackRecovery =
        choosePresentRecoveryPath(fallbackDisposition, false);
    if (fallbackResult == kSuccess || fallbackResult == kOutOfDate ||
        fallbackResult == kSurfaceLost) {
        assert(fallbackRecovery == PresentRecoveryPath::CoreDeferredRetirement);
    } else if (fallbackResult == kOutOfHostMemory) {
        assert(fallbackRecovery == PresentRecoveryPath::RetainAcquiredImage);
    } else {
        assert(fallbackRecovery == PresentRecoveryPath::RetainUncertainPresentation);
    }
}
    if (chooseAcquiredImageRecoveryPath(true, true, false) !=
            AcquiredImageRecoveryPath::PresentBlackFallback ||
        chooseAcquiredImageRecoveryPath(true, false, true) !=
            AcquiredImageRecoveryPath::ReleaseWithoutPresent ||
        chooseAcquiredImageRecoveryPath(false, false, false) !=
            AcquiredImageRecoveryPath::RetainAndFail) {
        return 1;
    }
    if (!mayAttemptAcquiredImageRecovery(false) ||
        mayAttemptAcquiredImageRecovery(true)) {
        return 1;
    }
    if (chooseSwapchainRecreationPath(true,
                                     PresentRetirementEvidence::EveryQueuedPresentHasFence, 0) !=
            SwapchainRecreationPath::PresentFenceRetirement ||
        chooseSwapchainRecreationPath(false,
                                     PresentRetirementEvidence::EveryQueuedPresentHasFence, 0) !=
            SwapchainRecreationPath::CoreDeferredRetirement ||
        chooseSwapchainRecreationPath(true,
                                     PresentRetirementEvidence::KnownQueuedPresentWithoutFence, 0) !=
            SwapchainRecreationPath::CoreDeferredRetirement ||
        chooseSwapchainRecreationPath(true,
                                     PresentRetirementEvidence::EveryQueuedPresentHasFence, 1) !=
            SwapchainRecreationPath::SurfaceReplacement ||
        chooseSwapchainRecreationPath(true,
                                     PresentRetirementEvidence::EveryQueuedPresentHasFence, 0,
                                     true) != SwapchainRecreationPath::SurfaceReplacement ||
        chooseSwapchainRecreationPath(true, PresentRetirementEvidence::UnknownQueueResult, 0) !=
            SwapchainRecreationPath::RetainAndFail ||
        chooseSwapchainRecreationPath(true, PresentRetirementEvidence::PresentNotEnqueued, 0) !=
            SwapchainRecreationPath::RetainAndFail ||
        chooseSwapchainRecreationPath(true, PresentRetirementEvidence::DeviceLost, 0) !=
            SwapchainRecreationPath::RetainAndFail ||
        !coreDeferredRetirementProven(2, 2, 0xffffffffu, true) ||
        coreDeferredRetirementProven(2, 2, 0xffffffffu, false) ||
        coreDeferredRetirementProven(0xffffffffu, 2, 0xffffffffu, true) ||
        coreDeferredRetirementProven(2, 1, 0xffffffffu, true)) {
        return 1;
    }

    SurfaceReplacementState surfaceReplacement;
    surfaceReplacement.requireReplacement();
    assert(chooseSwapchainRecreationPath(
               true, PresentRetirementEvidence::EveryQueuedPresentHasFence, 0,
               surfaceReplacement.required()) == SwapchainRecreationPath::SurfaceReplacement);

    // A failed Android surface teardown keeps the replacement requirement latched.
    surfaceReplacement.onSurfaceTeardownResult(false);
    assert(surfaceReplacement.required());
    assert(chooseSwapchainRecreationPath(
               true, PresentRetirementEvidence::EveryQueuedPresentHasFence, 0,
               surfaceReplacement.required()) == SwapchainRecreationPath::SurfaceReplacement);

    // Successful TERM_WINDOW teardown establishes the boundary for a fresh surface.
    surfaceReplacement.onSurfaceTeardownResult(true);
    assert(!surfaceReplacement.required());
    assert(chooseSwapchainRecreationPath(
               false, PresentRetirementEvidence::KnownQueuedPresentWithoutFence, 0,
               surfaceReplacement.required()) == SwapchainRecreationPath::CoreDeferredRetirement);

    // A later surface-loss event still selects replacement for the new generation.
    surfaceReplacement.requireReplacement();
    assert(chooseSwapchainRecreationPath(
               false, PresentRetirementEvidence::EveryQueuedPresentHasFence, 0,
               surfaceReplacement.required()) == SwapchainRecreationPath::SurfaceReplacement);
    return 0;
}
