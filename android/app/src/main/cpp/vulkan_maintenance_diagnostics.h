#pragma once

#include <atomic>
#include <cstdint>

namespace screen_latency {

// Diagnostics may be read on the Java thread while the renderer selects a device.
// Publish one value so readers cannot observe a mixed extension name and enabled state.
class VulkanMaintenanceDiagnostics final {
  public:
    enum class Variant : std::uint8_t {
        Unavailable,
        Khr,
        Ext,
    };

    struct Snapshot final {
        Variant variant;

        bool enabled() const noexcept {
            return variant != Variant::Unavailable;
        }

        const char* name() const noexcept {
            switch (variant) {
                case Variant::Khr:
                    return "VK_KHR_swapchain_maintenance1";
                case Variant::Ext:
                    return "VK_EXT_swapchain_maintenance1";
                case Variant::Unavailable:
                default:
                    return "unavailable";
            }
        }
    };

    void clear() noexcept {
        variant_.store(Variant::Unavailable, std::memory_order_release);
    }

    void publish(Variant variant) noexcept {
        variant_.store(variant, std::memory_order_release);
    }

    Snapshot snapshot() const noexcept {
        return Snapshot{variant_.load(std::memory_order_acquire)};
    }

    bool enabled() const noexcept {
        return snapshot().enabled();
    }

    const char* name() const noexcept {
        return snapshot().name();
    }

  private:
    std::atomic<Variant> variant_{Variant::Unavailable};
};

constexpr VulkanMaintenanceDiagnostics::Variant selectMaintenanceVariant(
    bool khrVariantAvailable, bool extVariantAvailable, bool featureSupported) noexcept {
    if (!featureSupported) return VulkanMaintenanceDiagnostics::Variant::Unavailable;
    if (khrVariantAvailable) return VulkanMaintenanceDiagnostics::Variant::Khr;
    if (extVariantAvailable) return VulkanMaintenanceDiagnostics::Variant::Ext;
    return VulkanMaintenanceDiagnostics::Variant::Unavailable;
}

}  // namespace screen_latency
