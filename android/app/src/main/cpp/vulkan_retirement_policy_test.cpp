#include "vulkan_retirement_policy.h"

#include <cstdint>

int main() {
    using screen_latency::DeviceIdleDisposition;
    using screen_latency::AcquiredImageRecoveryPath;
    using screen_latency::SwapchainRecreationPath;
    using screen_latency::classifyDeviceIdleResult;
    using screen_latency::chooseAcquiredImageRecoveryPath;
    using screen_latency::mayAttemptAcquiredImageRecovery;
    using screen_latency::chooseSwapchainRecreationPath;
    using screen_latency::coreDeferredRetirementProven;
using screen_latency::isDeviceLostResult;
    using screen_latency::permitsDeviceResourceRetirement;

    constexpr std::int32_t kSuccess = 0;
    constexpr std::int32_t kDeviceLost = -4;
    constexpr std::int32_t kOtherFailure = -1;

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
    if (chooseSwapchainRecreationPath(true, false, 0) !=
            SwapchainRecreationPath::PresentFenceRetirement ||
        chooseSwapchainRecreationPath(false, false, 0) !=
            SwapchainRecreationPath::CoreDeferredRetirement ||
        chooseSwapchainRecreationPath(false, false, 1) !=
            SwapchainRecreationPath::SurfaceReplacement ||
        chooseSwapchainRecreationPath(true, true, 0) !=
            SwapchainRecreationPath::SurfaceReplacement ||
        !coreDeferredRetirementProven(2, 2, 0xffffffffu, true) ||
        coreDeferredRetirementProven(2, 2, 0xffffffffu, false) ||
        coreDeferredRetirementProven(0xffffffffu, 2, 0xffffffffu, true) ||
        coreDeferredRetirementProven(2, 1, 0xffffffffu, true)) {
        return 1;
    }
    return 0;
}
