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
        std::unique_lock<std::mutex> guard(mutex_);
        runtimeCondition_.wait(guard, [this]() {
            return !runtimeActive_ || restartRequired_.load(std::memory_order_acquire);
        });
        if (restartRequired_.load(std::memory_order_acquire)) return false;
        runtimeActive_ = true;
        return true;
    }

    void releaseRuntime(RuntimeOwnerDisposition ownerDisposition) {
        {
            std::lock_guard<std::mutex> guard(mutex_);
            if (ownerDisposition == RuntimeOwnerDisposition::RetainedUnresolved) {
                restartRequired_.store(true, std::memory_order_release);
            }
            runtimeActive_ = false;
        }
        runtimeCondition_.notify_all();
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
