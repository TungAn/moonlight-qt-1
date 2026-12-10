#pragma once

// Frame generation for the libplacebo Vulkan renderer (Windows).
//
// Pyrolight contains no frame generation algorithm. An optional plugin
// (pyrolight-lsfg.dll next to Pyrolight.exe, implementing
// framegen/pyrolight_framegen.h) owns its own Vulkan device on the same GPU
// and exports a two-layer source image, a destination image and a timeline
// semaphore as opaque Win32 handles. This class imports them into the
// renderer's device, renders each decoded frame into an intermediate texture,
// copies it into the source image, and copies every generated frame out into
// textures that the renderer presents with its own pacing.

#ifndef VK_USE_PLATFORM_WIN32_KHR
#define VK_USE_PLATFORM_WIN32_KHR
#endif

#include "renderer.h"
#include "framegen/pyrolight_framegen.h"

#include <libplacebo/renderer.h>
#include <libplacebo/vulkan.h>

// The Win32 external handle declarations, even if vulkan.h was first
// included without VK_USE_PLATFORM_WIN32_KHR
#include <windows.h>
#include <vulkan/vulkan_win32.h>

#include <atomic>
#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

class PlVkFrameGenerator {
public:
    static constexpr int k_MaxMultiplier = 4;

    // Device extensions the renderer must enable for frame generation
    static const std::vector<const char*>& requiredDeviceExtensions();

    // Returns nullptr (after logging why) if frame generation is unavailable:
    // no plugin, no shader DLL, missing device support or a plugin failure.
    static std::unique_ptr<PlVkFrameGenerator> create(pl_vulkan vulkan,
                                                      const FRAMEGEN_PARAMETERS& params);
    ~PlVkFrameGenerator();

    int multiplier() const { return m_Multiplier; }

    // GPU timeline of completed frames, measured on a background thread from
    // the semaphore signals: libplacebo's render of the source frame, the copy
    // into the plugin's source image, generation by the plugin, and the copy of
    // the last generated frame out of it. Totals in microseconds.
    struct GpuTiming {
        uint64_t samples = 0;
        uint64_t copyInUs = 0;
        uint64_t generateUs = 0;
        uint64_t copyOutUs = 0;
    };
    GpuTiming gpuTiming() const;

    struct Output {
        // Generated frames in display order, followed by the source frame.
        // All are full-range RGB in `color`.
        pl_tex generated[k_MaxMultiplier - 1] = {};
        int generatedCount = 0;
        pl_tex real = nullptr;
        pl_color_space color = {};
    };

    // Render `source` (without overlays) into the intermediate texture,
    // generate the frames between the previous and this frame, and copy them
    // into renderer-owned textures. GPU work is only submitted; libplacebo
    // waits for it when the textures are used. Returns false if frame
    // generation failed and must be disabled for this renderer.
    bool process(pl_renderer renderer, const pl_frame& source, Output& output);

private:
    PlVkFrameGenerator() = default;

    bool initialize(pl_vulkan vulkan, const FRAMEGEN_PARAMETERS& params);
    bool loadDeviceFunctions();
    bool ensureContext(int width, int height, bool hdr);
    void destroyContext();
    bool importImage(void* handle, uint32_t layers, VkImageUsageFlags usage,
                     VkImage* image, VkDeviceMemory* memory);
    bool importSemaphore(void* handle);
    bool submitCopy(VkCommandBuffer cmd,
                    const VkSemaphore* waitSemaphores, const uint64_t* waitValues, uint32_t waitCount,
                    const VkSemaphore* signalSemaphores, const uint64_t* signalValues, uint32_t signalCount);
    VkCommandBuffer nextCommandBuffer();
    bool waitLocal(uint64_t value);
    void abortIteration();
    void timingLoop();
    void drainTiming();
    bool waitSemaphore(VkSemaphore semaphore, uint64_t value, uint64_t timeoutNs);

    const PyroFgApi* m_Api = nullptr;
    PyroFgInstance* m_Instance = nullptr;
    PyroFgContext* m_Context = nullptr;

    pl_vulkan m_Vulkan = nullptr;
    int m_Multiplier = 1;
    float m_FlowScale = 1.0f;
    bool m_PerformanceMode = false;

    // Current context shape
    int m_Width = 0;
    int m_Height = 0;
    bool m_Hdr = false;
    VkFormat m_Format = VK_FORMAT_UNDEFINED;
    pl_color_space m_WorkColor = {};

