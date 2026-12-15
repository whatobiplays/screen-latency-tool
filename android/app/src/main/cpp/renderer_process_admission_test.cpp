#include "renderer_process_admission.h"

#include <atomic>
#include <cassert>
#include <future>
#include <string>
#include <thread>

namespace {

void testPreliminaryWaitFailureAllowsAdmissionAfterCleanRetirement() {
    screen_latency::RendererProcessAdmission admission;
    std::atomic<int> activeRuntimeCount{0};
    std::atomic<int> maximumActiveRuntimeCount{0};
    bool rendererTerminalAfterWaitFailure = false;

    assert(admission.enterRuntime());
    activeRuntimeCount.fetch_add(1, std::memory_order_relaxed);
    rendererTerminalAfterWaitFailure = true;
    assert(!admission.tryArmWhileAdmitted([&]() {
        return !rendererTerminalAfterWaitFailure;
    }));
    assert(!admission.restartRequired());

    std::promise<void> secondRuntimeRequested;
    std::promise<bool> secondRuntimeEntered;
    std::thread secondRuntime([&]() {
        secondRuntimeRequested.set_value();
        const bool entered = admission.enterRuntime();
        if (entered) {
            const int active = activeRuntimeCount.fetch_add(1, std::memory_order_relaxed) + 1;
            int maximum = maximumActiveRuntimeCount.load(std::memory_order_relaxed);
            while (active > maximum &&
                   !maximumActiveRuntimeCount.compare_exchange_weak(
                       maximum, active, std::memory_order_relaxed)) {
            }
            secondRuntimeEntered.set_value(true);
            activeRuntimeCount.fetch_sub(1, std::memory_order_relaxed);
            admission.releaseRuntime(screen_latency::RuntimeOwnerDisposition::Released);
            return;
        }
        secondRuntimeEntered.set_value(false);
    });
    secondRuntimeRequested.get_future().wait();

    activeRuntimeCount.fetch_sub(1, std::memory_order_relaxed);
    admission.releaseRuntime(screen_latency::RuntimeOwnerDisposition::Released);
    assert(secondRuntimeEntered.get_future().get());
    secondRuntime.join();
    assert(maximumActiveRuntimeCount.load(std::memory_order_relaxed) <= 1);

    // A terminal renderer error with completed cleanup leaves process admission open.
    assert(!admission.restartRequired());
    assert(admission.enterRuntime());
    admission.releaseRuntime(screen_latency::RuntimeOwnerDisposition::Released);
}

void testRetainedUnresolvedOwnerLatchesAdmissionAndBoundsRuntimeOwnership() {
    screen_latency::RendererProcessAdmission admission;
    std::atomic<int> runtimeAllocations{0};
    const bool rendererTerminalAfterRetirementFailure = true;
    assert(admission.enterRuntime());
    runtimeAllocations.fetch_add(1, std::memory_order_relaxed);
    assert(!admission.tryArmWhileAdmitted([&]() {
        return !rendererTerminalAfterRetirementFailure;
    }));

    std::promise<void> secondRuntimeRequested;
    std::promise<bool> secondRuntimeEntered;
    std::thread secondRuntime([&]() {
        secondRuntimeRequested.set_value();
        const bool entered = admission.enterRuntime();
        if (entered) runtimeAllocations.fetch_add(1, std::memory_order_relaxed);
        secondRuntimeEntered.set_value(entered);
        if (entered) {
            admission.releaseRuntime(screen_latency::RuntimeOwnerDisposition::Released);
        }
    });
    secondRuntimeRequested.get_future().wait();

    assert(!admission.tryArmWhileAdmitted([]() { return false; }));
    admission.releaseRuntime(screen_latency::RuntimeOwnerDisposition::RetainedUnresolved);
    assert(!secondRuntimeEntered.get_future().get());
    secondRuntime.join();

    for (int attempt = 0; attempt < 8; ++attempt) {
        assert(!admission.enterRuntime());
        assert(!admission.tryArmWhileAdmitted([]() { return true; }));
    }
    assert(runtimeAllocations.load(std::memory_order_relaxed) == 1);
    assert(admission.dispositionName() == std::string("restart-required"));
}

}  // namespace

int main() {
    testPreliminaryWaitFailureAllowsAdmissionAfterCleanRetirement();
    testRetainedUnresolvedOwnerLatchesAdmissionAndBoundsRuntimeOwnership();
}
