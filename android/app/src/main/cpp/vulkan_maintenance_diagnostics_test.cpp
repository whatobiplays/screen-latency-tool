#include "vulkan_maintenance_diagnostics.h"

#include <atomic>
#include <cassert>
#include <cstring>
#include <thread>

using namespace screen_latency;

namespace {

bool isKnownName(const char* name) {
    return std::strcmp(name, "unavailable") == 0 ||
           std::strcmp(name, "VK_KHR_swapchain_maintenance1") == 0 ||
           std::strcmp(name, "VK_EXT_swapchain_maintenance1") == 0;
}

void testPublishedValues() {
    VulkanMaintenanceDiagnostics diagnostics;
    assert(!diagnostics.enabled());
    assert(std::strcmp(diagnostics.name(), "unavailable") == 0);

    diagnostics.publish(VulkanMaintenanceDiagnostics::Variant::Khr);
    assert(diagnostics.enabled());
    assert(std::strcmp(diagnostics.name(), "VK_KHR_swapchain_maintenance1") == 0);

    diagnostics.publish(VulkanMaintenanceDiagnostics::Variant::Ext);
    assert(diagnostics.enabled());
    assert(std::strcmp(diagnostics.name(), "VK_EXT_swapchain_maintenance1") == 0);

    diagnostics.clear();
    assert(!diagnostics.enabled());
    assert(std::strcmp(diagnostics.name(), "unavailable") == 0);
}

void testConcurrentPublication() {
    VulkanMaintenanceDiagnostics diagnostics;
    std::atomic<bool> started{false};
    std::atomic<bool> finished{false};
    std::atomic<bool> invalidName{false};

    std::thread publisher([&] {
        started.store(true, std::memory_order_release);
        for (int index = 0; index < 100'000; ++index) {
            switch (index % 3) {
                case 0:
                    diagnostics.publish(VulkanMaintenanceDiagnostics::Variant::Khr);
                    break;
                case 1:
                    diagnostics.publish(VulkanMaintenanceDiagnostics::Variant::Ext);
                    break;
                default:
                    diagnostics.clear();
                    break;
            }
        }
        finished.store(true, std::memory_order_release);
    });

    while (!started.load(std::memory_order_acquire)) {
    }
    do {
        if (!isKnownName(diagnostics.name())) {
            invalidName.store(true, std::memory_order_relaxed);
        }
    } while (!finished.load(std::memory_order_acquire));
    publisher.join();

    assert(!invalidName.load(std::memory_order_relaxed));
}

}  // namespace

int main() {
    testPublishedValues();
    testConcurrentPublication();
}
