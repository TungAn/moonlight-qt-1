// Display timing feedback for fixed-refresh pacing through
// VK_GOOGLE_display_timing. Adapted from Nonary's moonlight-qt fork
// (https://github.com/Nonary/moonlight-qt, vulkantiming.{h,cpp}); GPLv3 like
// the rest of this project. Only its display-timing path is used here.
#pragma once

#include "pacer/vrr/vrrtypes.h"

#include <vulkan/vulkan.h>

#include <array>
#include <cstdint>
#include <deque>

// libplacebo presents inside pl_swapchain_submit_frame(), so the present
// cannot carry our identity directly. bridge() wraps the Vulkan loader the
// instance is created with; the wrapper tags the presents of an observed
// device with VkPresentTimesInfoGOOGLE and leaves every other call alone.
//
// Gamescope reports its predicted scanout refresh as the actual present time.
// That is a refresh instant on the display's grid, which is what
// fixed-refresh pacing needs.
class VulkanTiming {
public:
    ~VulkanTiming();

    // Wrap `loader` for an instance about to be created. Returns the function
    // to hand to the instance and device creation.
    static PFN_vkGetInstanceProcAddr bridge(PFN_vkGetInstanceProcAddr loader);

    // Observe presents on `device`, created through the bridge with
    // VK_GOOGLE_display_timing enabled.
    bool initialize(VkDevice device);

    // Tag the next present on this device with `id` (nonzero). Called on the
    // thread that presents, immediately before it presents.
    void begin(uint64_t id);
    // After that present: the id it was accepted with (0 when it was not
    // tagged or failed). Collects display times reported since.
    uint64_t finish(bool presented);
    // The next collected display time, oldest first.
    bool poll(Vrr::DisplayedPresent& displayed);
    // Forget pending presents, e.g. after a swapchain change.
    void reset();

private:
    struct Pending {
        uint32_t token = 0;
        uint64_t id = 0;
        uint64_t submittedUs = 0;
    };

    static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL instanceProc(VkInstance, const char*);
    static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL deviceProc(VkDevice, const char*);
    static VKAPI_ATTR void VKAPI_CALL getQueue(VkDevice, uint32_t, uint32_t, VkQueue*);
    static VKAPI_ATTR void VKAPI_CALL getQueue2(VkDevice, const VkDeviceQueueInfo2*, VkQueue*);
    static VKAPI_ATTR void VKAPI_CALL destroyDevice(VkDevice, const VkAllocationCallbacks*);
    static VKAPI_ATTR VkResult VKAPI_CALL present(VkQueue, const VkPresentInfoKHR*);
    static PFN_vkVoidFunction intercept(const char*, PFN_vkVoidFunction);

    VkResult presentFrame(PFN_vkQueuePresentKHR next, VkQueue queue, const VkPresentInfoKHR* info);
    void collect();

    VkDevice m_Device = VK_NULL_HANDLE;
    VkSwapchainKHR m_Swapchain = VK_NULL_HANDLE;
    PFN_vkGetPastPresentationTimingGOOGLE m_GetTimings = nullptr;
    std::array<Pending, 256> m_Pending{};
    size_t m_Next = 0;
    uint32_t m_Token = 0;
    uint64_t m_ArmedId = 0;
    uint64_t m_AcceptedId = 0;
    int64_t m_OffsetUs = 0;
    bool m_HaveOffset = false;
    // The first report after a reset can describe a present queued before it.
    bool m_SkipFirst = true;
    std::deque<Vrr::DisplayedPresent> m_Completed;
};
