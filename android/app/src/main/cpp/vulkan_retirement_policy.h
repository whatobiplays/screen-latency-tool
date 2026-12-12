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

}  // namespace screen_latency
