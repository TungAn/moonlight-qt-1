// Adapted from Nonary's moonlight-qt fork (vulkantiming.cpp); see vulkantiming.h.
#include "vulkantiming.h"

#include <Limelight.h>

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <unordered_map>

#include <time.h>

namespace {

std::atomic<PFN_vkGetInstanceProcAddr> s_Loader{nullptr};
std::atomic<PFN_vkGetDeviceProcAddr> s_DeviceLoader{nullptr};
std::mutex s_DispatchLock;
std::unordered_map<VkQueue, VkDevice> s_QueueDevices;
std::unordered_map<VkDevice, VulkanTiming*> s_Observers;
// The device whose queues were last fetched through the bridge.
VkDevice s_LastDevice = VK_NULL_HANDLE;

bool accepted(VkResult result)
{
    return result == VK_SUCCESS || result == VK_SUBOPTIMAL_KHR;
}

}

PFN_vkGetInstanceProcAddr VulkanTiming::bridge(PFN_vkGetInstanceProcAddr loader)
{
    if (!loader) {
        return loader;
    }
    // One renderer exists at a time; a later one may load the Vulkan library
    // anew, at a different address.
    s_Loader.store(loader);
    return instanceProc;
}

PFN_vkVoidFunction VulkanTiming::intercept(const char* name, PFN_vkVoidFunction next)
{
    if (!next) {
        return nullptr;
    }
#define HOOK(n, f) if (!std::strcmp(name, n)) return reinterpret_cast<PFN_vkVoidFunction>(f)
    HOOK("vkGetDeviceProcAddr", deviceProc);
    HOOK("vkGetDeviceQueue", getQueue);
    HOOK("vkGetDeviceQueue2", getQueue2);
    HOOK("vkQueuePresentKHR", present);
    HOOK("vkDestroyDevice", destroyDevice);
#undef HOOK
    return next;
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL VulkanTiming::instanceProc(VkInstance instance, const char* name)
{
    const PFN_vkGetInstanceProcAddr loader = s_Loader.load();
    if (instance) {
        s_DeviceLoader.store(reinterpret_cast<PFN_vkGetDeviceProcAddr>(loader(instance, "vkGetDeviceProcAddr")));
    }
    return intercept(name, loader(instance, name));
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL VulkanTiming::deviceProc(VkDevice device, const char* name)
{
    return intercept(name, s_DeviceLoader.load()(device, name));
}

VKAPI_ATTR void VKAPI_CALL VulkanTiming::getQueue(VkDevice device, uint32_t family, uint32_t index, VkQueue* queue)
{
    auto next = reinterpret_cast<PFN_vkGetDeviceQueue>(s_DeviceLoader.load()(device, "vkGetDeviceQueue"));
    next(device, family, index, queue);
    std::lock_guard<std::mutex> lock(s_DispatchLock);
    if (*queue) {
        s_QueueDevices[*queue] = device;
    }
    s_LastDevice = device;
}

VKAPI_ATTR void VKAPI_CALL VulkanTiming::getQueue2(VkDevice device, const VkDeviceQueueInfo2* info, VkQueue* queue)
{
    auto next = reinterpret_cast<PFN_vkGetDeviceQueue2>(s_DeviceLoader.load()(device, "vkGetDeviceQueue2"));
    next(device, info, queue);
    std::lock_guard<std::mutex> lock(s_DispatchLock);
    if (*queue) {
        s_QueueDevices[*queue] = device;
    }
    s_LastDevice = device;
}

VKAPI_ATTR void VKAPI_CALL VulkanTiming::destroyDevice(VkDevice device, const VkAllocationCallbacks* allocator)
{
    auto next = reinterpret_cast<PFN_vkDestroyDevice>(s_DeviceLoader.load()(device, "vkDestroyDevice"));
    {
        std::lock_guard<std::mutex> lock(s_DispatchLock);
        s_Observers.erase(device);
        if (s_LastDevice == device) {
            s_LastDevice = VK_NULL_HANDLE;
        }
        for (auto it = s_QueueDevices.begin(); it != s_QueueDevices.end();) {
            if (it->second == device) {
                it = s_QueueDevices.erase(it);
            }
            else {
                ++it;
            }
        }
    }
    next(device, allocator);
}

VKAPI_ATTR VkResult VKAPI_CALL VulkanTiming::present(VkQueue queue, const VkPresentInfoKHR* info)
{
    VkDevice device;
    VulkanTiming* observer = nullptr;
    {
        std::lock_guard<std::mutex> lock(s_DispatchLock);
        // Every queue fetched through the bridge is known; any other belongs
        // to the one device in use.
        const auto it = s_QueueDevices.find(queue);
        device = it != s_QueueDevices.end() ? it->second : s_LastDevice;
        if (device == VK_NULL_HANDLE) {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        const auto found = s_Observers.find(device);
        if (found != s_Observers.end()) {
            observer = found->second;
        }
    }
    auto next = reinterpret_cast<PFN_vkQueuePresentKHR>(s_DeviceLoader.load()(device, "vkQueuePresentKHR"));
    return observer ? observer->presentFrame(next, queue, info) : next(queue, info);
}

bool VulkanTiming::initialize(VkDevice device)
{
    const PFN_vkGetDeviceProcAddr loader = s_DeviceLoader.load();
    if (!loader || !device) {
        return false;
    }
    m_GetTimings = reinterpret_cast<PFN_vkGetPastPresentationTimingGOOGLE>(
        loader(device, "vkGetPastPresentationTimingGOOGLE"));
    if (!m_GetTimings) {
        return false;
    }
    m_Device = device;
    std::lock_guard<std::mutex> lock(s_DispatchLock);
    s_Observers[device] = this;
    return true;
}

VulkanTiming::~VulkanTiming()
{
    // The renderer stops its presenting thread before destroying this.
    std::lock_guard<std::mutex> lock(s_DispatchLock);
    const auto it = s_Observers.find(m_Device);
    if (it != s_Observers.end() && it->second == this) {
        s_Observers.erase(it);
    }
}

void VulkanTiming::begin(uint64_t id)
{
    m_ArmedId = id;
    m_AcceptedId = 0;
}

void VulkanTiming::reset()
{
    m_Pending = {};
    m_Completed.clear();
    m_Swapchain = VK_NULL_HANDLE;
    m_Next = 0;
    m_SkipFirst = true;
}

VkResult VulkanTiming::presentFrame(PFN_vkQueuePresentKHR next, VkQueue queue, const VkPresentInfoKHR* info)
{
    const uint64_t id = m_ArmedId;
    m_ArmedId = 0;
    if (!id || info->swapchainCount != 1) {
        return next(queue, info);
    }
    // Keep a timing request someone else already made.
    for (auto* p = static_cast<const VkBaseInStructure*>(info->pNext); p; p = p->pNext) {
        if (p->sType == VK_STRUCTURE_TYPE_PRESENT_TIMES_INFO_GOOGLE) {
            return next(queue, info);
        }
    }
    if (m_Swapchain != info->pSwapchains[0]) {
        reset();
        m_Swapchain = info->pSwapchains[0];
    }
    if (!++m_Token) {
        ++m_Token;
    }
    VkPresentTimeGOOGLE time{m_Token, 0};
    VkPresentTimesInfoGOOGLE times{VK_STRUCTURE_TYPE_PRESENT_TIMES_INFO_GOOGLE, info->pNext, 1, &time};
    VkPresentInfoKHR tagged = *info;
    tagged.pNext = &times;
    const uint64_t submittedUs = LiGetMicroseconds();
    const VkResult result = next(queue, &tagged);
    if (accepted(result) && (!info->pResults || accepted(info->pResults[0]))) {
        m_Pending[m_Next++ % m_Pending.size()] = {m_Token, id, submittedUs};
        m_AcceptedId = id;
    }
    else {
        reset();
    }
    return result;
}

void VulkanTiming::collect()
{
    if (!m_Swapchain) {
        return;
    }
    // Gamescope consumes the records it returns: query the count, then ask
    // for exactly that many.
    uint32_t count = 0;
    if (m_GetTimings(m_Device, m_Swapchain, &count, nullptr) != VK_SUCCESS || count == 0 || count > 256) {
        return;
    }
    std::array<VkPastPresentationTimingGOOGLE, 256> times{};
    const VkResult result = m_GetTimings(m_Device, m_Swapchain, &count, times.data());
    if (result != VK_SUCCESS && result != VK_INCOMPLETE) {
        return;
    }
    count = (std::min)(count, uint32_t(times.size()));

    // Present times are CLOCK_MONOTONIC. Map them onto the client clock with
    // a bracketed sample; a slow sample would make every time uncertain.
    const uint64_t beforeUs = LiGetMicroseconds();
    timespec clock{};
    if (clock_gettime(CLOCK_MONOTONIC, &clock) != 0) {
        return;
    }
    const uint64_t observedUs = LiGetMicroseconds();
    if (observedUs < beforeUs || observedUs - beforeUs > 998) {
        return;
    }
    const int64_t offsetUs = int64_t(beforeUs + (observedUs - beforeUs) / 2) -
        (int64_t(clock.tv_sec) * 1000000 + clock.tv_nsec / 1000);
    const bool clockJump = m_HaveOffset && std::llabs(offsetUs - m_OffsetUs) > 1000;
    m_OffsetUs = offsetUs;
    m_HaveOffset = true;
    if (clockJump) {
        reset();
        return;
    }
    const uint64_t uncertaintyUs = (observedUs - beforeUs + 1) / 2 + 1;

    std::sort(times.begin(), times.begin() + count, [](const VkPastPresentationTimingGOOGLE& a,
                                                       const VkPastPresentationTimingGOOGLE& b) {
        return a.actualPresentTime < b.actualPresentTime;
    });
    for (uint32_t i = 0; i < count; ++i) {
        const VkPastPresentationTimingGOOGLE& t = times[i];
        auto pending = std::find_if(m_Pending.begin(), m_Pending.end(), [&](const Pending& p) {
            return p.token && p.token == t.presentID;
        });
        if (pending == m_Pending.end()) {
            continue;
        }
        const Pending matched = *pending;
        *pending = Pending{};
        const int64_t displayUs = int64_t(t.actualPresentTime / 1000) + offsetUs;
        // Reject times that cannot be this present's: missing, before its
        // submission, in the future, or too old to place on the grid.
        if (!t.actualPresentTime || displayUs <= 0 || uint64_t(displayUs) < matched.submittedUs ||
                uint64_t(displayUs) > observedUs || observedUs - uint64_t(displayUs) > 100000) {
            continue;
        }
        if (m_SkipFirst) {
            m_SkipFirst = false;
            continue;
        }
        if (m_Completed.size() == 64) {
            m_Completed.pop_front();
        }
        Vrr::DisplayedPresent displayed;
        displayed.presentId = matched.id;
        displayed.displayUs = uint64_t(displayUs);
        displayed.uncertaintyUs = uncertaintyUs;
        m_Completed.push_back(displayed);
    }
}

uint64_t VulkanTiming::finish(bool presented)
{
    m_ArmedId = 0;
    const uint64_t id = presented ? m_AcceptedId : 0;
    m_AcceptedId = 0;
    if (id) {
        collect();
    }
    return id;
}

bool VulkanTiming::poll(Vrr::DisplayedPresent& displayed)
{
    if (m_Completed.empty()) {
        return false;
    }
    displayed = m_Completed.front();
    m_Completed.pop_front();
    return true;
}
