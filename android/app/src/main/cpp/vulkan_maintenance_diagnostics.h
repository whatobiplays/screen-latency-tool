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

    void clear() noexcept {
        variant_.store(Variant::Unavailable, std::memory_order_release);
    }

    void publish(Variant variant) noexcept {
        variant_.store(variant, std::memory_order_release);
    }

    Variant snapshot() const noexcept {
        return variant_.load(std::memory_order_acquire);
    }

    bool enabled() const noexcept {
        return snapshot() != Variant::Unavailable;
    }

    const char* name() const noexcept {
        switch (snapshot()) {
            case Variant::Khr:
                return "VK_KHR_swapchain_maintenance1";
            case Variant::Ext:
                return "VK_EXT_swapchain_maintenance1";
            case Variant::Unavailable:
            default:
                return "unavailable";
        }
    }

  private:
    std::atomic<Variant> variant_{Variant::Unavailable};
};

}  // namespace screen_latency
