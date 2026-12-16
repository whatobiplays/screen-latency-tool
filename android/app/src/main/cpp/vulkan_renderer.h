#pragma once

#include "stimulus_state.h"
#include "vulkan_maintenance_diagnostics.h"
#include "vulkan_retirement_policy.h"

#include <android/native_window.h>
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>
#ifndef VK_USE_PLATFORM_ANDROID_KHR
#define VK_USE_PLATFORM_ANDROID_KHR
#endif
#include <vulkan/vulkan.h>

namespace screen_latency {

class VulkanRenderer final : public PresentationBackend {
  public:
    explicit VulkanRenderer(StimulusState& stimulusState);
    ~VulkanRenderer();

    VulkanRenderer(const VulkanRenderer&) = delete;
    VulkanRenderer& operator=(const VulkanRenderer&) = delete;

    bool onWindowAvailable(ANativeWindow* window);
    void onWindowTerminated();
    void requestRecreation();
    void drawFrame();
    void shutdown();

    bool readyForArm() const;
    bool fifoReady() const;
    std::uint64_t renderedFrameCount() const;
    bool maintenancePresentFencesEnabled() const;
    const char* maintenanceVariant() const;
    std::string lastRetirementPath() const;
    std::string configurationDiagnostics() const;
    bool hasUnretiredResources() const;

    PresentationOperationResult waitForFrameSlot(std::uint32_t frameSlot) override;
    PresentationOperationResult acquire(std::uint32_t frameSlot,
                                        std::uint32_t* imageIndex) override;
    PresentationOperationResult record(std::uint32_t frameSlot, std::uint32_t imageIndex,
                                       StimulusColor color) override;
    void retireAfterRecordFailure(std::uint32_t frameSlot,
                                  std::uint32_t imageIndex) override;
    PresentationOperationResult submit(std::uint32_t frameSlot,
                                       std::uint32_t imageIndex) override;
    void retireAfterSubmitFailure(std::uint32_t frameSlot,
                                  std::uint32_t imageIndex) override;
    PresentationOperationResult present(std::uint32_t frameSlot,
                                        std::uint32_t imageIndex) override;
    std::int64_t monotonicUptimeNanos() const override;
    // Returns zero when no swapchain is active.
    std::uint64_t swapchainGeneration() const override;

  private:
    struct SwapchainResources;
    struct FrameSlot {
        VkSemaphore imageAvailable = VK_NULL_HANDLE;
        VkFence renderComplete = VK_NULL_HANDLE;
        VkFence imageAcquired = VK_NULL_HANDLE;
    };

    bool createInstance();
    bool createSurface();
    bool selectPhysicalDevice();
    bool createDevice();
    bool ensureDeviceForSurface();
    bool createFrameResources();
    bool createSwapchain(VkSwapchainKHR oldSwapchain,
                         std::unique_ptr<SwapchainResources>* created);
    bool recreateSwapchain();
    bool replaceSurface();
    bool createSwapchainResources(SwapchainResources* resources);
    void destroySwapchainResources(SwapchainResources* resources);
    void setRetirementPath(const char* path);
    bool waitForPresentFence(SwapchainResources& swapchain, std::uint32_t imageIndex,
                             VkResult* result = nullptr, bool* hasResult = nullptr);
    bool waitForSwapchainRetirement(std::uint64_t generation);
    bool releaseAcquiredImage(std::uint32_t frameSlot, std::uint32_t imageIndex);
    bool waitForDeviceIdleForRetirement(const char* operation,
                                        const char* failureRetirementPath);
    void failTerminal(const char* reason);
    void completePresentFence(SwapchainResources& swapchain, std::uint32_t imageIndex);
    void recoverAcquiredImage(std::uint32_t frameSlot, std::uint32_t imageIndex,
                              const char* terminalReason);
    bool initializeForWindow();
    bool teardownSurface(bool terminalTeardown);
    void destroyDeviceResources();
    bool chooseMaintenanceExtension();
    void publishActiveSwapchainGeneration();

    StimulusState& stimulusState_;
    ANativeWindow* window_ = nullptr;
    VkInstance instance_ = VK_NULL_HANDLE;
    VkPhysicalDevice physicalDevice_ = VK_NULL_HANDLE;
    VkDevice device_ = VK_NULL_HANDLE;
    VkSurfaceKHR surface_ = VK_NULL_HANDLE;
    VkQueue graphicsQueue_ = VK_NULL_HANDLE;
    VkQueue presentQueue_ = VK_NULL_HANDLE;
    std::uint32_t graphicsQueueFamily_ = 0;
    std::uint32_t presentQueueFamily_ = 0;
    std::uint32_t instanceApiVersion_ = VK_API_VERSION_1_0;
    VkCommandPool commandPool_ = VK_NULL_HANDLE;
    // The frame slot owns only submission synchronization; presentation waits
    // and render-finished semaphores belong to each swapchain image generation.
    FrameSlot frameSlots_[kFrameSlotCount];
    std::unique_ptr<SwapchainResources> activeSwapchain_;
    std::vector<std::unique_ptr<SwapchainResources>> retiredSwapchains_;
    FrameCoordinator frameCoordinator_{kFrameSlotCount};
    std::atomic<bool> ready_{false};
    std::atomic<bool> fifoReady_{false};
    std::atomic<std::uint64_t> renderedFrameCount_{0};
    bool windowRecreationPending_ = false;
    bool retirementWaitTimedOut_ = false;
    bool terminalFailure_ = false;
    SurfaceReplacementState surfaceReplacementState_;
    bool maintenancePresentFencesEnabled_ = false;
    bool maintenanceUsesKhrName_ = false;
    bool instanceMaintenanceKhrEnabled_ = false;
    bool instanceMaintenanceExtEnabled_ = false;
    bool properties2Enabled_ = false;
    bool surfaceCapabilities2Enabled_ = false;
    bool acquiredImageResourcesRetained_ = false;
    VulkanMaintenanceDiagnostics maintenanceDiagnostics_;
    std::uint64_t nextSwapchainGeneration_ = 0;
    // JNI may read this on the UI thread while GameActivity owns swapchain resources.
    std::atomic<std::uint64_t> activeSwapchainGeneration_{0};
    mutable std::mutex configurationMutex_;
    std::string configurationDiagnostics_ = "swapchain=not-created";
    std::string terminalFailureReason_ = "none";
    std::string retirementPath_ = "not-used";
};

}  // namespace screen_latency
