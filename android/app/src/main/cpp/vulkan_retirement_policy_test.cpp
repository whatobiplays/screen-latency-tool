#include "vulkan_retirement_policy.h"

#include <cstdint>

int main() {
    using screen_latency::DeviceIdleDisposition;
    using screen_latency::classifyDeviceIdleResult;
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
    return 0;
}
