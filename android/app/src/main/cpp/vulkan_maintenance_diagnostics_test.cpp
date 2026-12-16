#include "vulkan_maintenance_diagnostics.h"

#include <atomic>
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <mutex>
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
    std::atomic<bool> inconsistentSnapshot{false};
    std::atomic<bool> activeSampleObserved{false};
    std::mutex coordinationMutex;
    std::condition_variable coordinationChanged;
    bool campaignActive = false;
    bool publicationStarted = false;
    bool firstSampleTaken = false;
    bool finished = false;

    std::thread publisher([&] {
        diagnostics.publish(VulkanMaintenanceDiagnostics::Variant::Khr);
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
            if (index == 0) {
                {
                    std::lock_guard<std::mutex> guard(coordinationMutex);
                    campaignActive = true;
                    publicationStarted = true;
                }
                coordinationChanged.notify_all();
                std::unique_lock<std::mutex> lock(coordinationMutex);
                const bool readerSampledDuringPublication = coordinationChanged.wait_for(
                    lock, std::chrono::seconds(2), [&] { return firstSampleTaken; });
                if (!readerSampledDuringPublication) {
                    inconsistentSnapshot.store(true, std::memory_order_relaxed);
                }
            }
        }
        {
            std::lock_guard<std::mutex> guard(coordinationMutex);
            campaignActive = false;
            finished = true;
        }
        coordinationChanged.notify_all();
    });

    {
        std::unique_lock<std::mutex> lock(coordinationMutex);
        const bool started = coordinationChanged.wait_for(
            lock, std::chrono::seconds(2), [&] { return publicationStarted; });
        assert(started);
    }
    const auto sample = [&] {
        if (!isConsistentSnapshot(diagnostics.snapshot())) {
            inconsistentSnapshot.store(true, std::memory_order_relaxed);
        }
        std::lock_guard<std::mutex> guard(coordinationMutex);
        if (campaignActive) {
            activeSampleObserved.store(true, std::memory_order_relaxed);
            if (!firstSampleTaken) {
                firstSampleTaken = true;
                coordinationChanged.notify_all();
            }
        }
    };
    sample();
    while (true) {
        {
            std::unique_lock<std::mutex> lock(coordinationMutex);
            coordinationChanged.wait_for(lock, std::chrono::microseconds(50));
            if (finished) break;
        }
        sample();
    }
    publisher.join();

    assert(!inconsistentSnapshot.load(std::memory_order_relaxed));
    assert(activeSampleObserved.load(std::memory_order_relaxed));
}

}  // namespace

int main() {
    testPublishedValues();
    testKhrAndExtVariantSelection();
    testConcurrentPublication();
}
