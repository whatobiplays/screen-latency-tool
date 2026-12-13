#include "vulkan_maintenance_diagnostics.h"

#include <atomic>
#include <cassert>
#include <cstring>
#include <thread>

using namespace screen_latency;

namespace {

bool isConsistentSnapshot(const VulkanMaintenanceDiagnostics::Snapshot& snapshot) {
    switch (snapshot.variant) {
        case VulkanMaintenanceDiagnostics::Variant::Unavailable:
            return !snapshot.enabled() && std::strcmp(snapshot.name(), "unavailable") == 0;
        case VulkanMaintenanceDiagnostics::Variant::Khr:
            return snapshot.enabled() &&
                   std::strcmp(snapshot.name(), "VK_KHR_swapchain_maintenance1") == 0;
        case VulkanMaintenanceDiagnostics::Variant::Ext:
            return snapshot.enabled() &&
                   std::strcmp(snapshot.name(), "VK_EXT_swapchain_maintenance1") == 0;
    }
    return false;
}

void testPublishedValues() {
    VulkanMaintenanceDiagnostics diagnostics;
    auto snapshot = diagnostics.snapshot();
    assert(isConsistentSnapshot(snapshot));

    diagnostics.publish(VulkanMaintenanceDiagnostics::Variant::Khr);
    snapshot = diagnostics.snapshot();
    assert(isConsistentSnapshot(snapshot));

    diagnostics.publish(VulkanMaintenanceDiagnostics::Variant::Ext);
    snapshot = diagnostics.snapshot();
    assert(isConsistentSnapshot(snapshot));

    diagnostics.clear();
    snapshot = diagnostics.snapshot();
    assert(isConsistentSnapshot(snapshot));
}

void testKhrAndExtVariantSelection() {
    assert(selectMaintenanceVariant(true, false, true) ==
           VulkanMaintenanceDiagnostics::Variant::Khr);
    assert(selectMaintenanceVariant(false, true, true) ==
           VulkanMaintenanceDiagnostics::Variant::Ext);
    assert(selectMaintenanceVariant(true, true, true) ==
           VulkanMaintenanceDiagnostics::Variant::Khr);
    assert(selectMaintenanceVariant(false, false, true) ==
           VulkanMaintenanceDiagnostics::Variant::Unavailable);
    assert(selectMaintenanceVariant(true, true, false) ==
           VulkanMaintenanceDiagnostics::Variant::Unavailable);
}

void testConcurrentPublication() {
    VulkanMaintenanceDiagnostics diagnostics;
    std::atomic<bool> started{false};
    std::atomic<bool> finished{false};
    std::atomic<bool> inconsistentSnapshot{false};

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
        if (!isConsistentSnapshot(diagnostics.snapshot())) {
            inconsistentSnapshot.store(true, std::memory_order_relaxed);
        }
    } while (!finished.load(std::memory_order_acquire));
    publisher.join();

    assert(!inconsistentSnapshot.load(std::memory_order_relaxed));
}

}  // namespace

int main() {
    testPublishedValues();
    testKhrAndExtVariantSelection();
    testConcurrentPublication();
}