    // Shared resources imported from the plugin
    VkImage m_SourceImage = VK_NULL_HANDLE;
    VkDeviceMemory m_SourceMemory = VK_NULL_HANDLE;
    VkImage m_DestinationImage = VK_NULL_HANDLE;
    VkDeviceMemory m_DestinationMemory = VK_NULL_HANDLE;
    VkSemaphore m_Sync = VK_NULL_HANDLE;
    uint64_t m_SyncValue = 0;
    uint64_t m_LastReadyValue = 0;
    uint64_t m_LastSourceReady = 0;
    uint64_t m_Iteration = 0;

    // Renderer-owned textures
    pl_tex m_Real = nullptr;
    pl_tex m_Generated[k_MaxMultiplier - 1] = {};

    // Synchronization with libplacebo and our own copy submissions
    VkSemaphore m_Local = VK_NULL_HANDLE;
    uint64_t m_LocalValue = 0;
    VkQueue m_Queue = VK_NULL_HANDLE;
    uint32_t m_QueueFamily = 0;
    VkCommandPool m_CommandPool = VK_NULL_HANDLE;
    static constexpr int k_CommandBufferCount = 2 * k_MaxMultiplier;
    VkCommandBuffer m_CommandBuffers[k_CommandBufferCount] = {};
    uint64_t m_CommandBufferValues[k_CommandBufferCount] = {};
    int m_NextCommandBuffer = 0;

    // GPU timing thread
    struct TimingSample {
        uint64_t realRendered;   // m_Local
        uint64_t sourceReady;    // m_Sync
        uint64_t lastReady;      // m_Sync
        uint64_t lastCopied;     // m_Local
    };
    std::thread m_TimingThread;
    std::mutex m_TimingLock;
    std::condition_variable m_TimingCv;
    std::deque<TimingSample> m_TimingQueue;
    bool m_TimingStop = false;
    bool m_TimingBusy = false;
    std::atomic<uint64_t> m_TimingSamples { 0 };
    std::atomic<uint64_t> m_TimingCopyInUs { 0 };
    std::atomic<uint64_t> m_TimingGenerateUs { 0 };
    std::atomic<uint64_t> m_TimingCopyOutUs { 0 };

    // Vulkan functions
    PFN_vkGetPhysicalDeviceMemoryProperties fn_vkGetPhysicalDeviceMemoryProperties = nullptr;
    PFN_vkCreateImage fn_vkCreateImage = nullptr;
    PFN_vkDestroyImage fn_vkDestroyImage = nullptr;
    PFN_vkGetImageMemoryRequirements fn_vkGetImageMemoryRequirements = nullptr;
    PFN_vkAllocateMemory fn_vkAllocateMemory = nullptr;
    PFN_vkFreeMemory fn_vkFreeMemory = nullptr;
    PFN_vkBindImageMemory fn_vkBindImageMemory = nullptr;
    PFN_vkCreateSemaphore fn_vkCreateSemaphore = nullptr;
    PFN_vkDestroySemaphore fn_vkDestroySemaphore = nullptr;
    PFN_vkImportSemaphoreWin32HandleKHR fn_vkImportSemaphoreWin32HandleKHR = nullptr;
    PFN_vkWaitSemaphores fn_vkWaitSemaphores = nullptr;
    PFN_vkSignalSemaphore fn_vkSignalSemaphore = nullptr;
    PFN_vkGetDeviceQueue fn_vkGetDeviceQueue = nullptr;
    PFN_vkCreateCommandPool fn_vkCreateCommandPool = nullptr;
    PFN_vkDestroyCommandPool fn_vkDestroyCommandPool = nullptr;
    PFN_vkAllocateCommandBuffers fn_vkAllocateCommandBuffers = nullptr;
    PFN_vkResetCommandBuffer fn_vkResetCommandBuffer = nullptr;
    PFN_vkBeginCommandBuffer fn_vkBeginCommandBuffer = nullptr;
    PFN_vkEndCommandBuffer fn_vkEndCommandBuffer = nullptr;
    PFN_vkCmdPipelineBarrier fn_vkCmdPipelineBarrier = nullptr;
    PFN_vkCmdCopyImage fn_vkCmdCopyImage = nullptr;
    PFN_vkQueueSubmit fn_vkQueueSubmit = nullptr;
};
