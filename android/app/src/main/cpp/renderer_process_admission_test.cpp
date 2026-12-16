#include "renderer_process_admission.h"

#include <atomic>
#include <cassert>
#include <future>
#include <string>
#include <thread>

namespace {

void recordAdmission(std::atomic<int>& activeRuntimeCount,
                     std::atomic<int>& maximumActiveRuntimeCount) {
    const int active = activeRuntimeCount.fetch_add(1, std::memory_order_relaxed) + 1;
    int maximum = maximumActiveRuntimeCount.load(std::memory_order_relaxed);
    while (active > maximum &&
           !maximumActiveRuntimeCount.compare_exchange_weak(
               maximum, active, std::memory_order_relaxed)) {
    }
}

void testPreliminaryWaitFailureAllowsAdmissionAfterCleanRetirement() {
    screen_latency::RendererProcessAdmission admission;
    std::atomic<int> activeRuntimeCount{0};
    std::atomic<int> maximumActiveRuntimeCount{0};
    bool rendererTerminalAfterWaitFailure = false;

    assert(admission.enterRuntime());
    activeRuntimeCount.store(1, std::memory_order_relaxed);
    maximumActiveRuntimeCount.store(1, std::memory_order_relaxed);
    rendererTerminalAfterWaitFailure = true;
    assert(!admission.tryArmWhileAdmitted([&]() {
        return !rendererTerminalAfterWaitFailure;
    }));
    assert(!admission.restartRequired());

    std::promise<void> secondRuntimeContended;
    std::promise<bool> secondRuntimeEntered;
    std::promise<void> releaseSecondRuntime;
    auto releaseSecondRuntimeSignal = releaseSecondRuntime.get_future();
    std::thread secondRuntime([&]() {
        const bool entered = admission.enterRuntimeForTest(
            [&]() { secondRuntimeContended.set_value(); },
            [&]() { recordAdmission(activeRuntimeCount, maximumActiveRuntimeCount); });
        secondRuntimeEntered.set_value(entered);
        if (entered) {
            releaseSecondRuntimeSignal.wait();
            admission.releaseRuntimeForTest(
                screen_latency::RuntimeOwnerDisposition::Released,
                [&]() { activeRuntimeCount.fetch_sub(1, std::memory_order_relaxed); });
        }
    });

    // This signal is emitted from inside enterRuntime while the admission lock is
    // held, immediately before a contending runtime waits for the current owner.
    secondRuntimeContended.get_future().wait();
    admission.releaseRuntimeForTest(
        screen_latency::RuntimeOwnerDisposition::Released,
        [&]() { activeRuntimeCount.fetch_sub(1, std::memory_order_relaxed); });
    assert(secondRuntimeEntered.get_future().get());
    assert(activeRuntimeCount.load(std::memory_order_relaxed) == 1);
    releaseSecondRuntime.set_value();
    secondRuntime.join();
    assert(activeRuntimeCount.load(std::memory_order_relaxed) == 0);
    assert(maximumActiveRuntimeCount.load(std::memory_order_relaxed) == 1);

    // A terminal renderer error with completed cleanup leaves process admission open.
    assert(!admission.restartRequired());
    assert(admission.enterRuntime());
    admission.releaseRuntime(screen_latency::RuntimeOwnerDisposition::Released);
}

void testRetainedUnresolvedOwnerLatchesAdmissionAndBoundsRuntimeOwnership() {
    screen_latency::RendererProcessAdmission admission;
    std::atomic<int> activeRuntimeCount{0};
    std::atomic<int> maximumActiveRuntimeCount{0};
    std::atomic<int> runtimeAllocations{0};
    const bool rendererTerminalAfterRetirementFailure = true;
    assert(admission.enterRuntime());
    activeRuntimeCount.store(1, std::memory_order_relaxed);
    maximumActiveRuntimeCount.store(1, std::memory_order_relaxed);
    runtimeAllocations.fetch_add(1, std::memory_order_relaxed);
    assert(!admission.tryArmWhileAdmitted([&]() {
        return !rendererTerminalAfterRetirementFailure;
    }));

    std::promise<void> secondRuntimeContended;
    std::promise<bool> secondRuntimeEntered;
    std::thread secondRuntime([&]() {
        const bool entered = admission.enterRuntimeForTest(
            [&]() { secondRuntimeContended.set_value(); },
            [&]() {
                runtimeAllocations.fetch_add(1, std::memory_order_relaxed);
                recordAdmission(activeRuntimeCount, maximumActiveRuntimeCount);
            });
        secondRuntimeEntered.set_value(entered);
        if (entered) {
            admission.releaseRuntimeForTest(
                screen_latency::RuntimeOwnerDisposition::Released,
                [&]() { activeRuntimeCount.fetch_sub(1, std::memory_order_relaxed); });
        }
    });

    secondRuntimeContended.get_future().wait();
    assert(!admission.tryArmWhileAdmitted([]() { return false; }));
    admission.releaseRuntimeForTest(
        screen_latency::RuntimeOwnerDisposition::RetainedUnresolved,
        [&]() { activeRuntimeCount.fetch_sub(1, std::memory_order_relaxed); });
    assert(!secondRuntimeEntered.get_future().get());
    secondRuntime.join();

    for (int attempt = 0; attempt < 8; ++attempt) {
        assert(!admission.enterRuntime());
        assert(!admission.tryArmWhileAdmitted([]() { return true; }));
    }
    assert(runtimeAllocations.load(std::memory_order_relaxed) == 1);
    assert(maximumActiveRuntimeCount.load(std::memory_order_relaxed) == 1);
    assert(activeRuntimeCount.load(std::memory_order_relaxed) == 0);
    assert(admission.dispositionName() == std::string("restart-required"));
}

}  // namespace

int main() {
    testPreliminaryWaitFailureAllowsAdmissionAfterCleanRetirement();
    testRetainedUnresolvedOwnerLatchesAdmissionAndBoundsRuntimeOwnership();
}
