#pragma once

#include <atomic>
#include <condition_variable>
#include <mutex>
#include <utility>

namespace screen_latency {

enum class RuntimeOwnerDisposition {
    Released,
    RetainedUnresolved,
};

// One runtime owns the renderer at a time. Restart-required stays set until process exit.
class RendererProcessAdmission final {
public:
    bool enterRuntime() {
        return enterRuntimeWithHooks([]() {}, []() {});
    }

#if defined(SCREEN_LATENCY_TESTING)
    // Test hooks run under the admission lock at the actual contention and
    // ownership transitions, so concurrency regressions can be synchronized.
    template <typename OnContended, typename OnAdmitted>
    bool enterRuntimeForTest(OnContended&& onContended, OnAdmitted&& onAdmitted) {
        return enterRuntimeWithHooks(
            std::forward<OnContended>(onContended), std::forward<OnAdmitted>(onAdmitted));
    }

    template <typename OnReleased>
    void releaseRuntimeForTest(RuntimeOwnerDisposition ownerDisposition,
                               OnReleased&& onReleased) {
        releaseRuntimeWithHook(
            ownerDisposition, std::forward<OnReleased>(onReleased));
    }
#endif

    void releaseRuntime(RuntimeOwnerDisposition ownerDisposition) {
        releaseRuntimeWithHook(ownerDisposition, []() {});
    }

    void requireRestartRequired() {
        {
            std::lock_guard<std::mutex> guard(mutex_);
            restartRequired_.store(true, std::memory_order_release);
        }
        runtimeCondition_.notify_all();
    }

    bool restartRequired() const noexcept {
        return restartRequired_.load(std::memory_order_acquire);
    }

    const char* dispositionName() const noexcept {
        return restartRequired() ? "restart-required" : "available";
    }

    // Serializes arm admission with the permanent restart-required latch.
    template <typename ArmOperation>
    bool tryArmWhileAdmitted(ArmOperation&& operation) {
        std::lock_guard<std::mutex> guard(mutex_);
        if (!runtimeActive_ || restartRequired_.load(std::memory_order_acquire)) return false;
        return std::forward<ArmOperation>(operation)();
    }

private:
    template <typename OnContended, typename OnAdmitted>
    bool enterRuntimeWithHooks(OnContended&& onContended, OnAdmitted&& onAdmitted) {
        std::unique_lock<std::mutex> guard(mutex_);
        if (runtimeActive_ && !restartRequired_.load(std::memory_order_acquire)) {
            std::forward<OnContended>(onContended)();
        }
        runtimeCondition_.wait(guard, [this]() {
            return !runtimeActive_ || restartRequired_.load(std::memory_order_acquire);
        });
        if (restartRequired_.load(std::memory_order_acquire)) return false;
        runtimeActive_ = true;
        std::forward<OnAdmitted>(onAdmitted)();
        return true;
    }

    template <typename OnReleased>
    void releaseRuntimeWithHook(RuntimeOwnerDisposition ownerDisposition,
                                OnReleased&& onReleased) {
        {
            std::lock_guard<std::mutex> guard(mutex_);
            if (ownerDisposition == RuntimeOwnerDisposition::RetainedUnresolved) {
                restartRequired_.store(true, std::memory_order_release);
            }
            runtimeActive_ = false;
            std::forward<OnReleased>(onReleased)();
        }
        runtimeCondition_.notify_all();
    }
    mutable std::mutex mutex_;
    std::condition_variable runtimeCondition_;
    std::atomic<bool> restartRequired_{false};
    bool runtimeActive_ = false;
};

// The admission object must outlive Android Activity recreation and retained owners.
inline RendererProcessAdmission& rendererProcessAdmission() {
    static auto* admission = new RendererProcessAdmission();
    return *admission;
}

}  // namespace screen_latency
