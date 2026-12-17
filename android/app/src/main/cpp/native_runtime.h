#pragma once

#include "stimulus_state.h"
#include "vulkan_renderer.h"

#include <android/choreographer.h>
#include <game-activity/GameActivity.h>
#include <game-activity/native_app_glue/android_native_app_glue.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>

namespace screen_latency {

class NativeRuntime final : public std::enable_shared_from_this<NativeRuntime> {
  public:
    explicit NativeRuntime(android_app* app);
    void run();

    bool armAttempt(std::uint64_t generation, std::int64_t armedAtUptimeNs,
                    std::uint64_t fixtureLifecycleGeneration = 0,
                    std::uint64_t usbSessionGeneration = 0);
    bool acknowledgeSequence(std::uint64_t generation, std::uint64_t sequence);
    bool finishUsbAttempt(std::uint64_t generation, bool succeeded,
                          std::int64_t finishedAtUptimeMs);
    bool requestInputReadiness(std::uint64_t generation);
    bool inputReadinessAcknowledged(std::uint64_t generation) const;
    bool requestInputDrain(std::uint64_t generation);
    void recordSoftwareSmokeObservation(std::uint64_t generation, int stage,
                                        std::int64_t observedAtUptimeNs);
    void invalidateAttempt();
    bool invalidateAttemptForGeneration(std::uint64_t generation);
    AttemptSnapshot attemptSnapshot();
    std::string attemptDiagnostics() const;
    std::string attemptSummary() const;
    void setSoftwareSmokeMode(bool enabled);
    bool beginSoftwareSmoke(std::uint64_t generation, std::int64_t armedAtUptimeNs);
    bool acknowledgeSoftwareSmokeForTest();
    bool requestSurfaceRecreationForTest();
    std::uint64_t nativeInputEventCount() const;
    std::uint64_t softwareSmokeDownCount() const;
    std::uint64_t softwareSmokeUpCount() const;
    std::uint64_t successfulVulkanFrameCount() const;
    bool fifoReady() const;
    bool hasUnretiredRendererResources() const;

  private:
    static void handleAppCommand(android_app* app, std::int32_t command);
    static void onChoreographerFrame(long frameTimeNs, void* context);
    void handleCommand(std::int32_t command);
    void scheduleFrame();
    void processInputBuffer();
    void processKeyEvent(const GameActivityKeyEvent& event);
    bool associateWithFixture(const GameActivityKeyEvent& event);
    void notifyInputReadinessAcknowledged(std::uint64_t generation);
    void drawScheduledFrame();

    android_app* app_;
    StimulusState stimulusState_{[] { return monotonicUptimeNanos(); }};
    VulkanRenderer renderer_;
    AChoreographer* choreographer_ = nullptr;
    std::atomic<bool> framePending_{false};
    std::atomic<std::uint64_t> inputDrainGeneration_{0};
    std::atomic<bool> softwareSmokeMode_{false};
#if defined(SCREEN_LATENCY_TEST_SMOKE)
    std::atomic<std::uint64_t> inputReadinessAcknowledgedGenerationForSmoke_{0};
    std::atomic<std::int64_t> inputReadinessAcknowledgedAtUptimeNsForSmoke_{0};
    std::atomic<bool> surfaceRecreationRequestedForTest_{false};
#endif
    std::atomic<std::uint64_t> nativeInputEventCount_{0};
    std::atomic<std::uint64_t> softwareSmokeDownCount_{0};
    std::atomic<std::uint64_t> softwareSmokeUpCount_{0};
    bool foreground_ = false;
    jmethodID associateGamepadMethod_ = nullptr;
    jmethodID inputReadinessAcknowledgedMethod_ = nullptr;
};

std::shared_ptr<NativeRuntime> activeRuntime();
void publishRuntime(std::shared_ptr<NativeRuntime> runtime);
void setSoftwareSmokeRequested(bool enabled);
bool softwareSmokeRequested();

}  // namespace screen_latency
