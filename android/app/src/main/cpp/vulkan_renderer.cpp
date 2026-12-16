#include "vulkan_renderer.h"
#include "vulkan_retirement_policy.h"
#include "renderer_process_admission.h"

#include <android/log.h>
#include <android/native_window.h>

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <limits>
#include <sstream>
#include <string>
#include <utility>

namespace screen_latency {
namespace {

constexpr char kLogTag[] = "ScreenLatencyVulkan";
constexpr const char* kSwapchainExtension = VK_KHR_SWAPCHAIN_EXTENSION_NAME;
constexpr const char* kMaintenanceKhrExtension = "VK_KHR_swapchain_maintenance1";
constexpr const char* kMaintenanceExtExtension = VK_EXT_SWAPCHAIN_MAINTENANCE_1_EXTENSION_NAME;
constexpr const char* kProperties2KhrExtension = "VK_KHR_get_physical_device_properties2";
constexpr const char* kSurfaceCapabilities2Extension = "VK_KHR_get_surface_capabilities2";
constexpr const char* kSurfaceMaintenanceKhrExtension = "VK_KHR_surface_maintenance1";
constexpr const char* kSurfaceMaintenanceExtExtension = "VK_EXT_surface_maintenance1";
constexpr std::uint64_t kFenceWaitTimeoutNs = 1'000'000'000;
// The pinned NDK header does not declare VK_EXT_present_timing's VkResult.
constexpr std::int32_t kPresentTimingQueueFullResult = -1000208000;

void logError(const char* operation, VkResult result) {
    __android_log_print(ANDROID_LOG_ERROR, kLogTag, "%s failed with VkResult %d", operation,
                        static_cast<int>(result));
}

bool hasExtension(const std::vector<VkExtensionProperties>& extensions, const char* name) {
    return std::any_of(extensions.begin(), extensions.end(), [name](const auto& extension) {
        return std::strcmp(extension.extensionName, name) == 0;
    });
}

bool containsFlag(VkFlags supported, VkFlags candidate) {
    return (supported & candidate) == candidate;
}

}  // namespace

struct VulkanRenderer::SwapchainResources {
    VkSwapchainKHR handle = VK_NULL_HANDLE;
    VkFormat format = VK_FORMAT_UNDEFINED;
    VkColorSpaceKHR colorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
    VkExtent2D extent{};
    VkRenderPass renderPass = VK_NULL_HANDLE;
    std::vector<VkImage> images;
    std::vector<VkImageView> imageViews;
    std::vector<VkFramebuffer> framebuffers;
    std::vector<VkCommandBuffer> commandBuffers;
    std::vector<VkSemaphore> renderComplete;
    std::vector<VkFence> presentComplete;
    std::vector<bool> presentCompletionUnknown;
    PresentRetirementEvidence retirementEvidence =
        PresentRetirementEvidence::EveryQueuedPresentHasFence;
    std::uint64_t generation = 0;
    std::uint32_t firstPresentedImage = std::numeric_limits<std::uint32_t>::max();
    bool commandBuffersAllocated = false;
};

VulkanRenderer::VulkanRenderer(StimulusState& stimulusState) : stimulusState_(stimulusState) {}

VulkanRenderer::~VulkanRenderer() {
    shutdown();
}

bool VulkanRenderer::onWindowAvailable(ANativeWindow* window) {
    if (window == nullptr || terminalFailure_ ||
        rendererProcessAdmission().restartRequired()) return false;
    if (window_ == window && surface_ != VK_NULL_HANDLE && activeSwapchain_ != nullptr) return true;
    if (window_ != nullptr) {
        if (!teardownSurface(false)) return false;
        ANativeWindow_release(window_);
        window_ = nullptr;
    }
    ANativeWindow_acquire(window);
    window_ = window;
    return initializeForWindow();
}

void VulkanRenderer::onWindowTerminated() {
    ready_.store(false, std::memory_order_release);
    fifoReady_.store(false, std::memory_order_release);
    if (!teardownSurface(false)) return;
    if (window_ != nullptr) {
        ANativeWindow_release(window_);
        window_ = nullptr;
    }
}

void VulkanRenderer::requestRecreation() {
    windowRecreationPending_ = true;
    ready_.store(false, std::memory_order_release);
    fifoReady_.store(false, std::memory_order_release);
    stimulusState_.lifecycleChanged({
        LifecycleInvalidationOrigin::SurfaceRecreationRequested,
        monotonicUptimeNanos(),
        swapchainGeneration(),
        false,
        0,
    });
}

void VulkanRenderer::drawFrame() {
    if (terminalFailure_ || rendererProcessAdmission().restartRequired() ||
        window_ == nullptr || device_ == VK_NULL_HANDLE ||
        surface_ == VK_NULL_HANDLE) {
        return;
    }
    if (windowRecreationPending_) {
        windowRecreationPending_ = false;
        if (!recreateSwapchain()) {
            ready_.store(false, std::memory_order_release);
            if (retirementWaitTimedOut_) {
                retirementWaitTimedOut_ = false;
                windowRecreationPending_ = true;
            }
            return;
        }
    }
    if (!activeSwapchain_) return;

    const PresentOutcome outcome = frameCoordinator_.draw(*this, stimulusState_);
    if (terminalFailure_) return;
    stimulusState_.advanceTime(monotonicUptimeNanos());
    if (retirementWaitTimedOut_) {
        retirementWaitTimedOut_ = false;
        ready_.store(false, std::memory_order_release);
        fifoReady_.store(false, std::memory_order_release);
        windowRecreationPending_ = true;
        return;
    }
    if (outcome == PresentOutcome::Success) {
        renderedFrameCount_.fetch_add(1, std::memory_order_relaxed);
    } else if (outcome == PresentOutcome::OutOfDate || outcome == PresentOutcome::SurfaceLost ||
               outcome == PresentOutcome::Suboptimal) {
        requestRecreation();
    } else if (outcome == PresentOutcome::Error) {
        requestRecreation();
    }
}

void VulkanRenderer::shutdown() {
    ready_.store(false, std::memory_order_release);
    fifoReady_.store(false, std::memory_order_release);
    if (!teardownSurface(true)) return;
    destroyDeviceResources();
    if (instance_ != VK_NULL_HANDLE) {
        vkDestroyInstance(instance_, nullptr);
        instance_ = VK_NULL_HANDLE;
        physicalDevice_ = VK_NULL_HANDLE;
    }
    if (window_ != nullptr) {
        ANativeWindow_release(window_);
        window_ = nullptr;
    }
}

bool VulkanRenderer::readyForArm() const {
    return !rendererProcessAdmission().restartRequired() &&
           ready_.load(std::memory_order_acquire) && fifoReady() &&
           renderedFrameCount() > 0 && stimulusState_.blackBaselinePresented();
}

bool VulkanRenderer::fifoReady() const {
    return !rendererProcessAdmission().restartRequired() &&
           fifoReady_.load(std::memory_order_acquire) &&
           stimulusState_.blackBaselinePresented();
}

std::uint64_t VulkanRenderer::renderedFrameCount() const {
    return renderedFrameCount_.load(std::memory_order_relaxed);
}

bool VulkanRenderer::maintenancePresentFencesEnabled() const {
    return maintenanceDiagnostics_.enabled();
}

const char* VulkanRenderer::maintenanceVariant() const {
    return maintenanceDiagnostics_.name();
}

std::string VulkanRenderer::lastRetirementPath() const {
    std::lock_guard<std::mutex> guard(configurationMutex_);
    return retirementPath_;
}

std::string VulkanRenderer::configurationDiagnostics() const {
    std::string diagnostics;
    {
        std::lock_guard<std::mutex> guard(configurationMutex_);
        diagnostics = configurationDiagnostics_ + "\nrenderer_terminal_reason=" +
                     terminalFailureReason_ + "\nrenderer_retirement_path=" + retirementPath_;
    }
    diagnostics += "\nrenderer_process_disposition=";
    diagnostics += rendererProcessAdmission().dispositionName();
    return diagnostics;
}

bool VulkanRenderer::hasUnretiredResources() const {
    if (window_ != nullptr || instance_ != VK_NULL_HANDLE ||
        device_ != VK_NULL_HANDLE ||
        surface_ != VK_NULL_HANDLE || commandPool_ != VK_NULL_HANDLE ||
        activeSwapchain_ != nullptr || !retiredSwapchains_.empty() ||
        acquiredImageResourcesRetained_) {
        return true;
    }
    for (const FrameSlot& slot : frameSlots_) {
        if (slot.imageAvailable != VK_NULL_HANDLE || slot.renderComplete != VK_NULL_HANDLE ||
            slot.imageAcquired != VK_NULL_HANDLE) {
            return true;
        }
    }
    return false;
}

std::int64_t VulkanRenderer::monotonicUptimeNanos() const {
    return screen_latency::monotonicUptimeNanos();
}

std::uint64_t VulkanRenderer::swapchainGeneration() const {
    return activeSwapchainGeneration_.load(std::memory_order_acquire);
}

void VulkanRenderer::publishActiveSwapchainGeneration() {
    activeSwapchainGeneration_.store(
        activeSwapchain_ == nullptr ? 0 : activeSwapchain_->generation,
        std::memory_order_release);
}

void VulkanRenderer::failTerminal(const char* reason) {
    if (acquiredImageResourcesRetained_) {
        rendererProcessAdmission().requireRestartRequired();
    }
    terminalFailure_ = true;
    ready_.store(false, std::memory_order_release);
    fifoReady_.store(false, std::memory_order_release);
    windowRecreationPending_ = false;
    std::lock_guard<std::mutex> guard(configurationMutex_);
    if (terminalFailureReason_ == "none") {
        terminalFailureReason_ = reason == nullptr ? "unspecified" : reason;
    }
}

bool VulkanRenderer::initializeForWindow() {
    if (terminalFailure_ || rendererProcessAdmission().restartRequired()) return false;
    const auto failInitialization = [this]() {
        shutdown();
        return false;
    };
    if (!createInstance()) return failInitialization();
    if (!createSurface()) return failInitialization();
    if (!ensureDeviceForSurface()) return failInitialization();
    std::unique_ptr<SwapchainResources> initial;
    if (!createSwapchain(VK_NULL_HANDLE, &initial)) return failInitialization();
    activeSwapchain_ = std::move(initial);
    publishActiveSwapchainGeneration();
    windowRecreationPending_ = false;
    ready_.store(true, std::memory_order_release);
    fifoReady_.store(true, std::memory_order_release);
    __android_log_print(ANDROID_LOG_INFO, kLogTag,
                        "Initialized fullscreen SDR FIFO swapchain; maintenance present fences: %s",
                        maintenanceVariant());
    return true;
}

bool VulkanRenderer::createInstance() {
    if (terminalFailure_ || rendererProcessAdmission().restartRequired()) return false;
    if (instance_ != VK_NULL_HANDLE) return true;
    std::uint32_t extensionCount = 0;
    VkResult result = vkEnumerateInstanceExtensionProperties(nullptr, &extensionCount, nullptr);
    if (result != VK_SUCCESS) {
        logError("vkEnumerateInstanceExtensionProperties", result);
        return false;
    }
    std::vector<VkExtensionProperties> availableExtensions(extensionCount);
    result = vkEnumerateInstanceExtensionProperties(nullptr, &extensionCount,
                                                     availableExtensions.data());
    if (result != VK_SUCCESS) {
        logError("vkEnumerateInstanceExtensionProperties", result);
        return false;
    }
    if (!hasExtension(availableExtensions, VK_KHR_SURFACE_EXTENSION_NAME) ||
        !hasExtension(availableExtensions, VK_KHR_ANDROID_SURFACE_EXTENSION_NAME)) {
        __android_log_print(ANDROID_LOG_ERROR, kLogTag, "Required Android Vulkan surface extensions are absent");
        return false;
    }

    std::vector<const char*> enabledExtensions{
        VK_KHR_SURFACE_EXTENSION_NAME,
        VK_KHR_ANDROID_SURFACE_EXTENSION_NAME,
    };
    std::uint32_t loaderVersion = VK_API_VERSION_1_0;
    if (vkEnumerateInstanceVersion(&loaderVersion) != VK_SUCCESS) loaderVersion = VK_API_VERSION_1_0;
    instanceApiVersion_ = loaderVersion >= VK_API_VERSION_1_1 ? VK_API_VERSION_1_1 : VK_API_VERSION_1_0;
    properties2Enabled_ = instanceApiVersion_ >= VK_API_VERSION_1_1;
    surfaceCapabilities2Enabled_ = false;
    if (hasExtension(availableExtensions, kSurfaceCapabilities2Extension)) {
        enabledExtensions.push_back(kSurfaceCapabilities2Extension);
        surfaceCapabilities2Enabled_ = true;
    }
    if (instanceApiVersion_ < VK_API_VERSION_1_1) {
        if (hasExtension(availableExtensions, kProperties2KhrExtension)) {
            enabledExtensions.push_back(kProperties2KhrExtension);
            properties2Enabled_ = true;
        }
    }
    if (surfaceCapabilities2Enabled_ && properties2Enabled_) {
        if (hasExtension(availableExtensions, kSurfaceMaintenanceKhrExtension)) {
            enabledExtensions.push_back(kSurfaceMaintenanceKhrExtension);
            instanceMaintenanceKhrEnabled_ = true;
        }
        if (hasExtension(availableExtensions, kSurfaceMaintenanceExtExtension)) {
            enabledExtensions.push_back(kSurfaceMaintenanceExtExtension);
            instanceMaintenanceExtEnabled_ = true;
        }
    }

    VkApplicationInfo applicationInfo{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    applicationInfo.pApplicationName = "Screen Latency Tool";
    applicationInfo.applicationVersion = VK_MAKE_API_VERSION(0, 0, 1, 0);
    applicationInfo.pEngineName = "Screen Latency Stimulus";
    applicationInfo.engineVersion = VK_MAKE_API_VERSION(0, 0, 1, 0);
    applicationInfo.apiVersion = instanceApiVersion_;

    VkInstanceCreateInfo createInfo{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    createInfo.pApplicationInfo = &applicationInfo;
    createInfo.enabledExtensionCount = static_cast<std::uint32_t>(enabledExtensions.size());
    createInfo.ppEnabledExtensionNames = enabledExtensions.data();
    result = vkCreateInstance(&createInfo, nullptr, &instance_);
    if (result != VK_SUCCESS) logError("vkCreateInstance", result);
    return result == VK_SUCCESS;
}

bool VulkanRenderer::createSurface() {
    if (terminalFailure_ || rendererProcessAdmission().restartRequired()) return false;
    if (surface_ != VK_NULL_HANDLE) return true;
    if (instance_ == VK_NULL_HANDLE || window_ == nullptr) return false;
    VkAndroidSurfaceCreateInfoKHR createInfo{VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR};
    createInfo.window = window_;
    const VkResult result = vkCreateAndroidSurfaceKHR(instance_, &createInfo, nullptr, &surface_);
    if (result != VK_SUCCESS) logError("vkCreateAndroidSurfaceKHR", result);
    return result == VK_SUCCESS;
}

bool VulkanRenderer::selectPhysicalDevice() {
    if (terminalFailure_ || rendererProcessAdmission().restartRequired()) return false;
    maintenanceDiagnostics_.clear();
    std::uint32_t deviceCount = 0;
    VkResult result = vkEnumeratePhysicalDevices(instance_, &deviceCount, nullptr);
    if (result != VK_SUCCESS || deviceCount == 0) {
        logError("vkEnumeratePhysicalDevices", result);
        return false;
    }
    std::vector<VkPhysicalDevice> devices(deviceCount);
    result = vkEnumeratePhysicalDevices(instance_, &deviceCount, devices.data());
    if (result != VK_SUCCESS) {
        logError("vkEnumeratePhysicalDevices", result);
        return false;
    }

    for (VkPhysicalDevice candidate : devices) {
        std::uint32_t extensionCount = 0;
        if (vkEnumerateDeviceExtensionProperties(candidate, nullptr, &extensionCount, nullptr) != VK_SUCCESS) {
            continue;
        }
        std::vector<VkExtensionProperties> extensions(extensionCount);
        if (vkEnumerateDeviceExtensionProperties(candidate, nullptr, &extensionCount,
                                                  extensions.data()) != VK_SUCCESS ||
            !hasExtension(extensions, kSwapchainExtension)) {
            continue;
        }
        std::uint32_t queueCount = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(candidate, &queueCount, nullptr);
        std::vector<VkQueueFamilyProperties> queues(queueCount);
        vkGetPhysicalDeviceQueueFamilyProperties(candidate, &queueCount, queues.data());
        std::uint32_t graphics = std::numeric_limits<std::uint32_t>::max();
        std::uint32_t present = std::numeric_limits<std::uint32_t>::max();
        for (std::uint32_t index = 0; index < queueCount; ++index) {
            VkBool32 canPresent = VK_FALSE;
            if (vkGetPhysicalDeviceSurfaceSupportKHR(candidate, index, surface_, &canPresent) != VK_SUCCESS) {
                continue;
            }
            if ((queues[index].queueFlags & VK_QUEUE_GRAPHICS_BIT) != 0 && graphics == UINT32_MAX) {
                graphics = index;
            }
            if (canPresent == VK_TRUE && present == UINT32_MAX) present = index;
            if ((queues[index].queueFlags & VK_QUEUE_GRAPHICS_BIT) != 0 && canPresent == VK_TRUE) {
                graphics = index;
                present = index;
                break;
            }
        }
        if (graphics == UINT32_MAX || present == UINT32_MAX) continue;
        physicalDevice_ = candidate;
        graphicsQueueFamily_ = graphics;
        presentQueueFamily_ = present;
        chooseMaintenanceExtension();
        return true;
    }
    __android_log_print(ANDROID_LOG_ERROR, kLogTag,
                        "No Vulkan device supports graphics, Android presentation, and VK_KHR_swapchain");
    return false;
}

bool VulkanRenderer::chooseMaintenanceExtension() {
    maintenancePresentFencesEnabled_ = false;
    maintenanceUsesKhrName_ = false;
    std::uint32_t extensionCount = 0;
    if (vkEnumerateDeviceExtensionProperties(physicalDevice_, nullptr, &extensionCount, nullptr) != VK_SUCCESS) {
        return false;
    }
    std::vector<VkExtensionProperties> extensions(extensionCount);
    if (vkEnumerateDeviceExtensionProperties(physicalDevice_, nullptr, &extensionCount,
                                              extensions.data()) != VK_SUCCESS) {
        return false;
    }
    const bool khrAvailable = instanceMaintenanceKhrEnabled_ &&
                              hasExtension(extensions, kMaintenanceKhrExtension);
    const bool extAvailable = instanceMaintenanceExtEnabled_ &&
                              hasExtension(extensions, kMaintenanceExtExtension);
    if (!khrAvailable && !extAvailable) return false;
    if (instanceApiVersion_ < VK_API_VERSION_1_1 && !properties2Enabled_) return false;

    PFN_vkGetPhysicalDeviceFeatures2 getFeatures2 =
        reinterpret_cast<PFN_vkGetPhysicalDeviceFeatures2>(
            vkGetInstanceProcAddr(instance_, "vkGetPhysicalDeviceFeatures2"));
    if (getFeatures2 == nullptr) {
        getFeatures2 = reinterpret_cast<PFN_vkGetPhysicalDeviceFeatures2>(
            vkGetInstanceProcAddr(instance_, "vkGetPhysicalDeviceFeatures2KHR"));
    }
    if (getFeatures2 == nullptr) return false;

    VkPhysicalDeviceSwapchainMaintenance1FeaturesEXT maintenance{
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SWAPCHAIN_MAINTENANCE_1_FEATURES_EXT};
    VkPhysicalDeviceFeatures2 features{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
    features.pNext = &maintenance;
    getFeatures2(physicalDevice_, &features);
    const auto variant = selectMaintenanceVariant(
        khrAvailable, extAvailable, maintenance.swapchainMaintenance1 == VK_TRUE);
    if (variant == VulkanMaintenanceDiagnostics::Variant::Unavailable) return false;
    maintenancePresentFencesEnabled_ = true;
    maintenanceUsesKhrName_ = variant == VulkanMaintenanceDiagnostics::Variant::Khr;
    return true;
}

bool VulkanRenderer::createDevice() {
    if (terminalFailure_ || rendererProcessAdmission().restartRequired()) return false;
    const std::array<float, 1> priorities{1.0f};
    std::array<VkDeviceQueueCreateInfo, 2> queueInfos{};
    std::uint32_t queueInfoCount = 0;
    queueInfos[queueInfoCount] = VkDeviceQueueCreateInfo{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    queueInfos[queueInfoCount].queueFamilyIndex = graphicsQueueFamily_;
    queueInfos[queueInfoCount].queueCount = 1;
    queueInfos[queueInfoCount].pQueuePriorities = priorities.data();
    ++queueInfoCount;
    if (presentQueueFamily_ != graphicsQueueFamily_) {
        queueInfos[queueInfoCount] = VkDeviceQueueCreateInfo{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
        queueInfos[queueInfoCount].queueFamilyIndex = presentQueueFamily_;
        queueInfos[queueInfoCount].queueCount = 1;
        queueInfos[queueInfoCount].pQueuePriorities = priorities.data();
        ++queueInfoCount;
    }

    auto createDeviceWithExtensions = [&](bool enableMaintenance) {
        std::vector<const char*> extensions{kSwapchainExtension};
        VkPhysicalDeviceSwapchainMaintenance1FeaturesEXT maintenance{
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SWAPCHAIN_MAINTENANCE_1_FEATURES_EXT};
        if (enableMaintenance) {
            extensions.push_back(maintenanceUsesKhrName_ ? kMaintenanceKhrExtension :
                                                          kMaintenanceExtExtension);
            maintenance.swapchainMaintenance1 = VK_TRUE;
        }
        VkDeviceCreateInfo createInfo{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
        createInfo.queueCreateInfoCount = queueInfoCount;
        createInfo.pQueueCreateInfos = queueInfos.data();
        createInfo.enabledExtensionCount = static_cast<std::uint32_t>(extensions.size());
        createInfo.ppEnabledExtensionNames = extensions.data();
        createInfo.pNext = enableMaintenance ? &maintenance : nullptr;
        return vkCreateDevice(physicalDevice_, &createInfo, nullptr, &device_);
    };

    VkResult result = createDeviceWithExtensions(maintenancePresentFencesEnabled_);
    if (result != VK_SUCCESS && maintenancePresentFencesEnabled_) {
        __android_log_print(ANDROID_LOG_WARN, kLogTag,
                            "Optional swapchain maintenance device creation failed (%d); "
                            "retrying with core swapchain support",
                            static_cast<int>(result));
        maintenancePresentFencesEnabled_ = false;
        maintenanceUsesKhrName_ = false;
        device_ = VK_NULL_HANDLE;
        result = createDeviceWithExtensions(false);
    }
    if (result != VK_SUCCESS) {
        logError("vkCreateDevice", result);
        return false;
    }
    vkGetDeviceQueue(device_, graphicsQueueFamily_, 0, &graphicsQueue_);
    vkGetDeviceQueue(device_, presentQueueFamily_, 0, &presentQueue_);
    maintenanceDiagnostics_.publish(
        !maintenancePresentFencesEnabled_
            ? VulkanMaintenanceDiagnostics::Variant::Unavailable
            : (maintenanceUsesKhrName_ ? VulkanMaintenanceDiagnostics::Variant::Khr
                                       : VulkanMaintenanceDiagnostics::Variant::Ext));
    return true;
}

bool VulkanRenderer::ensureDeviceForSurface() {
    if (terminalFailure_ || surface_ == VK_NULL_HANDLE) return false;

    VkBool32 existingQueueSupportsSurface = VK_FALSE;
    if (device_ != VK_NULL_HANDLE && physicalDevice_ != VK_NULL_HANDLE &&
        vkGetPhysicalDeviceSurfaceSupportKHR(physicalDevice_, presentQueueFamily_, surface_,
                                             &existingQueueSupportsSurface) == VK_SUCCESS &&
        existingQueueSupportsSurface == VK_TRUE) {
        return createFrameResources();
    }

    if (device_ != VK_NULL_HANDLE) {
        __android_log_print(ANDROID_LOG_WARN, kLogTag,
                            "Existing Vulkan device cannot present to the replacement surface; "
                            "recreating device resources");
        // Surface teardown established device quiescence before this queue switch.
        destroyDeviceResources();
        if (terminalFailure_) return false;
    }
    return selectPhysicalDevice() && createDevice() && createFrameResources();
}

bool VulkanRenderer::createFrameResources() {
    if (terminalFailure_ || rendererProcessAdmission().restartRequired()) return false;
    bool anyFrameSlotResource = false;
    bool allFrameSlotResources = true;
    for (const FrameSlot& slot : frameSlots_) {
        const bool slotReady = slot.imageAvailable != VK_NULL_HANDLE &&
                               slot.renderComplete != VK_NULL_HANDLE &&
                               slot.imageAcquired != VK_NULL_HANDLE;
        anyFrameSlotResource = anyFrameSlotResource || slot.imageAvailable != VK_NULL_HANDLE ||
                               slot.renderComplete != VK_NULL_HANDLE ||
                               slot.imageAcquired != VK_NULL_HANDLE;
        allFrameSlotResources = allFrameSlotResources && slotReady;
    }
    if (commandPool_ != VK_NULL_HANDLE || anyFrameSlotResource) {
        return commandPool_ != VK_NULL_HANDLE && allFrameSlotResources;
    }

    VkCommandPoolCreateInfo poolInfo{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    poolInfo.queueFamilyIndex = graphicsQueueFamily_;
    poolInfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    VkResult result = vkCreateCommandPool(device_, &poolInfo, nullptr, &commandPool_);
    if (result != VK_SUCCESS) {
        logError("vkCreateCommandPool", result);
        return false;
    }

    VkSemaphoreCreateInfo semaphoreInfo{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    VkFenceCreateInfo fenceInfo{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    fenceInfo.flags = VK_FENCE_CREATE_SIGNALED_BIT;
    for (FrameSlot& slot : frameSlots_) {
        result = vkCreateSemaphore(device_, &semaphoreInfo, nullptr, &slot.imageAvailable);
        if (result != VK_SUCCESS) {
            logError("vkCreateSemaphore(image-available)", result);
            return false;
        }
        result = vkCreateFence(device_, &fenceInfo, nullptr, &slot.renderComplete);
        if (result != VK_SUCCESS) {
            logError("vkCreateFence(render-complete)", result);
            return false;
        }
        fenceInfo.flags = 0;
        result = vkCreateFence(device_, &fenceInfo, nullptr, &slot.imageAcquired);
        if (result != VK_SUCCESS) {
            logError("vkCreateFence(image-acquired)", result);
            return false;
        }
        fenceInfo.flags = VK_FENCE_CREATE_SIGNALED_BIT;
    }
    return true;
}

bool VulkanRenderer::createSwapchain(VkSwapchainKHR oldSwapchain,
                                     std::unique_ptr<SwapchainResources>* created) {
    if (terminalFailure_ || rendererProcessAdmission().restartRequired() || created == nullptr ||
        window_ == nullptr || surface_ == VK_NULL_HANDLE) return false;
    VkSurfaceCapabilitiesKHR capabilities{};
    VkResult result = vkGetPhysicalDeviceSurfaceCapabilitiesKHR(physicalDevice_, surface_, &capabilities);
    if (result != VK_SUCCESS) {
        logError("vkGetPhysicalDeviceSurfaceCapabilitiesKHR", result);
        return false;
    }
    std::uint32_t formatCount = 0;
    result = vkGetPhysicalDeviceSurfaceFormatsKHR(physicalDevice_, surface_, &formatCount, nullptr);
    if (result != VK_SUCCESS || formatCount == 0) return false;
    std::vector<VkSurfaceFormatKHR> formats(formatCount);
    result = vkGetPhysicalDeviceSurfaceFormatsKHR(physicalDevice_, surface_, &formatCount, formats.data());
    if (result != VK_SUCCESS) return false;

    const std::array<VkFormat, 4> preferredFormats{
        VK_FORMAT_R8G8B8A8_SRGB,
        VK_FORMAT_B8G8R8A8_SRGB,
        VK_FORMAT_R8G8B8A8_UNORM,
        VK_FORMAT_B8G8R8A8_UNORM,
    };
    VkSurfaceFormatKHR surfaceFormat{};
    bool formatFound = false;
    for (VkFormat preferred : preferredFormats) {
        const auto match = std::find_if(formats.begin(), formats.end(), [preferred](const auto& candidate) {
            return candidate.format == preferred &&
                   candidate.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
        });
        if (match != formats.end()) {
            surfaceFormat = *match;
            formatFound = true;
            break;
        }
    }
    if (!formatFound && formats.size() == 1 && formats[0].format == VK_FORMAT_UNDEFINED &&
        formats[0].colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) {
        surfaceFormat = VkSurfaceFormatKHR{VK_FORMAT_R8G8B8A8_UNORM,
                                           VK_COLOR_SPACE_SRGB_NONLINEAR_KHR};
        formatFound = true;
    }
    if (!formatFound) {
        __android_log_print(ANDROID_LOG_ERROR, kLogTag,
                            "The Android surface does not expose an SDR sRGB-nonlinear format");
        return false;
    }

    std::uint32_t presentModeCount = 0;
    result = vkGetPhysicalDeviceSurfacePresentModesKHR(physicalDevice_, surface_, &presentModeCount, nullptr);
    if (result != VK_SUCCESS || presentModeCount == 0) return false;
    std::vector<VkPresentModeKHR> presentModes(presentModeCount);
    result = vkGetPhysicalDeviceSurfacePresentModesKHR(physicalDevice_, surface_, &presentModeCount,
                                                       presentModes.data());
    if (result != VK_SUCCESS ||
        std::find(presentModes.begin(), presentModes.end(), VK_PRESENT_MODE_FIFO_KHR) == presentModes.end()) {
        __android_log_print(ANDROID_LOG_ERROR, kLogTag, "The Android surface does not support FIFO presentation");
        return false;
    }

    VkExtent2D extent = capabilities.currentExtent;
    if (extent.width == std::numeric_limits<std::uint32_t>::max()) {
        const std::int32_t width = ANativeWindow_getWidth(window_);
        const std::int32_t height = ANativeWindow_getHeight(window_);
        if (width <= 0 || height <= 0) return false;
        extent.width = std::clamp(static_cast<std::uint32_t>(width), capabilities.minImageExtent.width,
                                  capabilities.maxImageExtent.width);
        extent.height = std::clamp(static_cast<std::uint32_t>(height), capabilities.minImageExtent.height,
                                   capabilities.maxImageExtent.height);
    }
    if (extent.width == 0 || extent.height == 0) return false;

    std::uint32_t imageCount = capabilities.minImageCount + 1;
    if (capabilities.maxImageCount > 0) imageCount = std::min(imageCount, capabilities.maxImageCount);
    const std::array<std::uint32_t, 2> queueFamilies{graphicsQueueFamily_, presentQueueFamily_};
    VkSwapchainCreateInfoKHR createInfo{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
    createInfo.surface = surface_;
    createInfo.minImageCount = imageCount;
    createInfo.imageFormat = surfaceFormat.format;
    createInfo.imageColorSpace = surfaceFormat.colorSpace;
    createInfo.imageExtent = extent;
    createInfo.imageArrayLayers = 1;
    createInfo.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    createInfo.imageSharingMode = graphicsQueueFamily_ == presentQueueFamily_ ? VK_SHARING_MODE_EXCLUSIVE :
                                                                                 VK_SHARING_MODE_CONCURRENT;
    createInfo.queueFamilyIndexCount = graphicsQueueFamily_ == presentQueueFamily_ ? 0 : 2;
    createInfo.pQueueFamilyIndices = graphicsQueueFamily_ == presentQueueFamily_ ? nullptr : queueFamilies.data();
    createInfo.preTransform = capabilities.currentTransform;
    createInfo.compositeAlpha = containsFlag(capabilities.supportedCompositeAlpha,
                                             VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR)
                                    ? VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR
                                    : static_cast<VkCompositeAlphaFlagBitsKHR>(
                                          capabilities.supportedCompositeAlpha &
                                          (~capabilities.supportedCompositeAlpha + 1));
    createInfo.presentMode = VK_PRESENT_MODE_FIFO_KHR;
    createInfo.clipped = VK_TRUE;
    createInfo.oldSwapchain = oldSwapchain;

    auto resources = std::make_unique<SwapchainResources>();
    resources->format = surfaceFormat.format;
    resources->colorSpace = surfaceFormat.colorSpace;
    resources->extent = extent;
    resources->generation = ++nextSwapchainGeneration_;
    result = vkCreateSwapchainKHR(device_, &createInfo, nullptr, &resources->handle);
    if (result != VK_SUCCESS) {
        logError("vkCreateSwapchainKHR", result);
        return false;
    }
    if (!createSwapchainResources(resources.get())) {
        destroySwapchainResources(resources.get());
        return false;
    }
    std::ostringstream configuration;
    configuration << "swapchain generation=" << resources->generation
                  << " present_mode=VK_PRESENT_MODE_FIFO_KHR"
                  << " image_count=" << resources->images.size()
                  << " extent=" << resources->extent.width << 'x' << resources->extent.height
                  << " format=" << static_cast<int>(resources->format)
                  << " color_space=" << static_cast<int>(resources->colorSpace)
                  << " transform=" << static_cast<int>(capabilities.currentTransform)
                  << " composite_alpha=" << static_cast<int>(createInfo.compositeAlpha)
                  << " image_usage=COLOR_ATTACHMENT"
                  << " sharing=" << (graphicsQueueFamily_ == presentQueueFamily_ ? "exclusive" : "concurrent");
    {
        std::lock_guard<std::mutex> guard(configurationMutex_);
        configurationDiagnostics_ = configuration.str();
    }
    *created = std::move(resources);
    return true;
}

bool VulkanRenderer::createSwapchainResources(SwapchainResources* resources) {
    if (terminalFailure_ || rendererProcessAdmission().restartRequired()) return false;
    std::uint32_t imageCount = 0;
    VkResult result = vkGetSwapchainImagesKHR(device_, resources->handle, &imageCount, nullptr);
    if (result != VK_SUCCESS || imageCount == 0) return false;
    resources->images.resize(imageCount);
    result = vkGetSwapchainImagesKHR(device_, resources->handle, &imageCount, resources->images.data());
    if (result != VK_SUCCESS) return false;

    resources->imageViews.resize(imageCount, VK_NULL_HANDLE);
    resources->framebuffers.resize(imageCount, VK_NULL_HANDLE);
    resources->renderComplete.resize(imageCount, VK_NULL_HANDLE);
    resources->presentComplete.resize(imageCount, VK_NULL_HANDLE);
    resources->presentCompletionUnknown.resize(imageCount, false);
    resources->commandBuffers.resize(imageCount, VK_NULL_HANDLE);
    for (std::uint32_t index = 0; index < imageCount; ++index) {
        VkImageViewCreateInfo viewInfo{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        viewInfo.image = resources->images[index];
        viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
        viewInfo.format = resources->format;
        viewInfo.components = VkComponentMapping{
            VK_COMPONENT_SWIZZLE_IDENTITY,
            VK_COMPONENT_SWIZZLE_IDENTITY,
            VK_COMPONENT_SWIZZLE_IDENTITY,
            VK_COMPONENT_SWIZZLE_IDENTITY,
        };
        viewInfo.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        viewInfo.subresourceRange.baseMipLevel = 0;
        viewInfo.subresourceRange.levelCount = 1;
        viewInfo.subresourceRange.baseArrayLayer = 0;
        viewInfo.subresourceRange.layerCount = 1;
        result = vkCreateImageView(device_, &viewInfo, nullptr, &resources->imageViews[index]);
        if (result != VK_SUCCESS) {
            logError("vkCreateImageView", result);
            return false;
        }
        VkSemaphoreCreateInfo semaphoreInfo{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        result = vkCreateSemaphore(device_, &semaphoreInfo, nullptr, &resources->renderComplete[index]);
        if (result != VK_SUCCESS) {
            logError("vkCreateSemaphore(render-finished)", result);
            return false;
        }
    }

    VkAttachmentDescription attachment{};
    attachment.format = resources->format;
    attachment.samples = VK_SAMPLE_COUNT_1_BIT;
    attachment.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    attachment.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    attachment.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    attachment.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    attachment.finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    VkAttachmentReference colorReference{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
    VkSubpassDescription subpass{};
    subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    subpass.colorAttachmentCount = 1;
    subpass.pColorAttachments = &colorReference;
    VkSubpassDependency dependency{};
    dependency.srcSubpass = VK_SUBPASS_EXTERNAL;
    dependency.dstSubpass = 0;
    dependency.srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    dependency.dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    dependency.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    VkRenderPassCreateInfo renderPassInfo{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
    renderPassInfo.attachmentCount = 1;
    renderPassInfo.pAttachments = &attachment;
    renderPassInfo.subpassCount = 1;
    renderPassInfo.pSubpasses = &subpass;
    renderPassInfo.dependencyCount = 1;
    renderPassInfo.pDependencies = &dependency;
    result = vkCreateRenderPass(device_, &renderPassInfo, nullptr, &resources->renderPass);
    if (result != VK_SUCCESS) {
        logError("vkCreateRenderPass", result);
        return false;
    }

    for (std::uint32_t index = 0; index < imageCount; ++index) {
        VkFramebufferCreateInfo framebufferInfo{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
        framebufferInfo.renderPass = resources->renderPass;
        framebufferInfo.attachmentCount = 1;
        framebufferInfo.pAttachments = &resources->imageViews[index];
        framebufferInfo.width = resources->extent.width;
        framebufferInfo.height = resources->extent.height;
        framebufferInfo.layers = 1;
        result = vkCreateFramebuffer(device_, &framebufferInfo, nullptr, &resources->framebuffers[index]);
        if (result != VK_SUCCESS) {
            logError("vkCreateFramebuffer", result);
            return false;
        }
    }

    VkCommandBufferAllocateInfo commandInfo{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    commandInfo.commandPool = commandPool_;
    commandInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    commandInfo.commandBufferCount = imageCount;
    result = vkAllocateCommandBuffers(device_, &commandInfo, resources->commandBuffers.data());
    if (result != VK_SUCCESS) {
        logError("vkAllocateCommandBuffers", result);
        return false;
    }
    resources->commandBuffersAllocated = true;
    return true;
}

void VulkanRenderer::destroySwapchainResources(SwapchainResources* resources) {
    if (resources == nullptr || device_ == VK_NULL_HANDLE) return;
    if (resources->commandBuffersAllocated && commandPool_ != VK_NULL_HANDLE) {
        vkFreeCommandBuffers(device_, commandPool_, static_cast<std::uint32_t>(resources->commandBuffers.size()),
                             resources->commandBuffers.data());
        resources->commandBuffersAllocated = false;
    }
    for (VkFramebuffer framebuffer : resources->framebuffers) {
        if (framebuffer != VK_NULL_HANDLE) vkDestroyFramebuffer(device_, framebuffer, nullptr);
    }
    if (resources->renderPass != VK_NULL_HANDLE) vkDestroyRenderPass(device_, resources->renderPass, nullptr);
    for (VkImageView view : resources->imageViews) {
        if (view != VK_NULL_HANDLE) vkDestroyImageView(device_, view, nullptr);
    }
    for (VkSemaphore semaphore : resources->renderComplete) {
        if (semaphore != VK_NULL_HANDLE) vkDestroySemaphore(device_, semaphore, nullptr);
    }
    for (VkFence fence : resources->presentComplete) {
        if (fence != VK_NULL_HANDLE) vkDestroyFence(device_, fence, nullptr);
    }
    if (resources->handle != VK_NULL_HANDLE) vkDestroySwapchainKHR(device_, resources->handle, nullptr);
    resources->handle = VK_NULL_HANDLE;
}

bool VulkanRenderer::recreateSwapchain() {
    if (terminalFailure_ || rendererProcessAdmission().restartRequired() ||
        window_ == nullptr || surface_ == VK_NULL_HANDLE) return false;
    if (!activeSwapchain_) {
        std::unique_ptr<SwapchainResources> created;
        if (!createSwapchain(VK_NULL_HANDLE, &created)) return replaceSurface();
        activeSwapchain_ = std::move(created);
        publishActiveSwapchainGeneration();
        ready_.store(true, std::memory_order_release);
        fifoReady_.store(true, std::memory_order_release);
        return true;
    }

    // Keep at most one retired generation. If a later recreation arrives before
    // that generation is proven retired, use the bounded surface-replacement path.
    const SwapchainRecreationPath recreationPath = chooseSwapchainRecreationPath(
        maintenancePresentFencesEnabled_, activeSwapchain_->retirementEvidence,
        static_cast<std::uint32_t>(retiredSwapchains_.size()),
        surfaceReplacementState_.required());
    if (recreationPath == SwapchainRecreationPath::RetainAndFail) {
        acquiredImageResourcesRetained_ = true;
        failTerminal("swapchain-retirement-evidence-incomplete-resources-retained");
        return false;
    }
    if (recreationPath == SwapchainRecreationPath::SurfaceReplacement) {
        return replaceSurface();
    }

    if (recreationPath == SwapchainRecreationPath::PresentFenceRetirement) {
        if (!waitForSwapchainRetirement(activeSwapchain_->generation)) {
            if (retirementWaitTimedOut_) {
                retirementWaitTimedOut_ = false;
                if (replaceSurface()) return true;
                failTerminal("present-fence-retirement-timeout-resources-retained");
                return false;
            }
            return replaceSurface();
        }
    } else {
        // Core Vulkan cannot prove presentation-engine retirement directly.
        // The one-frame policy makes graphics completion a single bounded wait;
        // the old generation remains owned until the new FIFO generation cycles
        // through its first presented image.
        FrameSlot& slot = frameSlots_[frameCoordinator_.currentFrameSlot()];
        const VkResult renderWait = vkWaitForFences(device_, 1, &slot.renderComplete,
                                                    VK_TRUE, kFenceWaitTimeoutNs);
        if (renderWait != VK_SUCCESS) {
            if (renderWait == VK_TIMEOUT) retirementWaitTimedOut_ = true;
            logError("vkWaitForFences(core-deferred-retirement)", renderWait);
            if (retirementWaitTimedOut_) {
                retirementWaitTimedOut_ = false;
                if (replaceSurface()) return true;
                failTerminal("core-retirement-timeout-resources-retained");
            } else {
                failTerminal("core-render-retirement-unconfirmed");
            }
            return false;
        }
    }

    const VkSwapchainKHR oldHandle = activeSwapchain_->handle;
    std::unique_ptr<SwapchainResources> created;
    if (!createSwapchain(oldHandle, &created)) {
        // vkCreateSwapchainKHR retires oldHandle even when creation fails.
        retiredSwapchains_.push_back(std::move(activeSwapchain_));
        publishActiveSwapchainGeneration();
        return replaceSurface();
    }

    std::unique_ptr<SwapchainResources> retired = std::move(activeSwapchain_);
    activeSwapchain_ = std::move(created);
    publishActiveSwapchainGeneration();
    if (recreationPath == SwapchainRecreationPath::PresentFenceRetirement) {
        destroySwapchainResources(retired.get());
        setRetirementPath("same-surface-present-fence-retired");
    } else {
        retiredSwapchains_.push_back(std::move(retired));
        setRetirementPath("same-surface-core-deferred-awaiting-fifo-reacquire");
    }
    ready_.store(true, std::memory_order_release);
    fifoReady_.store(true, std::memory_order_release);
    return true;
}

bool VulkanRenderer::replaceSurface() {
    if (terminalFailure_ || rendererProcessAdmission().restartRequired() || window_ == nullptr) {
        return false;
    }
    if (!teardownSurface(false)) return false;
    if (terminalFailure_) return false;
    if (!createSurface()) {
        failTerminal("android-surface-recreation-failed");
        return false;
    }
    if (!ensureDeviceForSurface()) {
        teardownSurface(false);
        failTerminal("replacement-device-initialization-failed");
        return false;
    }
    std::unique_ptr<SwapchainResources> created;
    if (!createSwapchain(VK_NULL_HANDLE, &created)) {
        teardownSurface(false);
        failTerminal("swapchain-recreation-failed");
        return false;
    }
    activeSwapchain_ = std::move(created);
    publishActiveSwapchainGeneration();
    ready_.store(true, std::memory_order_release);
    fifoReady_.store(true, std::memory_order_release);
    __android_log_print(ANDROID_LOG_WARN, kLogTag,
                        "Swapchain resources retired through surface replacement and device idle; "
                        "this does not prove presentation-engine completion");
    return true;
}

PresentationOperationResult VulkanRenderer::waitForFrameSlot(std::uint32_t frameSlot) {
    if (device_ == VK_NULL_HANDLE || frameSlot >= kFrameSlotCount) {
        return {PresentOutcome::Error, false, 0};
    }
    FrameSlot& slot = frameSlots_[frameSlot];
    VkResult result = vkWaitForFences(device_, 1, &slot.renderComplete, VK_TRUE,
                                      kFenceWaitTimeoutNs);
    if (result != VK_SUCCESS) {
        logError("vkWaitForFences(render-complete)", result);
        failTerminal(result == VK_TIMEOUT ? "render-fence-timeout" : "render-fence-wait-failed");
        return {PresentOutcome::Error, true, static_cast<std::int32_t>(result)};
    }
    return {PresentOutcome::Success, true, static_cast<std::int32_t>(result)};
}

PresentationOperationResult VulkanRenderer::acquire(std::uint32_t frameSlot,
                                                     std::uint32_t* imageIndex) {
    if (activeSwapchain_ == nullptr || frameSlot >= kFrameSlotCount || imageIndex == nullptr) {
        return {PresentOutcome::Error, false, 0};
    }
    FrameSlot& slot = frameSlots_[frameSlot];
    VkResult resetResult = vkResetFences(device_, 1, &slot.imageAcquired);
    if (resetResult != VK_SUCCESS) {
        logError("vkResetFences(image-acquired)", resetResult);
        failTerminal("image-acquire-fence-reset-failed");
        return {PresentOutcome::Error, true, static_cast<std::int32_t>(resetResult)};
    }
    const VkResult result = vkAcquireNextImageKHR(device_, activeSwapchain_->handle,
                                                  kFenceWaitTimeoutNs,
                                                  slot.imageAvailable, slot.imageAcquired,
                                                  imageIndex);
    const bool acquired = result == VK_SUCCESS || result == VK_SUBOPTIMAL_KHR;
    if (acquired) {
        const VkResult acquireFenceResult = vkWaitForFences(
            device_, 1, &slot.imageAcquired, VK_TRUE, kFenceWaitTimeoutNs);
        if (acquireFenceResult != VK_SUCCESS) {
            if (acquireFenceResult == VK_TIMEOUT) retirementWaitTimedOut_ = true;
            logError("vkWaitForFences(image-acquired)", acquireFenceResult);
            // Keep the returned image and its synchronization alive until
            // acquisition completion can be established.
            acquiredImageResourcesRetained_ = true;
            failTerminal("image-acquire-fence-unconfirmed-resources-retained");
            return {PresentOutcome::Error, true,
                    static_cast<std::int32_t>(acquireFenceResult)};
        }
        if (maintenancePresentFencesEnabled_) {
            VkResult presentFenceWaitResult = VK_SUCCESS;
            bool hasPresentFenceWaitResult = false;
            if (!waitForPresentFence(*activeSwapchain_, *imageIndex,
                                     &presentFenceWaitResult,
                                     &hasPresentFenceWaitResult)) {
                surfaceReplacementState_.requireReplacement();
                if (!releaseAcquiredImage(frameSlot, *imageIndex)) {
                    acquiredImageResourcesRetained_ = true;
                    failTerminal("present-fence-acquire-recovery-unavailable");
                }
                return {PresentOutcome::Error, hasPresentFenceWaitResult,
                        static_cast<std::int32_t>(presentFenceWaitResult)};
            }
        }
        if (!retiredSwapchains_.empty() && coreDeferredRetirementProven(
                activeSwapchain_->firstPresentedImage, *imageIndex,
                std::numeric_limits<std::uint32_t>::max(), true)) {
            // The first new-generation FIFO presentation has completed; its
            // queue position also drains presentations from earlier generations.
            for (auto& retired : retiredSwapchains_) destroySwapchainResources(retired.get());
            retiredSwapchains_.clear();
            setRetirementPath("same-surface-core-deferred-fifo-reacquire-retired");
        }
        return {result == VK_SUCCESS ? PresentOutcome::Success : PresentOutcome::Suboptimal,
                true, static_cast<std::int32_t>(result)};
    }
    if (result == VK_ERROR_OUT_OF_DATE_KHR) {
        return {PresentOutcome::OutOfDate, true, static_cast<std::int32_t>(result)};
    }
    if (result == VK_ERROR_SURFACE_LOST_KHR) {
        surfaceReplacementState_.requireReplacement();
        return {PresentOutcome::SurfaceLost, true, static_cast<std::int32_t>(result)};
    }
    logError("vkAcquireNextImageKHR", result);
    if (result == VK_ERROR_DEVICE_LOST) {
        failTerminal("device-lost-during-image-acquire");
    }
    return {PresentOutcome::Error, true, static_cast<std::int32_t>(result)};
}

PresentationOperationResult VulkanRenderer::record(std::uint32_t frameSlot,
                                                    std::uint32_t imageIndex,
                                                    StimulusColor color) {
    (void)frameSlot;
    if (activeSwapchain_ == nullptr || imageIndex >= activeSwapchain_->commandBuffers.size()) {
        return {PresentOutcome::Error, false, 0};
    }
    VkCommandBuffer command = activeSwapchain_->commandBuffers[imageIndex];
    VkResult result = vkResetCommandBuffer(command, 0);
    if (result != VK_SUCCESS) {
        logError("vkResetCommandBuffer", result);
        if (result == VK_ERROR_DEVICE_LOST) failTerminal("device-lost-resetting-command-buffer");
        return {PresentOutcome::Error, true, static_cast<std::int32_t>(result)};
    }
    VkCommandBufferBeginInfo beginInfo{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    beginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    result = vkBeginCommandBuffer(command, &beginInfo);
    if (result != VK_SUCCESS) {
        logError("vkBeginCommandBuffer", result);
        if (result == VK_ERROR_DEVICE_LOST) failTerminal("device-lost-beginning-command-buffer");
        return {PresentOutcome::Error, true, static_cast<std::int32_t>(result)};
    }
    VkClearValue clear{};
    const float level = color == StimulusColor::White ? 1.0f : 0.0f;
    clear.color = VkClearColorValue{{level, level, level, 1.0f}};
    VkRenderPassBeginInfo renderBegin{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
    renderBegin.renderPass = activeSwapchain_->renderPass;
    renderBegin.framebuffer = activeSwapchain_->framebuffers[imageIndex];
    renderBegin.renderArea.extent = activeSwapchain_->extent;
    renderBegin.clearValueCount = 1;
    renderBegin.pClearValues = &clear;
    vkCmdBeginRenderPass(command, &renderBegin, VK_SUBPASS_CONTENTS_INLINE);
    vkCmdEndRenderPass(command);
    result = vkEndCommandBuffer(command);
    if (result != VK_SUCCESS) {
        logError("vkEndCommandBuffer", result);
        if (result == VK_ERROR_DEVICE_LOST) failTerminal("device-lost-ending-command-buffer");
        return {PresentOutcome::Error, true, static_cast<std::int32_t>(result)};
    }
    return {PresentOutcome::Success, true, static_cast<std::int32_t>(result)};
}

void VulkanRenderer::retireAfterRecordFailure(std::uint32_t frameSlot, std::uint32_t imageIndex) {
    recoverAcquiredImage(frameSlot, imageIndex,
                         "record-failure-fallback-unavailable-acquired-image-retained");
}

PresentationOperationResult VulkanRenderer::submit(std::uint32_t frameSlot,
                                                    std::uint32_t imageIndex) {
    if (activeSwapchain_ == nullptr || frameSlot >= kFrameSlotCount || imageIndex >= activeSwapchain_->images.size()) {
        return {PresentOutcome::Error, false, 0};
    }
    FrameSlot& slot = frameSlots_[frameSlot];
    VkPipelineStageFlags waitStage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    VkSubmitInfo submitInfo{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    submitInfo.waitSemaphoreCount = 1;
    submitInfo.pWaitSemaphores = &slot.imageAvailable;
    submitInfo.pWaitDstStageMask = &waitStage;
    submitInfo.commandBufferCount = 1;
    submitInfo.pCommandBuffers = &activeSwapchain_->commandBuffers[imageIndex];
    submitInfo.signalSemaphoreCount = 1;
    submitInfo.pSignalSemaphores = &activeSwapchain_->renderComplete[imageIndex];
    // The frame fence is reset only after acquisition and successful command recording.
    VkResult result = vkResetFences(device_, 1, &slot.renderComplete);
    if (result != VK_SUCCESS) {
        logError("vkResetFences(render-submit)", result);
        failTerminal("render-fence-reset-failed");
        return {PresentOutcome::Error, true, static_cast<std::int32_t>(result)};
    }
    result = vkQueueSubmit(graphicsQueue_, 1, &submitInfo, slot.renderComplete);
    if (result != VK_SUCCESS) {
        logError("vkQueueSubmit", result);
        if (result == VK_ERROR_DEVICE_LOST) failTerminal("device-lost-during-render-submit");
        return {PresentOutcome::Error, true, static_cast<std::int32_t>(result)};
    }
    return {PresentOutcome::Success, true, static_cast<std::int32_t>(result)};
}

void VulkanRenderer::retireAfterSubmitFailure(std::uint32_t frameSlot, std::uint32_t imageIndex) {
    recoverAcquiredImage(frameSlot, imageIndex,
                         "submit-failure-fallback-unavailable-acquired-image-retained");
}

void VulkanRenderer::recoverAcquiredImage(std::uint32_t frameSlot,
                                          std::uint32_t imageIndex,
                                          const char* terminalReason) {
    if (!mayAttemptAcquiredImageRecovery(terminalFailure_)) {
        // Device loss and other terminal renderer failures forbid more queue,
        // command-buffer, or presentation work. Retain the acquired owners.
        acquiredImageResourcesRetained_ = true;
        return;
    }
    if (activeSwapchain_ == nullptr || frameSlot >= kFrameSlotCount ||
        imageIndex >= activeSwapchain_->images.size()) {
        failTerminal("invalid-acquired-image-recovery-state");
        return;
    }

    const bool fallbackRecorded =
        record(frameSlot, imageIndex, StimulusColor::Black).outcome == PresentOutcome::Success;
    const bool fallbackSubmitted =
        fallbackRecorded &&
        submit(frameSlot, imageIndex).outcome == PresentOutcome::Success;
    const AcquiredImageRecoveryPath path = chooseAcquiredImageRecoveryPath(
        fallbackRecorded, fallbackSubmitted, maintenancePresentFencesEnabled_);
    if (path == AcquiredImageRecoveryPath::PresentBlackFallback) {
        // The render pass establishes PRESENT_SRC_KHR before this present call.
        present(frameSlot, imageIndex);
        if (!mayAttemptAcquiredImageRecovery(terminalFailure_)) return;
        requestRecreation();
        if (!replaceSurface() && !terminalFailure_) failTerminal("black-fallback-surface-replacement-failed");
        return;
    }
    if (path == AcquiredImageRecoveryPath::ReleaseWithoutPresent &&
        releaseAcquiredImage(frameSlot, imageIndex)) {
        requestRecreation();
        if (!replaceSurface() && !terminalFailure_) failTerminal("released-image-surface-replacement-failed");
        return;
    }

    // Without a successful layout transition or maintenance image release,
    // keep the acquired image's owner objects alive instead of presenting or
    // destroying an image whose ownership cannot be proven complete.
    acquiredImageResourcesRetained_ = true;
    failTerminal(terminalReason);
}

PresentationOperationResult VulkanRenderer::present(std::uint32_t frameSlot,
                                                     std::uint32_t imageIndex) {
    if (activeSwapchain_ == nullptr || frameSlot >= kFrameSlotCount || imageIndex >= activeSwapchain_->images.size()) {
        return {PresentOutcome::Error, false, 0};
    }
    const VkSemaphore waitSemaphore = activeSwapchain_->renderComplete[imageIndex];
    const VkSwapchainKHR swapchain = activeSwapchain_->handle;
    VkPresentInfoKHR presentInfo{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
    presentInfo.waitSemaphoreCount = 1;
    presentInfo.pWaitSemaphores = &waitSemaphore;
    presentInfo.swapchainCount = 1;
    presentInfo.pSwapchains = &swapchain;
    presentInfo.pImageIndices = &imageIndex;

    VkFence presentFence = VK_NULL_HANDLE;
    VkSwapchainPresentFenceInfoEXT fenceInfoExt{
        VK_STRUCTURE_TYPE_SWAPCHAIN_PRESENT_FENCE_INFO_EXT};

    const auto outcomeForResult = [](VkResult result) {
        if (result == VK_SUCCESS) return PresentOutcome::Success;
        if (result == VK_SUBOPTIMAL_KHR) return PresentOutcome::Suboptimal;
        if (result == VK_ERROR_OUT_OF_DATE_KHR) return PresentOutcome::OutOfDate;
        if (result == VK_ERROR_SURFACE_LOST_KHR) return PresentOutcome::SurfaceLost;
        return PresentOutcome::Error;
    };
    const auto finishPresent = [&](VkResult result) {
        const PresentQueueDisposition disposition = classifyPresentQueueResult(
            static_cast<std::int32_t>(result), VK_SUCCESS, VK_SUBOPTIMAL_KHR,
            VK_ERROR_OUT_OF_DATE_KHR, VK_ERROR_SURFACE_LOST_KHR,
            VK_ERROR_FULL_SCREEN_EXCLUSIVE_MODE_LOST_EXT,
            kPresentTimingQueueFullResult, VK_ERROR_OUT_OF_HOST_MEMORY,
            VK_ERROR_OUT_OF_DEVICE_MEMORY, VK_ERROR_DEVICE_LOST);
        const PresentRecoveryPath recovery =
            choosePresentRecoveryPath(disposition, presentFence != VK_NULL_HANDLE);
        SwapchainResources& swapchainResources = *activeSwapchain_;
        const std::int32_t resultCode = static_cast<std::int32_t>(result);

        if (result == VK_ERROR_SURFACE_LOST_KHR) {
            surfaceReplacementState_.requireReplacement();
        }

        if (recovery == PresentRecoveryPath::WaitForPresentFence) {
            if (swapchainResources.presentComplete[imageIndex] != VK_NULL_HANDLE) {
                acquiredImageResourcesRetained_ = true;
                failTerminal("present-fence-ownership-conflict-resources-retained");
                return PresentationOperationResult{PresentOutcome::Error, true, resultCode};
            }
            swapchainResources.presentComplete[imageIndex] = presentFence;
            presentFence = VK_NULL_HANDLE;
            swapchainResources.presentCompletionUnknown[imageIndex] = false;
        } else if (recovery == PresentRecoveryPath::CoreDeferredRetirement) {
            if (swapchainResources.retirementEvidence ==
                PresentRetirementEvidence::EveryQueuedPresentHasFence) {
                swapchainResources.retirementEvidence =
                    PresentRetirementEvidence::KnownQueuedPresentWithoutFence;
            }
            swapchainResources.presentCompletionUnknown[imageIndex] = false;
        } else if (recovery == PresentRecoveryPath::RetainAcquiredImage) {
            if (presentFence != VK_NULL_HANDLE) {
                vkDestroyFence(device_, presentFence, nullptr);
                presentFence = VK_NULL_HANDLE;
            }
            swapchainResources.retirementEvidence =
                PresentRetirementEvidence::PresentNotEnqueued;
            swapchainResources.presentCompletionUnknown[imageIndex] = false;
            acquiredImageResourcesRetained_ = true;
            setRetirementPath("present-not-enqueued-acquired-image-retained");
            failTerminal("present-not-enqueued-acquired-image-retained");
            return PresentationOperationResult{PresentOutcome::Error, true, resultCode};
        } else {
            if (presentFence != VK_NULL_HANDLE) {
                swapchainResources.presentComplete[imageIndex] = presentFence;
                presentFence = VK_NULL_HANDLE;
            }
            swapchainResources.retirementEvidence =
                disposition == PresentQueueDisposition::DeviceLost
                    ? PresentRetirementEvidence::DeviceLost
                    : PresentRetirementEvidence::UnknownQueueResult;
            swapchainResources.presentCompletionUnknown[imageIndex] = true;
            acquiredImageResourcesRetained_ = true;
            if (disposition == PresentQueueDisposition::DeviceLost) {
                setRetirementPath("device-lost-during-present-resources-retained");
                failTerminal("device-lost-during-present-resources-retained");
            } else {
                setRetirementPath("unknown-present-result-resources-retained");
                failTerminal("unknown-present-result-resources-retained");
            }
            return PresentationOperationResult{PresentOutcome::Error, true, resultCode};
        }

        if (swapchainResources.firstPresentedImage ==
            std::numeric_limits<std::uint32_t>::max()) {
            swapchainResources.firstPresentedImage = imageIndex;
        }
        if (result != VK_SUCCESS && result != VK_SUBOPTIMAL_KHR) {
            logError("vkQueuePresentKHR", result);
        }
        return PresentationOperationResult{outcomeForResult(result), true, resultCode};
    };

    if (maintenancePresentFencesEnabled_) {
        VkFenceCreateInfo fenceInfo{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        VkFence fenceOutput = VK_NULL_HANDLE;
        const VkResult createResult = vkCreateFence(device_, &fenceInfo, nullptr, &fenceOutput);
        presentFence = takeFenceOutputOnSuccess<VkFence>(
            static_cast<std::int32_t>(createResult), static_cast<std::int32_t>(VK_SUCCESS),
            [&fenceOutput]() { return fenceOutput; });
        if (createResult != VK_SUCCESS) {
            logError("vkCreateFence(present-retirement)", createResult);
            if (createResult == VK_ERROR_DEVICE_LOST) {
                acquiredImageResourcesRetained_ = true;
                failTerminal("device-lost-creating-present-fence");
                return {PresentOutcome::Error, true,
                        static_cast<std::int32_t>(createResult)};
            }
            const VkResult releaseResult = vkQueuePresentKHR(presentQueue_, &presentInfo);
            const PresentationOperationResult fallbackResult = finishPresent(releaseResult);
            return maintenanceFenceFailureResult(
                static_cast<std::int32_t>(createResult), fallbackResult);
        }
        // The pinned NDK exposes the EXT declaration. The KHR promotion uses the
        // same structure type and feature ABI; the selected device extension name
        // is still negotiated and enabled independently above.
        fenceInfoExt.swapchainCount = 1;
        fenceInfoExt.pFences = &presentFence;
        presentInfo.pNext = &fenceInfoExt;
    }

    const VkResult result = vkQueuePresentKHR(presentQueue_, &presentInfo);
    return finishPresent(result);
}

bool VulkanRenderer::releaseAcquiredImage(std::uint32_t frameSlot,
                                          std::uint32_t imageIndex) {
    if (terminalFailure_ || !maintenancePresentFencesEnabled_ || !activeSwapchain_ ||
        frameSlot >= kFrameSlotCount || imageIndex >= activeSwapchain_->images.size()) {
        return false;
    }
    auto releaseImages = reinterpret_cast<PFN_vkReleaseSwapchainImagesEXT>(
        vkGetDeviceProcAddr(device_, "vkReleaseSwapchainImagesKHR"));
    if (releaseImages == nullptr) {
        releaseImages = reinterpret_cast<PFN_vkReleaseSwapchainImagesEXT>(
            vkGetDeviceProcAddr(device_, "vkReleaseSwapchainImagesEXT"));
    }
    if (releaseImages == nullptr) return false;

    VkReleaseSwapchainImagesInfoEXT releaseInfo{
        VK_STRUCTURE_TYPE_RELEASE_SWAPCHAIN_IMAGES_INFO_EXT};
    releaseInfo.swapchain = activeSwapchain_->handle;
    releaseInfo.imageIndexCount = 1;
    releaseInfo.pImageIndices = &imageIndex;
    if (releaseImages(device_, &releaseInfo) != VK_SUCCESS) return false;

    // Release does not consume the acquire semaphore. Consume it before the
    // single frame slot can be reused, then let its fence establish graphics
    // queue completion for the teardown path.
    FrameSlot& slot = frameSlots_[frameSlot];
    VkResult result = vkResetFences(device_, 1, &slot.renderComplete);
    if (result != VK_SUCCESS) return false;
    const VkPipelineStageFlags waitStage = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
    VkSubmitInfo consumeAcquire{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    consumeAcquire.waitSemaphoreCount = 1;
    consumeAcquire.pWaitSemaphores = &slot.imageAvailable;
    consumeAcquire.pWaitDstStageMask = &waitStage;
    result = vkQueueSubmit(graphicsQueue_, 1, &consumeAcquire, slot.renderComplete);
    if (result != VK_SUCCESS) {
        logError("vkQueueSubmit(consume-acquire-semaphore)", result);
        return false;
    }
    return true;
}

bool VulkanRenderer::waitForPresentFence(SwapchainResources& swapchain,
                                          std::uint32_t imageIndex,
                                          VkResult* resultOut, bool* hasResultOut) {
    if (hasResultOut != nullptr) *hasResultOut = false;
    if (imageIndex >= swapchain.presentComplete.size()) return false;
    if (swapchain.presentCompletionUnknown[imageIndex]) return false;
    if (swapchain.presentComplete[imageIndex] == VK_NULL_HANDLE) return true;
    const VkResult result = vkWaitForFences(device_, 1, &swapchain.presentComplete[imageIndex],
                                            VK_TRUE, kFenceWaitTimeoutNs);
    if (resultOut != nullptr) *resultOut = result;
    if (hasResultOut != nullptr) *hasResultOut = true;
    if (result != VK_SUCCESS) {
        if (result == VK_TIMEOUT) retirementWaitTimedOut_ = true;
        logError("vkWaitForFences(present-retirement)", result);
        if (result != VK_TIMEOUT) {
            failTerminal(result == VK_ERROR_DEVICE_LOST
                             ? "device-lost-waiting-present-fence"
                             : "present-fence-retirement-unconfirmed");
        }
        return false;
    }
    completePresentFence(swapchain, imageIndex);
    return true;
}

void VulkanRenderer::completePresentFence(SwapchainResources& swapchain,
                                          std::uint32_t imageIndex) {
    if (imageIndex < swapchain.presentComplete.size() &&
        swapchain.presentComplete[imageIndex] != VK_NULL_HANDLE) {
        vkDestroyFence(device_, swapchain.presentComplete[imageIndex], nullptr);
        swapchain.presentComplete[imageIndex] = VK_NULL_HANDLE;
    }
    if (imageIndex < swapchain.presentCompletionUnknown.size()) {
        swapchain.presentCompletionUnknown[imageIndex] = false;
    }
}

bool VulkanRenderer::waitForSwapchainRetirement(std::uint64_t generation) {
    if (!activeSwapchain_ || activeSwapchain_->generation != generation) return false;
    FrameSlot& slot = frameSlots_[frameCoordinator_.currentFrameSlot()];
    const VkResult renderWait = vkWaitForFences(device_, 1, &slot.renderComplete, VK_TRUE,
                                                kFenceWaitTimeoutNs);
    if (renderWait != VK_SUCCESS) {
        if (renderWait == VK_TIMEOUT) retirementWaitTimedOut_ = true;
        logError("vkWaitForFences(retired-render-use)", renderWait);
        if (renderWait != VK_TIMEOUT) {
            failTerminal("retired-render-use-unconfirmed");
        }
        return false;
    }
    for (std::uint32_t imageIndex = 0; imageIndex < activeSwapchain_->images.size(); ++imageIndex) {
        if (!waitForPresentFence(*activeSwapchain_, imageIndex)) return false;
    }
    setRetirementPath("same-surface-present-fence-retired");
    return true;
}

void VulkanRenderer::setRetirementPath(const char* path) {
    std::lock_guard<std::mutex> guard(configurationMutex_);
    retirementPath_ = path == nullptr ? "unknown" : path;
}

bool VulkanRenderer::teardownSurface(bool terminalTeardown) {
    ready_.store(false, std::memory_order_release);
    fifoReady_.store(false, std::memory_order_release);
    if (acquiredImageResourcesRetained_) {
        rendererProcessAdmission().requireRestartRequired();
        return false;
    }
    if (device_ != VK_NULL_HANDLE) {
        // This is a conventional queue/device idle teardown accommodation. It
        // is not a formal presentation-engine retirement proof.
        const char* failurePath = terminalTeardown
                                      ? "terminal-teardown-idle-failed-resources-retained"
                                      : "surface-teardown-idle-failed-resources-retained";
        if (!waitForDeviceIdleForRetirement("vkDeviceWaitIdle(surface-teardown)", failurePath)) {
            return false;
        }
        const auto retirePresentFences = [this](SwapchainResources* swapchain) {
            if (swapchain == nullptr) return true;
            for (std::uint32_t imageIndex = 0;
                 imageIndex < swapchain->presentComplete.size(); ++imageIndex) {
                if (!waitForPresentFence(*swapchain, imageIndex)) return false;
            }
            return true;
        };
        if (!retirePresentFences(activeSwapchain_.get())) {
            failTerminal("present-fence-retirement-unconfirmed-resources-retained");
            return false;
        }
        for (auto& retired : retiredSwapchains_) {
            if (!retirePresentFences(retired.get())) {
                failTerminal("retired-present-fence-unconfirmed-resources-retained");
                return false;
            }
        }
        setRetirementPath(terminalTeardown
                              ? "terminal-teardown-device-idle-no-present-engine-proof"
                              : "surface-teardown-device-idle-no-present-engine-proof");
        if (activeSwapchain_) {
            destroySwapchainResources(activeSwapchain_.get());
            activeSwapchain_.reset();
            publishActiveSwapchainGeneration();
        }
        for (auto& retired : retiredSwapchains_) destroySwapchainResources(retired.get());
        retiredSwapchains_.clear();
    }
    if (surface_ != VK_NULL_HANDLE) {
        vkDestroySurfaceKHR(instance_, surface_, nullptr);
        surface_ = VK_NULL_HANDLE;
    }
    windowRecreationPending_ = false;
    surfaceReplacementState_.onSurfaceTeardownResult(true);
    return true;
}

void VulkanRenderer::destroyDeviceResources() {
    if (device_ == VK_NULL_HANDLE) {
        maintenanceDiagnostics_.clear();
        return;
    }
    // Callers must first establish quiescence with teardownSurface.
    for (FrameSlot& slot : frameSlots_) {
        if (slot.renderComplete != VK_NULL_HANDLE) vkDestroyFence(device_, slot.renderComplete, nullptr);
        if (slot.imageAcquired != VK_NULL_HANDLE) vkDestroyFence(device_, slot.imageAcquired, nullptr);
        if (slot.imageAvailable != VK_NULL_HANDLE) vkDestroySemaphore(device_, slot.imageAvailable, nullptr);
        slot = FrameSlot{};
    }
    if (commandPool_ != VK_NULL_HANDLE) {
        vkDestroyCommandPool(device_, commandPool_, nullptr);
        commandPool_ = VK_NULL_HANDLE;
    }
    maintenanceDiagnostics_.clear();
    vkDestroyDevice(device_, nullptr);
    device_ = VK_NULL_HANDLE;
    graphicsQueue_ = VK_NULL_HANDLE;
    presentQueue_ = VK_NULL_HANDLE;
}

bool VulkanRenderer::waitForDeviceIdleForRetirement(const char* operation,
                                                    const char* failureRetirementPath) {
    const VkResult result = vkDeviceWaitIdle(device_);
    const DeviceIdleDisposition disposition = classifyDeviceIdleResult(
        static_cast<std::int32_t>(result), static_cast<std::int32_t>(VK_SUCCESS),
        static_cast<std::int32_t>(VK_ERROR_DEVICE_LOST));
    if (!permitsDeviceResourceRetirement(disposition)) {
        logError(operation, result);
        setRetirementPath(failureRetirementPath);
        failTerminal("device-idle-wait-failed-resources-retained");
        return false;
    }
    if (disposition == DeviceIdleDisposition::DeviceLost) {
        // Vulkan treats device-lost as success when determining whether
        // resources are still in use by the device. The renderer remains terminal.
        logError(operation, result);
        failTerminal("device-lost-during-resource-retirement");
    }
    return true;
}

}  // namespace screen_latency
