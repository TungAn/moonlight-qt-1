#include "plvk.h"

#include "streaming/session.h"
#include "plvkcolorrange.h"
#include "streaming/streamutils.h"
#include "utils.h"
#ifdef HAVE_VULKAN_TIMING
#include "vulkantiming.h"
#endif

// Implementation in plvk_c.c
#define PL_LIBAV_IMPLEMENTATION 0
#include <libplacebo/utils/libav.h>

#include <SDL_vulkan.h>

extern "C" {
#include <libavutil/hwcontext_drm.h>
#include <libavutil/hwcontext_vulkan.h>
}

#include <algorithm>
#include <set>
#include <string.h>
#include <vector>

#ifndef VK_KHR_video_decode_av1
#define VK_KHR_VIDEO_DECODE_AV1_EXTENSION_NAME "VK_KHR_video_decode_av1"
#define VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR ((VkVideoCodecOperationFlagBitsKHR)0x00000004)
#endif

#ifdef HAVE_DRM_MASTER_HOOKS
extern "C" {
void lockDrmMaster();
void unlockDrmMaster();
}
#endif

// Many operations like setting a display mode or creating a swapchain
// may require the Vulkan implementation to have DRM master in a KMSDRM
// environment. Since this will not necessarily be the case during decoder
// probing (when the Qt UI is still rendering), we need to grab the DRM
// master lock to prevent Qt from taking it out from under us.
class DrmMasterLocker {
public:
    DrmMasterLocker() {
#ifdef HAVE_DRM_MASTER_HOOKS
        lockDrmMaster();
#endif
    }

    ~DrmMasterLocker() {
#ifdef HAVE_DRM_MASTER_HOOKS
        unlockDrmMaster();
#endif
    }

    // Disallow copies and moves
    DrmMasterLocker(const DrmMasterLocker&) = delete;
    DrmMasterLocker& operator=(const DrmMasterLocker&) = delete;
    DrmMasterLocker(DrmMasterLocker&&) noexcept = delete;
    DrmMasterLocker& operator=(DrmMasterLocker&&) noexcept = delete;
};

// Fixed-refresh pacing places frames on the refresh grid it learns from the
// display times of earlier presents.
static bool wantsDisplayTiming(PDECODER_PARAMETERS params)
{
    return params->vrr.fixedRefresh && !params->vrr.enabled && params->enableVsync && !params->testOnly;
}

// The Gamescope WSI layer is active inside Gamescope unless the user
// explicitly turned it off, so only an explicit 0 rules it out here.
static bool mayUseGamescopeWsi()
{
    const bool gamescope = qEnvironmentVariableIsSet("GAMESCOPE_WAYLAND_DISPLAY") ||
                           qgetenv("XDG_CURRENT_DESKTOP").toLower().contains("gamescope");
    return gamescope && qgetenv("ENABLE_GAMESCOPE_WSI") != "0";
}

#if LIBAVUTIL_VERSION_INT < AV_VERSION_INT(60, 26, 100)
static const char *k_OptionalDeviceExtensions[] = {
    /* Misc or required by other extensions */
    //VK_KHR_PORTABILITY_SUBSET_EXTENSION_NAME,
    VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME,
    VK_KHR_SAMPLER_YCBCR_CONVERSION_EXTENSION_NAME,
    VK_EXT_DESCRIPTOR_BUFFER_EXTENSION_NAME,
    VK_EXT_PHYSICAL_DEVICE_DRM_EXTENSION_NAME,
    VK_EXT_SHADER_ATOMIC_FLOAT_EXTENSION_NAME,
    VK_KHR_COOPERATIVE_MATRIX_EXTENSION_NAME,

    /* Imports/exports */
    VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME,
    VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME,
    VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME,
    VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME,
    VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME,
#ifdef Q_OS_WIN32
    VK_KHR_EXTERNAL_MEMORY_WIN32_EXTENSION_NAME,
    VK_KHR_EXTERNAL_SEMAPHORE_WIN32_EXTENSION_NAME,
#endif

    /* Video encoding/decoding */
    VK_KHR_VIDEO_QUEUE_EXTENSION_NAME,
    VK_KHR_VIDEO_DECODE_QUEUE_EXTENSION_NAME,
    VK_KHR_VIDEO_DECODE_H264_EXTENSION_NAME,
    VK_KHR_VIDEO_DECODE_H265_EXTENSION_NAME,
#if LIBAVCODEC_VERSION_MAJOR >= 61
    VK_KHR_VIDEO_DECODE_AV1_EXTENSION_NAME, // FFmpeg 7.0 uses the official Khronos AV1 extension
#else
    "VK_MESA_video_decode_av1", // FFmpeg 6.1 uses the Mesa AV1 extension
#endif
};
#endif

static void pl_log_cb(void*, enum pl_log_level level, const char *msg)
{
    switch (level) {
    case PL_LOG_FATAL:
        SDL_LogCritical(SDL_LOG_CATEGORY_APPLICATION, "libplacebo: %s", msg);
        break;
    case PL_LOG_ERR:
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "libplacebo: %s", msg);
        break;
    case PL_LOG_WARN:
        if (strncmp(msg, "Masking `", 9) == 0) {
            return;
        }
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "libplacebo: %s", msg);
        break;
    case PL_LOG_INFO:
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "libplacebo: %s", msg);
        break;
    case PL_LOG_DEBUG:
        SDL_LogDebug(SDL_LOG_CATEGORY_APPLICATION, "libplacebo: %s", msg);
        break;
    case PL_LOG_NONE:
    case PL_LOG_TRACE:
        SDL_LogVerbose(SDL_LOG_CATEGORY_APPLICATION, "libplacebo: %s", msg);
        break;
    }
}

void PlVkRenderer::lockQueue(struct AVHWDeviceContext *dev_ctx, uint32_t queue_family, uint32_t index)
{
    auto me = (PlVkRenderer*)dev_ctx->user_opaque;
    me->m_Vulkan->lock_queue(me->m_Vulkan, queue_family, index);
}

void PlVkRenderer::unlockQueue(struct AVHWDeviceContext *dev_ctx, uint32_t queue_family, uint32_t index)
{
    auto me = (PlVkRenderer*)dev_ctx->user_opaque;
    me->m_Vulkan->unlock_queue(me->m_Vulkan, queue_family, index);
}

void PlVkRenderer::overlayUploadComplete(void* opaque)
{
    SDL_FreeSurface((SDL_Surface*)opaque);
}

PlVkRenderer::PlVkRenderer(AVHWDeviceType hwDeviceType, IFFmpegRenderer *backendRenderer) :
    IFFmpegRenderer(RendererType::Vulkan),
    m_Backend(backendRenderer),
    m_HwDeviceType(hwDeviceType)
{
    bool ok;

    pl_log_params logParams = pl_log_default_params;
    logParams.log_cb = pl_log_cb;
    logParams.log_level = (pl_log_level)qEnvironmentVariableIntValue("PLVK_LOG_LEVEL", &ok);
    if (!ok) {
#ifdef QT_DEBUG
        logParams.log_level = PL_LOG_DEBUG;
#else
        logParams.log_level = PL_LOG_WARN;
#endif
    }

    m_Log = pl_log_create(PL_API_VER, &logParams);
}

PlVkRenderer::~PlVkRenderer()
{
    // The render context must have been cleaned up by now
    SDL_assert(!m_HasPendingSwapchainFrame);
#ifdef HAVE_VULKAN_TIMING
    m_DisplayTiming.reset();
#endif

    if (m_Vulkan != nullptr) {
#ifdef Q_OS_WIN32
        // Frame generation textures and queue work belong to this device
        if (m_FrameGenState != FgNotRequested) {
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "Frame generation summary: %llu frames presented, %llu of them generated; "
                        "average %.2f ms generating and %.2f ms per source frame; "
                        "GPU %.2f ms copy in, %.2f ms lsfg, %.2f ms copy out",
                        (unsigned long long)m_FrameGenPresented.load(),
                        (unsigned long long)m_FrameGenGenerated.load(),
                        m_FrameGenSourceFrames ? m_FrameGenProcessUs / 1000.0 / m_FrameGenSourceFrames : 0.0,
                        m_FrameGenSourceFrames ? m_FrameGenTotalUs / 1000.0 / m_FrameGenSourceFrames : 0.0,
                        m_FrameGenGpuSamples ? m_FrameGenGpuCopyInUs / 1000.0 / m_FrameGenGpuSamples : 0.0,
                        m_FrameGenGpuSamples ? m_FrameGenGpuGenerateUs / 1000.0 / m_FrameGenGpuSamples : 0.0,
                        m_FrameGenGpuSamples ? m_FrameGenGpuCopyOutUs / 1000.0 / m_FrameGenGpuSamples : 0.0);
        }
        m_FrameGen.reset();
#endif

#ifdef PLVK_USE_EARLY_RENDER_TO_WAIT
        pl_tex_destroy(m_Vulkan->gpu, &m_EmptyOverlay.tex);
#endif

        for (int i = 0; i < (int)SDL_arraysize(m_Overlays); i++) {
            pl_tex_destroy(m_Vulkan->gpu, &m_Overlays[i].overlay.tex);
            pl_tex_destroy(m_Vulkan->gpu, &m_Overlays[i].stagingOverlay.tex);
        }

        for (int i = 0; i < (int)SDL_arraysize(m_Textures); i++) {
            pl_tex_destroy(m_Vulkan->gpu, &m_Textures[i]);
        }

        pl_tex_destroy(m_Vulkan->gpu, &m_VrrTarget);
    }

    {
        // Hold DRM master in case the Vulkan implmentation wants to restore DRM state
        DrmMasterLocker locker;

        pl_renderer_destroy(&m_Renderer);
        pl_swapchain_destroy(&m_Swapchain);
#ifdef Q_OS_DARWIN
        m_MetalTextureFactory.reset();
#endif
        av_buffer_unref(&m_HwDeviceCtx);
        pl_vulkan_destroy(&m_Vulkan);

        // This surface was created by SDL, so there's no libplacebo API to destroy it
        if (fn_vkDestroySurfaceKHR && m_VkSurface) {
            fn_vkDestroySurfaceKHR(m_PlVkInstance->instance, m_VkSurface, nullptr);
        }

        pl_vk_inst_destroy(&m_PlVkInstance);
    }

    // m_Log must always be the last object destroyed
    pl_log_destroy(&m_Log);
}

bool PlVkRenderer::chooseVulkanDevice(PDECODER_PARAMETERS params, bool hdrOutputRequired)
{
    uint32_t physicalDeviceCount = 0;
    fn_vkEnumeratePhysicalDevices(m_PlVkInstance->instance, &physicalDeviceCount, nullptr);
    std::vector<VkPhysicalDevice> physicalDevices(physicalDeviceCount);
    fn_vkEnumeratePhysicalDevices(m_PlVkInstance->instance, &physicalDeviceCount, physicalDevices.data());

    std::set<uint32_t> devicesTried;
    VkPhysicalDeviceProperties deviceProps;

    if (physicalDeviceCount == 0) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "No Vulkan devices found!");
        m_InitFailureReason = InitFailureReason::NoSoftwareSupport;
        return false;
    }

    // First, try the first device in the list to support device selection layers
    // that put the user's preferred GPU in the first slot.
    fn_vkGetPhysicalDeviceProperties(physicalDevices[0], &deviceProps);
    if (tryInitializeDevice(physicalDevices[0], &deviceProps, params, hdrOutputRequired)) {
        return true;
    }
    devicesTried.emplace(0);

    // Next, we'll try to match an integrated GPU, since we want to minimize
    // power consumption and inter-GPU copies.
    for (uint32_t i = 0; i < physicalDeviceCount; i++) {
        // Skip devices we've already tried
        if (devicesTried.find(i) != devicesTried.end()) {
            continue;
        }

        VkPhysicalDeviceProperties deviceProps;
        fn_vkGetPhysicalDeviceProperties(physicalDevices[i], &deviceProps);
        if (deviceProps.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU) {
            if (tryInitializeDevice(physicalDevices[i], &deviceProps, params, hdrOutputRequired)) {
                return true;
            }
            devicesTried.emplace(i);
        }
    }

    // Next, we'll try to match a discrete GPU.
    for (uint32_t i = 0; i < physicalDeviceCount; i++) {
        // Skip devices we've already tried
        if (devicesTried.find(i) != devicesTried.end()) {
            continue;
        }

        VkPhysicalDeviceProperties deviceProps;
        fn_vkGetPhysicalDeviceProperties(physicalDevices[i], &deviceProps);
        if (deviceProps.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) {
            if (tryInitializeDevice(physicalDevices[i], &deviceProps, params, hdrOutputRequired)) {
                return true;
            }
            devicesTried.emplace(i);
        }
    }

    // Finally, we'll try matching any non-software device.
    for (uint32_t i = 0; i < physicalDeviceCount; i++) {
        // Skip devices we've already tried
        if (devicesTried.find(i) != devicesTried.end()) {
            continue;
        }

        VkPhysicalDeviceProperties deviceProps;
        fn_vkGetPhysicalDeviceProperties(physicalDevices[i], &deviceProps);
        if (tryInitializeDevice(physicalDevices[i], &deviceProps, params, hdrOutputRequired)) {
            return true;
        }
        devicesTried.emplace(i);
    }

    if (hdrOutputRequired) {
        // initialize() retries without the HDR surface requirement. HDR input
        // remains valid and libplacebo tone-maps it to the SDR swapchain.
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "No Vulkan device can present HDR10 on this surface; retrying with an SDR swapchain");
    }
    else {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "No suitable Vulkan devices found!");
    }
    return false;
}

bool PlVkRenderer::tryInitializeDevice(VkPhysicalDevice device, VkPhysicalDeviceProperties* deviceProps,
                                       PDECODER_PARAMETERS decoderParams, bool hdrOutputRequired)
{
    // Check the Vulkan API version first to ensure it meets libplacebo's minimum
    if (deviceProps->apiVersion < PL_VK_MIN_VERSION) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "Vulkan device '%s' does not meet minimum Vulkan version",
                    deviceProps->deviceName);
        return false;
    }

    // If we're acting as the decoder backend, we need a physical device with Vulkan video support
    if (m_HwDeviceType == AV_HWDEVICE_TYPE_VULKAN) {
        const char* videoDecodeExtension;

        if (decoderParams->videoFormat & VIDEO_FORMAT_MASK_H264) {
            videoDecodeExtension = VK_KHR_VIDEO_DECODE_H264_EXTENSION_NAME;
        }
        else if (decoderParams->videoFormat & VIDEO_FORMAT_MASK_H265) {
            videoDecodeExtension = VK_KHR_VIDEO_DECODE_H265_EXTENSION_NAME;
        }
        else if (decoderParams->videoFormat & VIDEO_FORMAT_MASK_AV1) {
            // FFmpeg 6.1 implemented an early Mesa extension for Vulkan AV1 decoding.
            // FFmpeg 7.0 replaced that implementation with one based on the official extension.
#if LIBAVCODEC_VERSION_MAJOR >= 61
            videoDecodeExtension = VK_KHR_VIDEO_DECODE_AV1_EXTENSION_NAME;
#else
            videoDecodeExtension = "VK_MESA_video_decode_av1";
#endif
        }
        else {
            SDL_assert(false);
            return false;
        }

        if (!isExtensionSupportedByPhysicalDevice(device, videoDecodeExtension)) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "Vulkan device '%s' does not support %s",
                        deviceProps->deviceName,
                        videoDecodeExtension);
            return false;
        }

#ifdef Q_OS_WIN32
        // Intel's Windows drivers seem to have interoperability issues as of FFmpeg 7.0.1
        // when using Vulkan Video decoding. Since they also expose HEVC REXT profiles using
        // D3D11VA, let's reject them here so we can select a different Vulkan device or
        // just allow D3D11VA to take over.
        if (deviceProps->vendorID == 0x8086 && !qEnvironmentVariableIntValue("PLVK_ALLOW_INTEL")) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "Skipping Intel GPU for Vulkan Video due to broken drivers");
            return false;
        }
#endif
    }

    // A surfaceless probe has no window to test presentation or HDR10 output
    // against. The stream window repeats both checks when its renderer is created.
    if (m_SurfacelessProbe) {
        if (hdrOutputRequired) {
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "Vulkan device '%s': HDR10 output is checked on the stream window, not in the probe",
                        deviceProps->deviceName);
        }
    }
    else if (!isSurfacePresentationSupportedByPhysicalDevice(device)) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "Vulkan device '%s' does not support presenting on window surface",
                    deviceProps->deviceName);
        return false;
    }
    else if (hdrOutputRequired && !isColorSpaceSupportedByPhysicalDevice(device, VK_COLOR_SPACE_HDR10_ST2084_EXT)) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "Vulkan device '%s' does not support HDR10 (ST.2084 PQ)",
                    deviceProps->deviceName);
        return false;
    }

    // Avoid software GPUs
    if (deviceProps->deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU && qgetenv("PLVK_ALLOW_SOFTWARE") != "1") {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "Vulkan device '%s' is a (probably slow) software renderer. Set PLVK_ALLOW_SOFTWARE=1 to allow using this device.",
                    deviceProps->deviceName);
        return false;
    }

    pl_vulkan_params vkParams = pl_vulkan_default_params;
    vkParams.instance = m_PlVkInstance->instance;
    vkParams.get_proc_addr = m_PlVkInstance->get_proc_addr;
    vkParams.surface = m_VkSurface;
    vkParams.device = device;

    // FFmpeg allocates its optional extension list; other lists are ours
    const char* const* ffmpegOptExtensions = nullptr;
    if (m_HwDeviceType == AV_HWDEVICE_TYPE_VULKAN) {
#if LIBAVUTIL_VERSION_INT >= AV_VERSION_INT(60, 26, 100)
        vkParams.opt_extensions = av_vk_get_optional_device_extensions(&vkParams.num_opt_extensions);
        ffmpegOptExtensions = vkParams.opt_extensions;
#else
        vkParams.opt_extensions = k_OptionalDeviceExtensions;
        vkParams.num_opt_extensions = SDL_arraysize(k_OptionalDeviceExtensions);
#endif
        vkParams.extra_queues = VK_QUEUE_FLAG_BITS_MAX_ENUM;
    }

#ifdef Q_OS_WIN32
    // Frame generation imports the plugin's images and semaphore as Win32 handles
    std::vector<const char*> frameGenOptExtensions;
    if (decoderParams->frameGen.multiplier >= 2) {
        frameGenOptExtensions.assign(vkParams.opt_extensions,
                                     vkParams.opt_extensions + vkParams.num_opt_extensions);
        for (const char* extension : PlVkFrameGenerator::requiredDeviceExtensions()) {
            if (std::none_of(frameGenOptExtensions.cbegin(), frameGenOptExtensions.cend(),
                             [extension](const char* e) { return strcmp(e, extension) == 0; })) {
                frameGenOptExtensions.push_back(extension);
            }
        }
        vkParams.opt_extensions = frameGenOptExtensions.data();
        vkParams.num_opt_extensions = (int)frameGenOptExtensions.size();
    }
#endif

    VkPhysicalDeviceVulkan13Features pyro13 {};
    VkPhysicalDeviceVulkan12Features pyro12 {};
    VkPhysicalDeviceFeatures2 pyroFeatures {};
    if (decoderParams->videoFormat & VIDEO_FORMAT_MASK_PYROWAVE) {
        if (deviceProps->apiVersion < VK_API_VERSION_1_3) return false;
        pyro13.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES;
        pyro13.subgroupSizeControl = VK_TRUE;
        pyro13.computeFullSubgroups = VK_TRUE;
        pyro12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES;
        pyro12.pNext = &pyro13;
        pyro12.timelineSemaphore = VK_TRUE;
        pyro12.shaderFloat16 = VK_TRUE;
        pyro12.storageBuffer8BitAccess = VK_TRUE;
        pyroFeatures.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
        pyroFeatures.pNext = &pyro12;
        pyroFeatures.features.shaderInt16 = VK_TRUE;
        vkParams.features = &pyroFeatures;
        vkParams.async_compute = false;
        vkParams.async_transfer = false;
    }
#if LIBAVUTIL_VERSION_INT >= AV_VERSION_INT(60, 31, 101) && defined(VK_KHR_internally_synchronized_queues)
    // libplacebo needs explicit opt-in to use internally synchronized queues, since
    // it requires cooperation with the app (ex: using vkGetDeviceQueue2). We know
    // FFmpeg 9.0+ always wants internally synchronized queues if available, so we
    // will turn it on when supported by the physical device.
    // PyroWave borrows libplacebo's graphics queue with vkGetDeviceQueue, which
    // cannot return a queue created internally synchronized, so PyroWave streams
    // keep externally synchronized queues (libplacebo's lock callbacks).
    // Frame generation borrows the same queue and does the same while FFmpeg
    // still offers the lock callbacks.
    if (!(decoderParams->videoFormat & VIDEO_FORMAT_MASK_PYROWAVE) &&
#if LIBAVUTIL_VERSION_MAJOR < 62
            decoderParams->frameGen.multiplier < 2 &&
#endif
            isExtensionSupportedByPhysicalDevice(device, "VK_KHR_internally_synchronized_queues")) {
        bool internallySynchronizedQueues;
        if (!Utils::getEnvironmentVariableOverride("PLVK_INT_SYNC_QUEUES", &internallySynchronizedQueues)) {
#if LIBAVUTIL_VERSION_MAJOR < 62
            // The Gamescope WSI layer currently breaks apps using internally synchronized queues
            // (failing to use vkGetDeviceQueue2), so we disable this feature when the Gamescope
            // WSI layer is enabled. See gamescope#2261 for details.
            internallySynchronizedQueues = (qEnvironmentVariableIntValue("ENABLE_GAMESCOPE_WSI") == 0 ||
                                            qEnvironmentVariableIntValue("DISABLE_GAMESCOPE_WSI") == 1);
#else
            // We have no choice but to enable it since the queue locking callbacks are gone
            internallySynchronizedQueues = true;
#endif
        }

        static VkPhysicalDeviceInternallySynchronizedQueuesFeaturesKHR featInternalSyncQueues = {
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_INTERNALLY_SYNCHRONIZED_QUEUES_FEATURES_KHR,
            nullptr,
            internallySynchronizedQueues,
        };

        static const VkPhysicalDeviceFeatures2 features = {
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2,
            (void*)&featInternalSyncQueues,
        };

        vkParams.features = &features;
    }
#endif

#ifdef HAVE_VULKAN_TIMING
    std::vector<const char*> optExtensions;
    if (wantsDisplayTiming(decoderParams)) {
        if (vkParams.opt_extensions) {
            optExtensions.assign(vkParams.opt_extensions, vkParams.opt_extensions + vkParams.num_opt_extensions);
        }
        optExtensions.push_back(VK_GOOGLE_DISPLAY_TIMING_EXTENSION_NAME);
        vkParams.opt_extensions = optExtensions.data();
        vkParams.num_opt_extensions = int(optExtensions.size());
    }
#endif

    {
        // Don't let Qt take DRM master from us during pl_vulkan_create()
        DrmMasterLocker locker;

        m_Vulkan = pl_vulkan_create(m_Log, &vkParams);
    }

#if LIBAVUTIL_VERSION_INT >= AV_VERSION_INT(60, 26, 100)
    av_free((void*)ffmpegOptExtensions);
#endif

    if (m_Vulkan == nullptr) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "pl_vulkan_create() failed for '%s'",
                     deviceProps->deviceName);
        return false;
    }

    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "Vulkan rendering device chosen: %s",
                deviceProps->deviceName);
    return true;
}

bool PlVkRenderer::isExtensionSupportedByPhysicalDevice(VkPhysicalDevice device, const char *extensionName)
{
    uint32_t extensionCount = 0;
    fn_vkEnumerateDeviceExtensionProperties(device, nullptr, &extensionCount, nullptr);
    std::vector<VkExtensionProperties> extensions(extensionCount);
    fn_vkEnumerateDeviceExtensionProperties(device, nullptr, &extensionCount, extensions.data());

    for (const VkExtensionProperties& extension : extensions) {
        if (strcmp(extension.extensionName, extensionName) == 0) {
            return true;
        }
    }

    return false;
}

#define POPULATE_FUNCTION(name) \
    fn_##name = (PFN_##name)m_PlVkInstance->get_proc_addr(m_PlVkInstance->instance, #name); \
    if (fn_##name == nullptr) { \
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, \
                     "Missing required Vulkan function: " #name); \
        return false; \
    }

bool PlVkRenderer::initialize(PDECODER_PARAMETERS params)
{
    m_Window = params->window;
    m_MaxVideoFps = params->frameRate;

    unsigned int instanceExtensionCount = 0;
    if (!SDL_Vulkan_GetInstanceExtensions(params->window, &instanceExtensionCount, nullptr)) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "SDL_Vulkan_GetInstanceExtensions() #1 failed: %s",
                     SDL_GetError());
        m_InitFailureReason = InitFailureReason::NoSoftwareSupport;
        return false;
    }

    std::vector<const char*> instanceExtensions(instanceExtensionCount);
    if (!SDL_Vulkan_GetInstanceExtensions(params->window, &instanceExtensionCount, instanceExtensions.data())) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "SDL_Vulkan_GetInstanceExtensions() #2 failed: %s",
                     SDL_GetError());
        m_InitFailureReason = InitFailureReason::NoSoftwareSupport;
        return false;
    }

    pl_vk_inst_params vkInstParams = pl_vk_inst_default_params;
    {
        vkInstParams.debug_extra = !!qEnvironmentVariableIntValue("PLVK_DEBUG_EXTRA");
        vkInstParams.debug = vkInstParams.debug_extra || !!qEnvironmentVariableIntValue("PLVK_DEBUG");
    }
    vkInstParams.get_proc_addr = (PFN_vkGetInstanceProcAddr)SDL_Vulkan_GetVkGetInstanceProcAddr();
#ifdef HAVE_VULKAN_TIMING
    if (wantsDisplayTiming(params)) {
        // Present through a loader wrapper that can tag presents for display
        // timing; every other call passes straight through.
        vkInstParams.get_proc_addr = VulkanTiming::bridge(vkInstParams.get_proc_addr);
    }
#endif
    vkInstParams.extensions = instanceExtensions.data();
    vkInstParams.num_extensions = (int)instanceExtensions.size();
    m_PlVkInstance = pl_vk_inst_create(m_Log, &vkInstParams);
    if (m_PlVkInstance == nullptr) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "pl_vk_inst_create() failed");
        m_InitFailureReason = InitFailureReason::NoSoftwareSupport;
        return false;
    }

    // Lookup all Vulkan functions we require
    POPULATE_FUNCTION(vkDestroySurfaceKHR);
    POPULATE_FUNCTION(vkGetPhysicalDeviceQueueFamilyProperties2);
    POPULATE_FUNCTION(vkGetPhysicalDeviceSurfacePresentModesKHR);
    POPULATE_FUNCTION(vkGetPhysicalDeviceSurfaceFormatsKHR);
    POPULATE_FUNCTION(vkEnumeratePhysicalDevices);
    POPULATE_FUNCTION(vkGetPhysicalDeviceProperties);
    POPULATE_FUNCTION(vkGetPhysicalDeviceSurfaceSupportKHR);
    POPULATE_FUNCTION(vkEnumerateDeviceExtensionProperties);

    // Gamescope's WSI layer crashes creating a surface for the decoder probe's
    // hidden test window, which is never mapped. The probe only needs the
    // device, decoder and frame mapping, so under Gamescope it skips the window
    // surface and swapchain.
    m_SurfacelessProbe = params->testOnly && mayUseGamescopeWsi();
    if (m_SurfacelessProbe) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "Vulkan probe under Gamescope WSI: testing devices without a window surface");
    }
    else {
        // Don't let Qt take DRM master from us during SDL_Vulkan_CreateSurface()
        DrmMasterLocker locker;

        if (!SDL_Vulkan_CreateSurface(params->window, m_PlVkInstance->instance, &m_VkSurface)) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "SDL_Vulkan_CreateSurface() failed: %s",
                         SDL_GetError());
            m_InitFailureReason = InitFailureReason::NoSoftwareSupport;
            return false;
        }
    }

    // SDL requests VK_KHR_surface plus the window system's surface extension
    for (const char* extension : instanceExtensions) {
        if (strcmp(extension, VK_KHR_SURFACE_EXTENSION_NAME) != 0 && strstr(extension, "_surface") != nullptr) {
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "Vulkan presentation surface: %s",
                        extension);
        }
    }

    // Enumerate physical devices and choose one that is suitable for our needs.
    //
    // For HDR streaming, we try to find an HDR-capable Vulkan device first then
    // try another search without the HDR requirement if the first attempt fails.
    if (!chooseVulkanDevice(params, params->videoFormat & VIDEO_FORMAT_MASK_HDR) &&
        (!(params->videoFormat & VIDEO_FORMAT_MASK_HDR) || !chooseVulkanDevice(params, false))) {
        return false;
    }

    m_VideoFormat = params->videoFormat;

    if (m_SurfacelessProbe) {
        // No surface to present on, so there is no present mode to choose
    }
    else if (params->vrr.enabled && params->enableVsync && !params->testOnly) {
        chooseVrrPresentMode();
        m_VrrEnabled = true;
    }
    else if (wantsDisplayTiming(params)) {
        // Fixed-refresh pacing: FIFO, with the pacing worker holding each
        // frame until its predecessor's refresh so presents never queue.
        m_VkPresentMode = VK_PRESENT_MODE_FIFO_KHR;
        m_VrrPresentMode = Vrr::PresentMode::Fifo;
        m_VrrProtection = Vrr::PresentProtection::SoftwareFloor;
        m_VrrFallback = Vrr::FallbackReason::NoFallback;
        m_VrrEnabled = true;
#ifdef HAVE_VULKAN_TIMING
        bool displayTimingEnabled = false;
        for (int i = 0; i < m_Vulkan->num_extensions; i++) {
            if (!strcmp(m_Vulkan->extensions[i], VK_GOOGLE_DISPLAY_TIMING_EXTENSION_NAME)) {
                displayTimingEnabled = true;
            }
        }
        if (displayTimingEnabled) {
            m_DisplayTiming = std::make_unique<VulkanTiming>();
            if (!m_DisplayTiming->initialize(m_Vulkan->device)) {
                m_DisplayTiming.reset();
            }
        }
        if (m_DisplayTiming) {
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "Fixed-refresh pacing: using FIFO with VK_GOOGLE_display_timing feedback");
        }
        else {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "Fixed-refresh pacing: VK_GOOGLE_display_timing is unavailable; "
                        "frames keep the source schedule without a learned refresh grid");
        }
#else
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "Fixed-refresh pacing: display timing is not built on this platform; "
                    "frames keep the source schedule without a learned refresh grid");
#endif
    }
    else if (params->enableVsync) {
        // FIFO mode improves frame pacing compared with Mailbox, especially for
        // platforms like X11 that lack a VSyncSource implementation for Pacer.
        m_VkPresentMode = VK_PRESENT_MODE_FIFO_KHR;
    }
    else {
        // We want immediate mode for V-Sync disabled if possible
        if (isPresentModeSupportedByPhysicalDevice(m_Vulkan->phys_device, VK_PRESENT_MODE_IMMEDIATE_KHR)) {
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "Using Immediate present mode with V-Sync disabled");
            m_VkPresentMode = VK_PRESENT_MODE_IMMEDIATE_KHR;
        }
        else {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "Immediate present mode is not supported by the Vulkan driver. Latency may be higher than normal with V-Sync disabled.");

            // FIFO Relaxed can tear if the frame is running late
            if (isPresentModeSupportedByPhysicalDevice(m_Vulkan->phys_device, VK_PRESENT_MODE_FIFO_RELAXED_KHR)) {
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                            "Using FIFO Relaxed present mode with V-Sync disabled");
                m_VkPresentMode = VK_PRESENT_MODE_FIFO_RELAXED_KHR;
            }
            // Mailbox at least provides non-blocking behavior
            else if (isPresentModeSupportedByPhysicalDevice(m_Vulkan->phys_device, VK_PRESENT_MODE_MAILBOX_KHR)) {
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                            "Using Mailbox present mode with V-Sync disabled");
                m_VkPresentMode = VK_PRESENT_MODE_MAILBOX_KHR;
            }
            // FIFO is always supported
            else {
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                            "Using FIFO present mode with V-Sync disabled");
                m_VkPresentMode = VK_PRESENT_MODE_FIFO_KHR;
            }
        }
    }

    // Start with a swapchain that is double-buffered for lowest display latency
    if (!m_SurfacelessProbe && !createSwapchain(1)) {
        return false;
    }

    m_Renderer = pl_renderer_create(m_Log, m_Vulkan->gpu);
    if (m_Renderer == nullptr) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "pl_renderer_create() failed");
        return false;
    }

#ifdef PLVK_USE_EARLY_RENDER_TO_WAIT
    SDL_Surface *emptySurface = SDL_CreateRGBSurfaceWithFormat(0, 1, 1, 0, SDL_PIXELFORMAT_ARGB8888);
    if (emptySurface == nullptr) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "SDL_CreateRGBSurfaceWithFormat() failed: %s", SDL_GetError());
        return false;
    }

    // emptySurface is owned now by the overlay upload code (even on failure)
    if (!createOverlay(&m_EmptyOverlay, emptySurface)) {
        return false;
    }

    m_EmptyOverlayPart.src = { 0.0f, 0.0f, 1.0f, 1.0f };
    m_EmptyOverlayPart.dst = { 0.0f, 0.0f, 1.0f, 1.0f };
    m_EmptyOverlay.num_parts = 1;
    m_EmptyOverlay.parts = &m_EmptyOverlayPart;
#endif

    // We only need an hwaccel device context if we're going to act as the backend renderer too
    if (m_HwDeviceType == AV_HWDEVICE_TYPE_VULKAN) {
        m_HwDeviceCtx = av_hwdevice_ctx_alloc(AV_HWDEVICE_TYPE_VULKAN);
        if (m_HwDeviceCtx == nullptr) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "av_hwdevice_ctx_alloc(AV_HWDEVICE_TYPE_VULKAN) failed");
            return false;
        }

        auto hwDeviceContext = ((AVHWDeviceContext *)m_HwDeviceCtx->data);
        hwDeviceContext->user_opaque = this; // Used by lockQueue()/unlockQueue()

        auto vkDeviceContext = (AVVulkanDeviceContext*)((AVHWDeviceContext *)m_HwDeviceCtx->data)->hwctx;
        vkDeviceContext->get_proc_addr = m_PlVkInstance->get_proc_addr;
        vkDeviceContext->inst = m_PlVkInstance->instance;
        vkDeviceContext->phys_dev = m_Vulkan->phys_device;
        vkDeviceContext->act_dev = m_Vulkan->device;
        vkDeviceContext->device_features = *m_Vulkan->features;
        vkDeviceContext->enabled_inst_extensions = m_PlVkInstance->extensions;
        vkDeviceContext->nb_enabled_inst_extensions = m_PlVkInstance->num_extensions;
        vkDeviceContext->enabled_dev_extensions = m_Vulkan->extensions;
        vkDeviceContext->nb_enabled_dev_extensions = m_Vulkan->num_extensions;
#if LIBAVUTIL_VERSION_INT > AV_VERSION_INT(58, 9, 100) && LIBAVUTIL_VERSION_MAJOR < 62
        vkDeviceContext->lock_queue = lockQueue;
        vkDeviceContext->unlock_queue = unlockQueue;
#endif

        // Populate the device queues for decoding this video format
        if (!populateQueues(params->videoFormat)) {
            return false;
        }

        int err = av_hwdevice_ctx_init(m_HwDeviceCtx);
        if (err < 0) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "av_hwdevice_ctx_init() failed: %d",
                         err);
            return false;
        }
    }
    else if (m_HwDeviceType != AV_HWDEVICE_TYPE_NONE) {
        int err = av_hwdevice_ctx_create(&m_HwDeviceCtx,
                                         m_HwDeviceType,
                                         nullptr,
                                         nullptr,
                                         0);
        if (err < 0) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "av_hwdevice_ctx_create() failed: %d",
                         err);
            return false;
        }
    }

#ifdef Q_OS_DARWIN
    m_MetalTextureFactory = std::make_unique<MetalVulkanTextureFactory>(m_Vulkan);

    // Set an initial wide colorspace hint to ensure that MoltenVK sets wantsExtendedDynamicRangeContent
    // before we request the first drawable. If we don't do this, our Metal layer ends up stuck in SDR
    // mode even if we later change the colorspace to VK_COLOR_SPACE_HDR10_ST2084_EXT.
    if (params->videoFormat & VIDEO_FORMAT_MASK_HDR) {
        pl_color_space wideColorspace = {};
        wideColorspace.primaries = PL_COLOR_PRIM_BT_709;
        wideColorspace.transfer = PL_COLOR_TRC_SCRGB;
        pl_swapchain_colorspace_hint(m_Swapchain, &wideColorspace);
    }
#endif

#ifdef Q_OS_WIN32
    // Frame generation is optional: any reason it cannot run is logged and
    // the stream renders normally.
    if (params->frameGen.multiplier >= 2 && !params->testOnly && !m_SurfacelessProbe) {
        m_FrameGenMultiplier = params->frameGen.multiplier;
        if (m_VrrEnabled) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "Frame generation is not used with VRR presentation or fixed-refresh pacing");
        }
        else {
            m_FrameGen = PlVkFrameGenerator::create(m_Vulkan, params->frameGen);
        }
        m_FrameGenState = m_FrameGen ? FgActive : FgUnavailable;
    }
#endif

    return true;
}


bool PlVkRenderer::createSwapchain(int depth)
{
    pl_swapchain_destroy(&m_Swapchain);

    pl_vulkan_swapchain_params vkSwapchainParams = {};
    vkSwapchainParams.surface = m_VkSurface;
    vkSwapchainParams.present_mode = m_VkPresentMode;
    vkSwapchainParams.swapchain_depth = depth;
#if PL_API_VER >= 338
    vkSwapchainParams.disable_10bit_sdr = true; // Some drivers don't dither 10-bit SDR output correctly
#endif

    {
        // Don't let Qt take DRM master from us during pl_vulkan_create_swapchain()
        DrmMasterLocker locker;

        m_Swapchain = pl_vulkan_create_swapchain(m_Vulkan, &vkSwapchainParams);
        if (m_Swapchain == nullptr) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "pl_vulkan_create_swapchain() failed");
            return false;
        }
    }

    m_SwapchainDepth = depth;
    return true;
}

bool PlVkRenderer::prepareDecoderContext(AVCodecContext *context, AVDictionary **)
{
    if (m_HwDeviceCtx) {
        context->hw_device_ctx = av_buffer_ref(m_HwDeviceCtx);
    }

    if (m_HwDeviceType == AV_HWDEVICE_TYPE_VULKAN) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "Using Vulkan video decoding");
    }
    else {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "Using Vulkan renderer");
    }

    return true;
}

bool PlVkRenderer::mapAvFrameToPlacebo(const AVFrame *frame, pl_frame* mappedFrame)
{
#ifdef Q_OS_DARWIN
    if (frame->format == AV_PIX_FMT_VIDEOTOOLBOX) {
        if (!m_MetalTextureFactory->mapVideoToolboxToPlacebo(frame, mappedFrame)) {
            return false;
        }
    }
    else
#endif
    {
        pl_avframe_params mapParams = {};
        mapParams.frame = frame;
        mapParams.tex = m_Textures;
        if (!pl_map_avframe_ex(m_Vulkan->gpu, mappedFrame, &mapParams)) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "pl_map_avframe_ex() failed");
            return false;
        }
    }

    // libplacebo assumes a minimum luminance value of 0 means the actual value was unknown.
    // Since we assume the host values are correct, we use the PL_COLOR_HDR_BLACK constant to
    // indicate infinite contrast.
    //
    // NB: We also have to check that the AVFrame actually had metadata in the first place,
    // because libplacebo may infer metadata if the frame didn't have any.
    if (av_frame_get_side_data(frame, AV_FRAME_DATA_MASTERING_DISPLAY_METADATA) && !mappedFrame->color.hdr.min_luma) {
        mappedFrame->color.hdr.min_luma = PL_COLOR_HDR_BLACK;
    }

    // HACK: AMF AV1 encoding on the host PC does not set full color range properly in the
    // bitstream data, so libplacebo incorrectly renders the content as limited range.
    // The workaround is scoped to that case; see plVkFrameLevels().
    mappedFrame->repr.levels = plVkFrameLevels(mappedFrame->repr.levels,
                                               (m_VideoFormat & VIDEO_FORMAT_MASK_AV1) != 0,
                                               Session::get() != nullptr &&
                                                   Session::get()->getNegotiatedColorRange() == COLOR_RANGE_FULL);

    return true;
}

void PlVkRenderer::unmapAvFrameFromPlacebo(const AVFrame *frame, pl_frame* mappedFrame)
{
#ifdef Q_OS_DARWIN
    if (frame->format == AV_PIX_FMT_VIDEOTOOLBOX) {
        m_MetalTextureFactory->unmapVideoToolboxFromPlacebo(mappedFrame);
    }
    else
#else
    Q_UNUSED(frame)
#endif
    {
        pl_unmap_avframe(m_Vulkan->gpu, mappedFrame);
    }
}

bool PlVkRenderer::populateQueues(int videoFormat)
{
    auto vkDeviceContext = (AVVulkanDeviceContext*)((AVHWDeviceContext *)m_HwDeviceCtx->data)->hwctx;

    uint32_t queueFamilyCount = 0;
    fn_vkGetPhysicalDeviceQueueFamilyProperties2(m_Vulkan->phys_device, &queueFamilyCount, nullptr);

    std::vector<VkQueueFamilyProperties2> queueFamilies(queueFamilyCount);
    std::vector<VkQueueFamilyVideoPropertiesKHR> queueFamilyVideoProps(queueFamilyCount);
    for (uint32_t i = 0; i < queueFamilyCount; i++) {
        queueFamilyVideoProps[i].sType = VK_STRUCTURE_TYPE_QUEUE_FAMILY_VIDEO_PROPERTIES_KHR;
        queueFamilies[i].sType = VK_STRUCTURE_TYPE_QUEUE_FAMILY_PROPERTIES_2;
        queueFamilies[i].pNext = &queueFamilyVideoProps[i];
    }

    fn_vkGetPhysicalDeviceQueueFamilyProperties2(m_Vulkan->phys_device, &queueFamilyCount, queueFamilies.data());

#if LIBAVUTIL_VERSION_INT >= AV_VERSION_INT(59, 34, 100)
    Q_UNUSED(videoFormat);

    uint32_t maxQf = SDL_min(queueFamilyCount, (uint32_t)SDL_arraysize(vkDeviceContext->qf));
    for (uint32_t i = 0; i < maxQf; i++) {
        vkDeviceContext->qf[i].idx = i;
        vkDeviceContext->qf[i].num = queueFamilies[i].queueFamilyProperties.queueCount;
        vkDeviceContext->qf[i].flags = (VkQueueFlagBits)queueFamilies[i].queueFamilyProperties.queueFlags;
        vkDeviceContext->qf[i].video_caps = (VkVideoCodecOperationFlagBitsKHR)queueFamilyVideoProps[i].videoCodecOperations;
    }
    vkDeviceContext->nb_qf = maxQf;
#else
    vkDeviceContext->queue_family_index = m_Vulkan->queue_graphics.index;
    vkDeviceContext->nb_graphics_queues = m_Vulkan->queue_graphics.count;
    vkDeviceContext->queue_family_tx_index = m_Vulkan->queue_transfer.index;
    vkDeviceContext->nb_tx_queues = m_Vulkan->queue_transfer.count;
    vkDeviceContext->queue_family_comp_index = m_Vulkan->queue_compute.index;
    vkDeviceContext->nb_comp_queues = m_Vulkan->queue_compute.count;

    // Select a video decode queue that is capable of decoding our chosen format
    vkDeviceContext->queue_family_decode_index = -1;
    for (uint32_t i = 0; i < queueFamilyCount; i++) {
        if (queueFamilies[i].queueFamilyProperties.queueFlags & VK_QUEUE_VIDEO_DECODE_BIT_KHR) {
            if (videoFormat & VIDEO_FORMAT_MASK_H264) {
                if (queueFamilyVideoProps[i].videoCodecOperations & VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR) {
                    vkDeviceContext->queue_family_decode_index = i;
                    vkDeviceContext->nb_decode_queues = queueFamilies[i].queueFamilyProperties.queueCount;
                    break;
                }
            }
            else if (videoFormat & VIDEO_FORMAT_MASK_H265) {
                if (queueFamilyVideoProps[i].videoCodecOperations & VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR) {
                    vkDeviceContext->queue_family_decode_index = i;
                    vkDeviceContext->nb_decode_queues = queueFamilies[i].queueFamilyProperties.queueCount;
                    break;
                }
            }
            else if (videoFormat & VIDEO_FORMAT_MASK_AV1) {
#if LIBAVCODEC_VERSION_MAJOR >= 61
                // VK_KHR_video_decode_av1 added VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR to check for AV1
                // decoding support on this queue. Since FFmpeg 6.1 used the older Mesa-specific AV1 extension,
                // we'll just assume all video decode queues on this device support AV1 (since we checked that
                // the physical device supports it earlier.
                if (queueFamilyVideoProps[i].videoCodecOperations & VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR)
#endif
                {
                    vkDeviceContext->queue_family_decode_index = i;
                    vkDeviceContext->nb_decode_queues = queueFamilies[i].queueFamilyProperties.queueCount;
                    break;
                }
            }
            else {
                SDL_assert(false);
            }
        }
    }

    if (vkDeviceContext->queue_family_decode_index < 0) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "Unable to find compatible video decode queue!");
        return false;
    }
#endif

    return true;
}

bool PlVkRenderer::isPresentModeSupportedByPhysicalDevice(VkPhysicalDevice device, VkPresentModeKHR presentMode)
{
    uint32_t presentModeCount = 0;
    fn_vkGetPhysicalDeviceSurfacePresentModesKHR(device, m_VkSurface, &presentModeCount, nullptr);

    std::vector<VkPresentModeKHR> presentModes(presentModeCount);
    fn_vkGetPhysicalDeviceSurfacePresentModesKHR(device, m_VkSurface, &presentModeCount, presentModes.data());

    for (uint32_t i = 0; i < presentModeCount; i++) {
        if (presentModes[i] == presentMode) {
            return true;
        }
    }

    return false;
}

bool PlVkRenderer::isColorSpaceSupportedByPhysicalDevice(VkPhysicalDevice device, VkColorSpaceKHR colorSpace)
{
    uint32_t formatCount = 0;
    fn_vkGetPhysicalDeviceSurfaceFormatsKHR(device, m_VkSurface, &formatCount, nullptr);

    std::vector<VkSurfaceFormatKHR> formats(formatCount);
    fn_vkGetPhysicalDeviceSurfaceFormatsKHR(device, m_VkSurface, &formatCount, formats.data());

    for (uint32_t i = 0; i < formatCount; i++) {
        if (formats[i].colorSpace == colorSpace) {
            return true;
        }
    }

    return false;
}

bool PlVkRenderer::isSurfacePresentationSupportedByPhysicalDevice(VkPhysicalDevice device)
{
    uint32_t queueFamilyCount = 0;
    fn_vkGetPhysicalDeviceQueueFamilyProperties2(device, &queueFamilyCount, nullptr);

    for (uint32_t i = 0; i < queueFamilyCount; i++) {
        VkBool32 supported = VK_FALSE;
        if (fn_vkGetPhysicalDeviceSurfaceSupportKHR(device, i, m_VkSurface, &supported) == VK_SUCCESS && supported == VK_TRUE) {
            return true;
        }
    }

    return false;
}

void PlVkRenderer::beginRenderTiming()
{
#ifdef PLVK_USE_DYNAMIC_SWAPCHAIN_DEPTH
    m_RenderStartTime = SDL_GetTicks();
#endif
}

void PlVkRenderer::endRenderTiming()
{
#ifdef PLVK_USE_DYNAMIC_SWAPCHAIN_DEPTH
    // Trigger a switch to triple-buffered mode if our frame presentation time
    // exceeds 110% of the frame interval for half a second of frames.
    if (SDL_GetTicks() - m_RenderStartTime > (1100U / m_MaxVideoFps)) {
        m_DelayedPresents++;
    }
    else if (m_DelayedPresents > 0) {
        m_DelayedPresents--;
    }
#endif
}

void PlVkRenderer::waitToRender()
{
    // Check if the GPU has failed before doing anything else
    if (pl_gpu_is_failed(m_Vulkan->gpu)) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "GPU is in failed state. Recreating renderer.");
        SDL_Event event;
        event.type = SDL_RENDER_DEVICE_RESET;
        SDL_PushEvent(&event);
        return;
    }

    // If a swapchain (re)creation failed, m_Swapchain is NULL. We can't render
    // or resize it, and a device reset has already been requested, so skip this
    // frame and let the main thread recreate the renderer.
    if (m_Swapchain == nullptr) {
        SDL_Event event;
        event.type = SDL_RENDER_DEVICE_RESET;
        SDL_PushEvent(&event);
        return;
    }

#ifndef Q_OS_WIN32
    // With libplacebo's Vulkan backend, all swap_buffers does is wait for queued
    // presents to finish. This happens to be exactly what we want to do here, since
    // it lets us wait to select a queued frame for rendering until we know that we
    // can present without blocking in renderFrame().
    //
    // NB: This seems to cause performance problems with the Windows display stack
    // (particularly on Nvidia) so we will only do this for non-Windows platforms.
    pl_swapchain_swap_buffers(m_Swapchain);
#endif

    // Handle the swapchain being resized
    int vkDrawableW, vkDrawableH;
    SDL_Vulkan_GetDrawableSize(m_Window, &vkDrawableW, &vkDrawableH);
    if (!pl_swapchain_resize(m_Swapchain, &vkDrawableW, &vkDrawableH)) {
        // Swapchain (re)creation can fail if the window is occluded
        return;
    }

    // Get the next swapchain buffer for rendering. If this fails, renderFrame()
    // will try again.
    //
    // NB: After calling this successfully, we *MUST* call pl_swapchain_submit_frame(),
    // hence the implementation of cleanupRenderContext() which does just this in case
    // renderFrame() wasn't called after waitToRender().
    if (pl_swapchain_start_frame(m_Swapchain, &m_SwapchainFrame)) {
        m_HasPendingSwapchainFrame = true;

#ifdef PLVK_USE_EARLY_RENDER_TO_WAIT
        // This is a workaround for MoltenVK which lazily fetches a drawable when the
        // swapchain frame is first modified (rather than in pl_swapchain_start_frame()).
        // By rendering an empty overlay on the swapchain here, we will trigger this wait
        // in the desired context (before we've latched the next frame to present), rather
        // than in the renderFrame() path where delays directly increase video latency.
        pl_frame targetFrame;
        pl_frame_from_swapchain(&targetFrame, &m_SwapchainFrame);
        targetFrame.num_overlays = 1;
        targetFrame.overlays = &m_EmptyOverlay;

        beginRenderTiming();
        if (!pl_render_image(m_Renderer, nullptr, &targetFrame, &pl_render_fast_params)) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "pl_render_image() failed during render wait");
        }
        endRenderTiming();
#endif
    }
}

void PlVkRenderer::cleanupRenderContext()
{
    // We have to submit a pending swapchain frame before shutting down
    // in order to release a mutex that pl_swapchain_start_frame() acquires.
    if (m_HasPendingSwapchainFrame) {
        pl_swapchain_submit_frame(m_Swapchain);
        m_HasPendingSwapchainFrame = false;
    }
}

void PlVkRenderer::renderFrame(AVFrame *frame)
{
    pl_frame mappedFrame;

    // If waitToRender() failed to get the next swapchain frame, skip
    // rendering this frame. It probably means the window is occluded.
    if (!m_HasPendingSwapchainFrame) {
        return;
    }

    if (!mapAvFrameToPlacebo(frame, &mappedFrame)) {
        // Submit the pending swapchain frame so swapchain state stays consistent
        m_HasPendingSwapchainFrame = false;
        if (!pl_swapchain_submit_frame(m_Swapchain)) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "pl_swapchain_submit_frame() failed");
            SDL_Event event;
            event.type = SDL_RENDER_DEVICE_RESET;
            SDL_PushEvent(&event);
        }
        return;
    }

    renderPlaceboFrame(mappedFrame);
    unmapAvFrameFromPlacebo(frame, &mappedFrame);
}

bool PlVkRenderer::applyColorspaceHint(const pl_color_space& color)
{
    // Adjust the swapchain if the colorspace of incoming frames has changed
    if (pl_color_space_equal(&color, &m_LastColorspace)) {
        return false;
    }
    m_LastColorspace = color;

#ifdef Q_OS_DARWIN
    // There is a gamma mismatch on macOS between what libplacebo thinks BT.709
    // should use and what the Metal layer actually displays. Use sRGB for the
    // swapchain when the incoming frames are BT.709 as a workaround.
    if (pl_color_space_equal(&color, &pl_color_space_bt709)) {
        pl_swapchain_colorspace_hint(m_Swapchain, &pl_color_space_srgb);
    }
    else
#endif
    {
        pl_swapchain_colorspace_hint(m_Swapchain, &color);
    }
    return true;
}

bool PlVkRenderer::drawFrame(pl_frame& mappedFrame, pl_frame& targetFrame)
{
    // Reserve enough space to avoid allocating under the overlay lock
    constexpr int slotCount = (int)SDL_arraysize(m_Overlays);
    pl_overlay_part overlayParts[slotCount] = {};
    pl_tex texturesToDestroy[2 * slotCount] = {};
    int texturesToDestroyCount = 0;
    pl_overlay overlays[slotCount] = {};
    int overlayCount = 0;

    // We perform minimal processing under the overlay lock to avoid blocking threads updating the overlay
    SDL_AtomicLock(&m_OverlayLock);
    for (int i = 0; i < slotCount; i++) {
        // If we have a staging overlay, we need to transfer ownership to us
        if (m_Overlays[i].hasStagingOverlay) {
            if (m_Overlays[i].hasOverlay) {
                texturesToDestroy[texturesToDestroyCount++] = m_Overlays[i].overlay.tex;
            }

            // Copy the overlay fields from the staging area
            m_Overlays[i].overlay = m_Overlays[i].stagingOverlay;

            // We now own the staging overlay
            m_Overlays[i].hasStagingOverlay = false;
            SDL_zero(m_Overlays[i].stagingOverlay);
            m_Overlays[i].hasOverlay = true;
        }

        // If we have an overlay but it's been disabled, free the overlay texture
        Overlay::OverlayManager& overlayManager = Session::get()->getOverlayManager();
        bool enabled = i == k_KeyboardOverlaySlot ? overlayManager.isKeyboardVisible()
                                                  : overlayManager.isOverlayEnabled((Overlay::OverlayType)i);
        if (m_Overlays[i].hasOverlay && !enabled) {
            texturesToDestroy[texturesToDestroyCount++] = m_Overlays[i].overlay.tex;
            SDL_zero(m_Overlays[i].overlay);
            m_Overlays[i].hasOverlay = false;
        }

        // We have an overlay to draw
        if (m_Overlays[i].hasOverlay) {
            // Position the overlay
            overlayParts[i].src = { 0, 0, (float)m_Overlays[i].overlay.tex->params.w, (float)m_Overlays[i].overlay.tex->params.h };
            if (i == Overlay::OverlayStatusUpdate) {
                // Bottom Left
                overlayParts[i].dst.x0 = 0;
                overlayParts[i].dst.y0 = SDL_max(0, targetFrame.crop.y1 - overlayParts[i].src.y1);
            }
            else if (i == Overlay::OverlayDebug) {
                // Top left
                overlayParts[i].dst.x0 = 0;
                overlayParts[i].dst.y0 = 0;
            }

            if (i == k_KeyboardOverlaySlot) {
                // Along the bottom, scaled to the full width (the keyboard maps touches the same way)
                float width = targetFrame.crop.x1 - targetFrame.crop.x0;
                float height = width * overlayParts[i].src.y1 / overlayParts[i].src.x1;
                overlayParts[i].dst.x0 = targetFrame.crop.x0;
                overlayParts[i].dst.x1 = targetFrame.crop.x1;
                overlayParts[i].dst.y1 = targetFrame.crop.y1;
                overlayParts[i].dst.y0 = targetFrame.crop.y1 - height;
            }
            else {
                overlayParts[i].dst.x1 = overlayParts[i].dst.x0 + overlayParts[i].src.x1;
                overlayParts[i].dst.y1 = overlayParts[i].dst.y0 + overlayParts[i].src.y1;
            }

            m_Overlays[i].overlay.parts = &overlayParts[i];
            m_Overlays[i].overlay.num_parts = 1;

            overlays[overlayCount++] = m_Overlays[i].overlay;
        }
    }
    SDL_AtomicUnlock(&m_OverlayLock);

    SDL_Rect src;
    src.x = mappedFrame.crop.x0;
    src.y = mappedFrame.crop.y0;
    src.w = mappedFrame.crop.x1 - mappedFrame.crop.x0;
    src.h = mappedFrame.crop.y1 - mappedFrame.crop.y0;

    SDL_Rect dst;
    dst.x = targetFrame.crop.x0;
    dst.y = targetFrame.crop.y0;
    dst.w = targetFrame.crop.x1 - targetFrame.crop.x0;
    dst.h = targetFrame.crop.y1 - targetFrame.crop.y0;

    // Scale the video to the surface size while preserving the aspect ratio
    StreamUtils::scaleSourceToDestinationSurface(&src, &dst);

    targetFrame.crop.x0 = dst.x;
    targetFrame.crop.y0 = dst.y;
    targetFrame.crop.x1 = dst.x + dst.w;
    targetFrame.crop.y1 = dst.y + dst.h;

    // Render the video image and overlays
    targetFrame.num_overlays = overlayCount;
    targetFrame.overlays = overlays;
    const bool rendered = pl_render_image(m_Renderer, &mappedFrame, &targetFrame, &pl_render_fast_params);
    if (!rendered) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "pl_render_image() failed");
    }

    // libplacebo keeps textures referenced by recorded GPU work alive
    for (int i = 0; i < texturesToDestroyCount; i++) {
        pl_tex_destroy(m_Vulkan->gpu, &texturesToDestroy[i]);
    }
    return rendered;
}

void PlVkRenderer::noteVrrRenderResult(bool rendered)
{
    if (rendered) {
        m_VrrRenderFailures = 0;
        return;
    }

    // A single failure can be transient (an allocation under memory
    // pressure); repeated ones mean this renderer cannot draw the stream.
    // Ask for the usual renderer reset once per renderer, so a failure that
    // survives recreation does not turn into a reset on every frame.
    if (++m_VrrRenderFailures >= 3 && !m_VrrResetRequested) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "VRR: %d consecutive render failures; resetting the renderer",
                     m_VrrRenderFailures);
        m_VrrResetRequested = true;
        SDL_Event event;
        event.type = SDL_RENDER_DEVICE_RESET;
        SDL_PushEvent(&event);
    }
}

void PlVkRenderer::renderPlaceboFrame(pl_frame& mappedFrame)
{
    pl_frame targetFrame;
    if (!m_HasPendingSwapchainFrame) return;

    applyColorspaceHint(mappedFrame.color);

#ifdef Q_OS_WIN32
    if (m_FrameGen && renderGeneratedFrames(mappedFrame)) {
        return;
    }
#endif

    pl_frame_from_swapchain(&targetFrame, &m_SwapchainFrame);

#ifndef PLVK_USE_EARLY_RENDER_TO_WAIT
    // For PLVK_USE_EARLY_RENDER_TO_WAIT, we already timed our early render in waitToRender()
    beginRenderTiming();
#endif

    // NB: Rendering failures must fall through to pl_swapchain_submit_frame()
    drawFrame(mappedFrame, targetFrame);

    // Submit the frame for display and swap buffers
    m_HasPendingSwapchainFrame = false;
    if (!pl_swapchain_submit_frame(m_Swapchain)) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "pl_swapchain_submit_frame() failed");

        // Recreate the renderer
        SDL_Event event;
        event.type = SDL_RENDER_DEVICE_RESET;
        SDL_PushEvent(&event);
        return;
    }

#ifndef PLVK_USE_EARLY_RENDER_TO_WAIT
    endRenderTiming();
#endif

#ifdef PLVK_USE_DYNAMIC_SWAPCHAIN_DEPTH
    if (m_DelayedPresents == m_MaxVideoFps / 2 && m_SwapchainDepth < 2) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "Switching to triple-buffered swapchain after delayed presentations");
        if (!createSwapchain(2)) {
            // Recreate the renderer
            SDL_Event event;
            event.type = SDL_RENDER_DEVICE_RESET;
            SDL_PushEvent(&event);
            return;
        }

        // Restore the swapchain's colorspace from the previous swapchain frame
        pl_swapchain_colorspace_hint(m_Swapchain, &targetFrame.color);
    }
#endif

#ifdef Q_OS_WIN32
    // On Windows, we swap buffers here instead of waitToRender()
    // to avoid some performance problems on Nvidia GPUs.
    pl_swapchain_swap_buffers(m_Swapchain);
#endif
}

#ifdef Q_OS_WIN32
void PlVkRenderer::waitUntilUs(uint64_t targetUs)
{
    uint64_t now = LiGetMicroseconds();
    if (now >= targetUs) {
        return;
    }

    // Sleep most of the way, then spin for an accurate present time
    if (targetUs - now > 2000) {
        SDL_Delay((Uint32)((targetUs - now - 1500) / 1000));
    }
    while (LiGetMicroseconds() < targetUs) {
        YieldProcessor();
    }
}

static pl_frame frameFromRgbTexture(pl_tex tex, const pl_color_space& color)
{
    pl_frame frame = {};
    frame.num_planes = 1;
    frame.planes[0].texture = tex;
    frame.planes[0].components = 3;
    frame.planes[0].component_mapping[0] = PL_CHANNEL_R;
    frame.planes[0].component_mapping[1] = PL_CHANNEL_G;
    frame.planes[0].component_mapping[2] = PL_CHANNEL_B;
    frame.repr = pl_color_repr_rgb;
    frame.color = color;
    frame.crop = { 0, 0, (float)tex->params.w, (float)tex->params.h };
    return frame;
}

bool PlVkRenderer::renderGeneratedFrames(pl_frame& mappedFrame)
{
    // The frames generated from this source frame are shown across the
    // interval until the next one, evenly spaced and followed by the source
    // frame itself. This delays the source frame by (N-1)/N of an interval,
    // which interpolation needs: it shows frames between two real ones.
    //
    // With a FIFO present mode (V-Sync) the swapchain shows one frame per
    // refresh, so the frames are presented back to back and the swapchain
    // spaces them; timing them on the CPU as well would make presents miss
    // refreshes. Other present modes show frames as soon as they are
    // presented, so they are spaced on the CPU across the measured interval.
    const uint64_t arrivalUs = LiGetMicroseconds();
    const double nominalUs = 1000000.0 / m_MaxVideoFps;
    if (m_FrameGenLastSourceUs != 0) {
        // Track the actual source rate, ignoring stalls and bursts
        const double measuredUs = (double)(arrivalUs - m_FrameGenLastSourceUs);
        if (measuredUs > 0.5 * nominalUs && measuredUs < 2.0 * nominalUs) {
            m_FrameGenIntervalUs = 0.9 * m_FrameGenIntervalUs + 0.1 * measuredUs;
        }
    }
    if (m_FrameGenIntervalUs <= 0) {
        m_FrameGenIntervalUs = nominalUs;
    }
    m_FrameGenLastSourceUs = arrivalUs;

    const bool swapchainPaced = m_VkPresentMode == VK_PRESENT_MODE_FIFO_KHR ||
                                m_VkPresentMode == VK_PRESENT_MODE_FIFO_RELAXED_KHR;

    PlVkFrameGenerator::Output output;
    if (!m_FrameGen->process(m_Renderer, mappedFrame, output)) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "Frame generation failed; rendering without it for the rest of this stream");
        m_FrameGen.reset();
        m_FrameGenState = FgFailed;
        return false;
    }

    const uint64_t processedUs = LiGetMicroseconds();
    m_FrameGenProcessUs += processedUs - arrivalUs;
    m_FrameGenSourceFrames++;
    {
        const PlVkFrameGenerator::GpuTiming gpu = m_FrameGen->gpuTiming();
        m_FrameGenGpuSamples = gpu.samples;
        m_FrameGenGpuCopyInUs = gpu.copyInUs;
        m_FrameGenGpuGenerateUs = gpu.generateUs;
        m_FrameGenGpuCopyOutUs = gpu.copyOutUs;
    }

    const int count = output.generatedCount + 1;
    const double stepUs = m_FrameGenIntervalUs / count;
    for (int i = 0; i < count; i++) {
        if (i > 0) {
            if (!swapchainPaced) {
                waitUntilUs(arrivalUs + (uint64_t)(i * stepUs));
            }

            // waitToRender() started the first swapchain frame
            if (!pl_swapchain_start_frame(m_Swapchain, &m_SwapchainFrame)) {
                // Occluded or being resized: skip the rest of this interval
                m_FrameGenTotalUs += LiGetMicroseconds() - arrivalUs;
                return true;
            }
            m_HasPendingSwapchainFrame = true;
        }

        pl_frame sourceFrame = frameFromRgbTexture(i < output.generatedCount ? output.generated[i] : output.real,
                                                   output.color);
        pl_frame targetFrame;
        pl_frame_from_swapchain(&targetFrame, &m_SwapchainFrame);

        // NB: Rendering failures must fall through to pl_swapchain_submit_frame()
        drawFrame(sourceFrame, targetFrame);

        m_HasPendingSwapchainFrame = false;
        if (!pl_swapchain_submit_frame(m_Swapchain)) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "pl_swapchain_submit_frame() failed");

            // Recreate the renderer
            SDL_Event event;
            event.type = SDL_RENDER_DEVICE_RESET;
            SDL_PushEvent(&event);
            return true;
        }

        // As in renderPlaceboFrame(), Windows swaps buffers after submitting
        pl_swapchain_swap_buffers(m_Swapchain);

        m_FrameGenPresented++;
        if (i < output.generatedCount) {
            m_FrameGenGenerated++;
        }
    }
    m_FrameGenTotalUs += LiGetMicroseconds() - arrivalUs;
    return true;
}
#endif

void PlVkRenderer::chooseVrrPresentMode()
{
    const char* driver = SDL_GetCurrentVideoDriver();
    const bool gamescope = qEnvironmentVariableIsSet("GAMESCOPE_WAYLAND_DISPLAY") ||
                           qgetenv("XDG_CURRENT_DESKTOP").toLower().contains("gamescope");

    // Whether the output actually scans out adaptively is not observable
    // here, so V-Sync stays synchronized: Mailbox (latched natively) or FIFO
    // (spaced by the software floor so presents never queue). Immediate gave
    // adaptive flips on X11/KMSDRM, but tears on a fixed-refresh panel or
    // with adaptive sync disabled; PLVK_VRR_ALLOW_TEARING=1 opts back into it
    // for outputs the user knows are in adaptive mode.
    const bool tearingAllowed = qEnvironmentVariableIntValue("PLVK_VRR_ALLOW_TEARING") != 0;
    const Vrr::PresentChoice choice = Vrr::chooseSynchronizedPresentMode(
        isPresentModeSupportedByPhysicalDevice(m_Vulkan->phys_device, VK_PRESENT_MODE_MAILBOX_KHR),
        isPresentModeSupportedByPhysicalDevice(m_Vulkan->phys_device, VK_PRESENT_MODE_IMMEDIATE_KHR),
        tearingAllowed);
    switch (choice.mode) {
    case Vrr::PresentMode::Mailbox:
        m_VkPresentMode = VK_PRESENT_MODE_MAILBOX_KHR;
        break;
    case Vrr::PresentMode::Immediate:
        m_VkPresentMode = VK_PRESENT_MODE_IMMEDIATE_KHR;
        break;
    case Vrr::PresentMode::Fifo:
        m_VkPresentMode = VK_PRESENT_MODE_FIFO_KHR;
        break;
    }
    m_VrrPresentMode = choice.mode;
    m_VrrProtection = choice.protection;
    m_VrrFallback = Vrr::FallbackReason::NoFallback;
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "VRR: using %s present mode (%s%s%s); the panel's adaptive sync state is not verified",
                Vrr::presentModeName(choice.mode),
                driver ? driver : "unknown",
                gamescope ? ", Gamescope" : "",
                choice.mode == Vrr::PresentMode::Immediate ? ", tearing allowed by PLVK_VRR_ALLOW_TEARING" : "");
    if (tearingAllowed && choice.mode != Vrr::PresentMode::Immediate) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "VRR: PLVK_VRR_ALLOW_TEARING is set but Immediate presentation is not supported");
    }
}

Vrr::IFramePresenter* PlVkRenderer::getVrrPresenter(Vrr::PresentProtection* protection,
                                                    Vrr::FallbackReason* reason)
{
    if (!m_VrrEnabled) {
        if (reason) {
            *reason = m_VrrFallback == Vrr::FallbackReason::NotRequested ?
                Vrr::FallbackReason::UnsupportedRenderer : m_VrrFallback;
        }
        return nullptr;
    }
    if (protection) {
        *protection = m_VrrProtection;
    }
    if (reason) {
        *reason = Vrr::FallbackReason::NoFallback;
    }
    return this;
}

int PlVkRenderer::formatOverlayStats(char* output, int length)
{
#ifdef Q_OS_WIN32
    const int state = m_FrameGenState.load();
    if (state == FgNotRequested || length <= 0) {
        return 0;
    }

    // Rates over the time since the previous overlay update
    const uint64_t now = LiGetMicroseconds();
    const uint64_t presented = m_FrameGenPresented.load();
    const uint64_t generated = m_FrameGenGenerated.load();
    const uint64_t sourceFrames = m_FrameGenSourceFrames.load();
    const uint64_t processUs = m_FrameGenProcessUs.load();
    const uint64_t totalUs = m_FrameGenTotalUs.load();
    const uint64_t gpuSamples = m_FrameGenGpuSamples.load();
    const uint64_t gpuCopyInUs = m_FrameGenGpuCopyInUs.load();
    const uint64_t gpuGenerateUs = m_FrameGenGpuGenerateUs.load();
    const uint64_t gpuCopyOutUs = m_FrameGenGpuCopyOutUs.load();
    double presentedFps = 0;
    double generatedFps = 0;
    double processMs = 0;
    double totalMs = 0;
    double gpuCopyInMs = 0;
    double gpuGenerateMs = 0;
    double gpuCopyOutMs = 0;
    if (m_FrameGenStatsUs != 0 && now > m_FrameGenStatsUs) {
        const double seconds = (now - m_FrameGenStatsUs) / 1000000.0;
        presentedFps = (presented - m_FrameGenStatsPresented) / seconds;
        generatedFps = (generated - m_FrameGenStatsGenerated) / seconds;
    }
    if (sourceFrames > m_FrameGenStatsSourceFrames) {
        const double frames = (double)(sourceFrames - m_FrameGenStatsSourceFrames);
        processMs = (processUs - m_FrameGenStatsProcessUs) / frames / 1000.0;
        totalMs = (totalUs - m_FrameGenStatsTotalUs) / frames / 1000.0;
    }
    if (gpuSamples > m_FrameGenStatsGpuSamples) {
        const double samples = (double)(gpuSamples - m_FrameGenStatsGpuSamples);
        gpuCopyInMs = (gpuCopyInUs - m_FrameGenStatsGpuCopyInUs) / samples / 1000.0;
        gpuGenerateMs = (gpuGenerateUs - m_FrameGenStatsGpuGenerateUs) / samples / 1000.0;
        gpuCopyOutMs = (gpuCopyOutUs - m_FrameGenStatsGpuCopyOutUs) / samples / 1000.0;
    }
    m_FrameGenStatsUs = now;
    m_FrameGenStatsPresented = presented;
    m_FrameGenStatsGenerated = generated;
    m_FrameGenStatsSourceFrames = sourceFrames;
    m_FrameGenStatsProcessUs = processUs;
    m_FrameGenStatsTotalUs = totalUs;
    m_FrameGenStatsGpuSamples = gpuSamples;
    m_FrameGenStatsGpuCopyInUs = gpuCopyInUs;
    m_FrameGenStatsGpuGenerateUs = gpuGenerateUs;
    m_FrameGenStatsGpuCopyOutUs = gpuCopyOutUs;

    int written;
    switch (state) {
    case FgActive:
        written = SDL_snprintf(output, length,
                               "Frame generation %dx: %.2f FPS presented (%.2f generated)\n"
                               "Frame generation time: %.2f ms per source frame (CPU %.2f ms)\n"
                               "Frame generation GPU: %.2f ms copy in, %.2f ms lsfg, %.2f ms copy out\n",
                               m_FrameGenMultiplier, presentedFps, generatedFps, totalMs, processMs,
                               gpuCopyInMs, gpuGenerateMs, gpuCopyOutMs);
        break;
    case FgUnavailable:
        written = SDL_snprintf(output, length,
                               "Frame generation %dx: unavailable (see the log)\n", m_FrameGenMultiplier);
        break;
    default:
        written = SDL_snprintf(output, length,
                               "Frame generation %dx: stopped after an error (see the log)\n", m_FrameGenMultiplier);
        break;
    }
    return SDL_clamp(written, 0, length - 1);
#else
    Q_UNUSED(output);
    Q_UNUSED(length);
    return 0;
#endif
}

const char* PlVkRenderer::getVrrPresentModeName()
{
    if (!m_VrrEnabled) {
        return "none";
    }
    switch (m_VrrPresentMode) {
    case Vrr::PresentMode::Mailbox:
        return "Vulkan Mailbox";
    case Vrr::PresentMode::Immediate:
        return "Vulkan Immediate";
    case Vrr::PresentMode::Fifo:
        return "Vulkan FIFO";
    }
    return "unknown";
}

bool PlVkRenderer::restoreSynchronizedPresentation()
{
    if (!m_VrrEnabled) {
        // Already FIFO: VRR was not requested or no adaptive mode was chosen.
        return true;
    }

    // A Mailbox or Immediate swapchain must not outlive VRR pacing: classic
    // pacing expects FIFO.
    m_VrrEnabled = false;
    m_VrrFallback = Vrr::FallbackReason::InitializationFailed;
    if (m_VkPresentMode == VK_PRESENT_MODE_FIFO_KHR) {
        return true;
    }
    m_VkPresentMode = VK_PRESENT_MODE_FIFO_KHR;
    if (!createSwapchain(m_SwapchainDepth)) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "VRR: could not restore FIFO presentation");
        return false;
    }
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "VRR: restored FIFO presentation");
    return true;
}

bool PlVkRenderer::vrrPrepareMappedFrame(pl_frame& mappedFrame, bool& retainsSource)
{
    retainsSource = false;
    m_VrrPrepared = false;
    m_VrrPrepareTiming = {};
    if (pl_gpu_is_failed(m_Vulkan->gpu)) {
        SDL_Event event;
        event.type = SDL_RENDER_DEVICE_RESET;
        SDL_PushEvent(&event);
        return false;
    }

    // A new colorspace can change the swapchain's format and colorimetry:
    // render this frame at present time against the actual image.
    if (applyColorspaceHint(mappedFrame.color)) {
        m_VrrSwapchainKnown = false;
    }
    if (!m_VrrSwapchainKnown) {
        m_VrrDirect = true;
        m_VrrDirectFrame = mappedFrame;
        retainsSource = true;
        return true;
    }

    pl_tex_params params = {};
    params.w = m_VrrWidth;
    params.h = m_VrrHeight;
    params.format = m_VrrFormat;
    params.renderable = true;
    params.sampleable = true;
    params.blit_src = !!(m_VrrFormat->caps & PL_FMT_CAP_BLITTABLE);
    params.debug_tag = PL_DEBUG_TAG;
    if (!pl_tex_recreate(m_Vulkan->gpu, &m_VrrTarget, &params)) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "VRR: pl_tex_recreate() failed for the prepared image");
        m_VrrDirect = true;
        m_VrrDirectFrame = mappedFrame;
        retainsSource = true;
        return true;
    }

    pl_swapchain_frame prepared = {};
    prepared.fbo = m_VrrTarget;
    prepared.color_space = m_VrrColor;
    prepared.color_repr = m_VrrRepr;
    pl_frame targetFrame;
    pl_frame_from_swapchain(&targetFrame, &prepared);
    const uint64_t renderStart = LiGetMicroseconds();
    const bool rendered = drawFrame(mappedFrame, targetFrame);
    noteVrrRenderResult(rendered);
    if (!rendered) {
        // The target holds no valid frame, so nothing is presented. Passes
        // recorded before the failure may still read the source: finish
        // them before the caller releases it.
        pl_gpu_finish(m_Vulkan->gpu);
        return false;
    }
    pl_gpu_flush(m_Vulkan->gpu);

    // Observe GPU completion within a bound: the source (a decoder surface or
    // the PyroWave planes) is then free for reuse, and the measured
    // preparation time teaches the controller how early to start.
    const uint64_t waitStart = LiGetMicroseconds();
    m_VrrPrepareTiming.renderSubmitUs = waitStart - renderStart;
    while (pl_tex_poll(m_Vulkan->gpu, m_VrrTarget, 1000000)) {
        if (LiGetMicroseconds() - waitStart > 50000 || pl_gpu_is_failed(m_Vulkan->gpu)) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "VRR: prepared image did not complete within 50 ms");
            SDL_Event event;
            event.type = SDL_RENDER_DEVICE_RESET;
            SDL_PushEvent(&event);
            return false;
        }
    }
    m_VrrPrepareTiming.gpuWaitUs = LiGetMicroseconds() - waitStart;
    m_VrrPrepared = true;
    return true;
}

bool PlVkRenderer::vrrPresentPrepared()
{
    m_VrrPresentId = 0;
    if (!m_VrrPrepared && !m_VrrDirect) {
        return false;
    }

    int drawableWidth, drawableHeight;
    SDL_Vulkan_GetDrawableSize(m_Window, &drawableWidth, &drawableHeight);
    pl_swapchain_frame swapchainFrame;
    if (!pl_swapchain_resize(m_Swapchain, &drawableWidth, &drawableHeight) ||
        !pl_swapchain_start_frame(m_Swapchain, &swapchainFrame)) {
        // Swapchain (re)creation fails while the window is occluded.
        vrrDiscardPrepared();
        return false;
    }

    const pl_color_space preparedColor = m_VrrColor;
    const pl_color_repr preparedRepr = m_VrrRepr;
    m_VrrColor = swapchainFrame.color_space;
    m_VrrRepr = swapchainFrame.color_repr;
    m_VrrFormat = swapchainFrame.fbo->params.format;
    m_VrrWidth = swapchainFrame.fbo->params.w;
    m_VrrHeight = swapchainFrame.fbo->params.h;
    m_VrrSwapchainKnown = m_VrrFormat != nullptr && (m_VrrFormat->caps & PL_FMT_CAP_RENDERABLE) &&
                          (m_VrrFormat->caps & PL_FMT_CAP_SAMPLEABLE);

    pl_frame targetFrame;
    pl_frame_from_swapchain(&targetFrame, &swapchainFrame);
    bool rendered = true;
    if (m_VrrDirect) {
        rendered = drawFrame(m_VrrDirectFrame, targetFrame);
        noteVrrRenderResult(rendered);
    }
    else if (m_VrrTarget->params.blit_src &&
             m_VrrTarget->params.format == swapchainFrame.fbo->params.format &&
             pl_color_space_equal(&preparedColor, &swapchainFrame.color_space) &&
             pl_color_repr_equal(&preparedRepr, &swapchainFrame.color_repr)) {
        // A same-format copy, scaled only if the window was resized since.
        pl_tex_blit_params blit = {};
        blit.src = m_VrrTarget;
        blit.dst = swapchainFrame.fbo;
        blit.sample_mode = PL_TEX_SAMPLE_LINEAR;
        pl_tex_blit(m_Vulkan->gpu, &blit);
    }
    else {
        // The swapchain changed format or colorimetry since preparation.
        pl_swapchain_frame prepared = {};
        prepared.fbo = m_VrrTarget;
        prepared.color_space = preparedColor;
        prepared.color_repr = preparedRepr;
        pl_frame sourceFrame;
        pl_frame_from_swapchain(&sourceFrame, &prepared);
        rendered = pl_render_image(m_Renderer, &sourceFrame, &targetFrame, &pl_render_fast_params);
        if (!rendered) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "VRR: pl_render_image() failed converting the prepared image");
        }
        noteVrrRenderResult(rendered);
    }
    if (!rendered) {
        // An acquired image must still be submitted; clear it to the
        // background rather than show whatever it held, and report the frame
        // as not presented.
        pl_frame_from_swapchain(&targetFrame, &swapchainFrame);
        pl_render_image(m_Renderer, nullptr, &targetFrame, &pl_render_fast_params);
    }

#ifdef HAVE_VULKAN_TIMING
    if (m_DisplayTiming) {
        // pl_swapchain_submit_frame() presents; tag that present.
        m_DisplayTiming->begin(++m_VrrPresentSerial);
    }
#endif
    const bool submitted = pl_swapchain_submit_frame(m_Swapchain);
#ifdef HAVE_VULKAN_TIMING
    m_VrrPresentId = m_DisplayTiming ? m_DisplayTiming->finish(submitted) : 0;
#endif
    if (m_VrrDirect) {
        // The retained source is read by this present: let the GPU finish
        // before the caller releases it. Only the first frame after a
        // colorspace change takes this path.
        pl_gpu_finish(m_Vulkan->gpu);
    }
    m_VrrPrepared = false;
    m_VrrDirect = false;
    if (!submitted) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "pl_swapchain_submit_frame() failed");
        SDL_Event event;
        event.type = SDL_RENDER_DEVICE_RESET;
        SDL_PushEvent(&event);
        return false;
    }

    // Bounds GPU work in flight; with a blit-only frame this returns quickly.
    pl_swapchain_swap_buffers(m_Swapchain);
    return rendered;
}

void PlVkRenderer::vrrDiscardPrepared()
{
    m_VrrPrepared = false;
    m_VrrDirect = false;
}

Vrr::PrepareResult PlVkRenderer::vrrPrepare(void* payload, bool)
{
    AVFrame* frame = static_cast<AVFrame*>(payload);
    pl_frame mappedFrame;
    if (!mapAvFrameToPlacebo(frame, &mappedFrame)) {
        return {};
    }
    bool retainsSource = false;
    if (!vrrPrepareMappedFrame(mappedFrame, retainsSource)) {
        unmapAvFrameFromPlacebo(frame, &mappedFrame);
        return {};
    }
    if (retainsSource) {
        m_VrrDirectAvFrame = frame;
        return {true, false};
    }
    // GPU reads of the decoder surface completed in preparation.
    unmapAvFrameFromPlacebo(frame, &mappedFrame);
    return {true, true};
}

Vrr::PresentResult PlVkRenderer::vrrPresent(bool)
{
    const bool presented = vrrPresentPrepared();
    if (m_VrrDirectAvFrame) {
        unmapAvFrameFromPlacebo(m_VrrDirectAvFrame, &m_VrrDirectFrame);
        m_VrrDirectAvFrame = nullptr;
    }
    Vrr::PresentResult result;
    result.presented = presented;
    result.presentId = presented ? m_VrrPresentId : 0;
    return result;
}

void PlVkRenderer::vrrCancel()
{
    vrrDiscardPrepared();
    if (m_VrrDirectAvFrame) {
        unmapAvFrameFromPlacebo(m_VrrDirectAvFrame, &m_VrrDirectFrame);
        m_VrrDirectAvFrame = nullptr;
    }
}

void PlVkRenderer::vrrRelease(void* payload)
{
    AVFrame* frame = static_cast<AVFrame*>(payload);
    av_frame_free(&frame);
}

void PlVkRenderer::vrrThreadStopping()
{
    vrrCancel();
}

bool PlVkRenderer::vrrPollDisplayed(Vrr::DisplayedPresent& displayed)
{
#ifdef HAVE_VULKAN_TIMING
    return m_DisplayTiming && m_DisplayTiming->poll(displayed);
#else
    (void)displayed;
    return false;
#endif
}

bool PlVkRenderer::testRenderFrame(AVFrame *frame)
{
#if PL_API_VER < 360
    {
        // Add a check for unrecognized pixel formats on older libplacebo
        // versions which will dereference a null pointer in this case.
        // See #1409 for details.
        pl_frame out;
        pl_frame_from_avframe(&out, frame);
        if (out.num_planes == 0) {
            return false;
        }
    }
#endif

    if (frame->format == AV_PIX_FMT_DRM_PRIME) {
        auto drmFrame = (AVDRMFrameDescriptor*)frame->data[0];

        // This can happen with out-of-tree FFmpeg patches if the V4L2
        // format lacks a mapping to a DRM format.
        if (drmFrame->nb_layers == 0) {
            return false;
        }

        // Current versions of libplacebo only support one plane per layer
        // and will assert if provided a frame that violates this constraint.
        for (int i = 0; i < drmFrame->nb_layers; i++) {
            if (drmFrame->layers[i].nb_planes != 1) {
                return false;
            }
        }
    }

    // Test if the frame can be mapped to libplacebo
    pl_frame mappedFrame;
    if (!mapAvFrameToPlacebo(frame, &mappedFrame)) {
        return false;
    }

    unmapAvFrameFromPlacebo(frame, &mappedFrame);
    return true;
}

// Takes ownership of surface in all cases!
bool PlVkRenderer::createOverlay(pl_overlay* overlay, SDL_Surface* surface)
{
    // Find a compatible texture format
    SDL_assert(surface->format->format == SDL_PIXELFORMAT_ARGB8888);
    pl_fmt texFormat = pl_find_named_fmt(m_Vulkan->gpu, "bgra8");
    if (!texFormat) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "pl_find_named_fmt(bgra8) failed");
        SDL_FreeSurface(surface);
        return false;
    }

    // Create a new texture for this overlay if necessary, otherwise reuse the existing texture.
    // NB: We're guaranteed that the render thread won't be reading this concurrently because
    // we set hasStagingOverlay to false above.
    pl_tex_params texParams = {};
    texParams.w = surface->w;
    texParams.h = surface->h;
    texParams.format = texFormat;
    texParams.sampleable = true;
    texParams.host_writable = true;
    texParams.blit_src = !!(texFormat->caps & PL_FMT_CAP_BLITTABLE);
    texParams.debug_tag = PL_DEBUG_TAG;
    if (!pl_tex_recreate(m_Vulkan->gpu, &overlay->tex, &texParams)) {
        pl_tex_destroy(m_Vulkan->gpu, &overlay->tex);
        SDL_zerop(overlay);
        SDL_FreeSurface(surface);
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "pl_tex_recreate() failed");
        return false;
    }

    // Upload the surface data to the new texture
    SDL_assert(!SDL_MUSTLOCK(surface));
    pl_tex_transfer_params xferParams = {};
    xferParams.tex = overlay->tex;
    xferParams.row_pitch = (size_t)surface->pitch;
    xferParams.ptr = surface->pixels;
    xferParams.callback = overlayUploadComplete;
    xferParams.priv = surface;
    if (!pl_tex_upload(m_Vulkan->gpu, &xferParams)) {
        pl_tex_destroy(m_Vulkan->gpu, &overlay->tex);
        SDL_zerop(overlay);
        SDL_FreeSurface(surface);
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "pl_tex_upload() failed");
        return false;
    }

    // surface is now owned by the texture upload process. It will be freed in overlayUploadComplete()

    // Initialize the rest of the overlay params
    overlay->mode = PL_OVERLAY_NORMAL;
    overlay->coords = PL_OVERLAY_COORDS_DST_FRAME;
    overlay->repr = pl_color_repr_rgb;
    overlay->color = pl_color_space_srgb;
    return true;
}

void PlVkRenderer::notifyOverlayUpdated(Overlay::OverlayType type)
{
    stageOverlaySurface(type,
                        Session::get()->getOverlayManager().getUpdatedOverlaySurface(type),
                        Session::get()->getOverlayManager().isOverlayEnabled(type));
}

void PlVkRenderer::notifyKeyboardOverlayUpdated()
{
    stageOverlaySurface(k_KeyboardOverlaySlot,
                        Session::get()->getOverlayManager().getUpdatedKeyboardSurface(),
                        Session::get()->getOverlayManager().isKeyboardVisible());
}

void PlVkRenderer::stageOverlaySurface(int slot, SDL_Surface* newSurface, bool enabled)
{
    if (newSurface == nullptr && enabled) {
        // The overlay is enabled and there is no new surface. Leave the old texture alone.
        return;
    }

    SDL_AtomicLock(&m_OverlayLock);
    // We want to clear the staging overlay flag even if a staging overlay is still present,
    // since this ensures the render thread will not read from a partially initialized pl_tex
    // as we modify or recreate the staging overlay texture outside the overlay lock.
    m_Overlays[slot].hasStagingOverlay = false;
    SDL_AtomicUnlock(&m_OverlayLock);

    // If there's no new staging overlay, free the old staging overlay texture.
    // NB: This is safe to do outside the overlay lock because we're guaranteed
    // to not have racing readers/writers if hasStagingOverlay is false.
    if (newSurface == nullptr) {
        pl_tex_destroy(m_Vulkan->gpu, &m_Overlays[slot].stagingOverlay.tex);
        SDL_zero(m_Overlays[slot].stagingOverlay);
        return;
    }

    // newSurface is now owned by the texture upload process
    if (!createOverlay(&m_Overlays[slot].stagingOverlay, newSurface)) {
        return;
    }

    // Make this staging overlay visible to the render thread
    SDL_AtomicLock(&m_OverlayLock);
    SDL_assert(!m_Overlays[slot].hasStagingOverlay);
    m_Overlays[slot].hasStagingOverlay = true;
    SDL_AtomicUnlock(&m_OverlayLock);
}

bool PlVkRenderer::notifyWindowChanged(PWINDOW_STATE_CHANGE_INFO info)
{
    // We can transparently handle size and display changes
    return !(info->stateChangeFlags & ~(WINDOW_STATE_CHANGE_SIZE | WINDOW_STATE_CHANGE_DISPLAY));
}

int PlVkRenderer::getRendererAttributes()
{
    // This renderer supports HDR (including tone mapping to SDR displays)
    return RENDERER_ATTRIBUTE_HDR_SUPPORT;
}

int PlVkRenderer::getDecoderColorspace()
{
    // We rely on libplacebo for color conversion, pick colorspace with the same primaries as sRGB
    return COLORSPACE_REC_709;
}

int PlVkRenderer::getDecoderColorRange()
{
    // Explicitly set the color range to full to fix raised black levels on OLED displays,
    // should also reduce banding artifacts in all situations
    return COLOR_RANGE_FULL;
}

int PlVkRenderer::getDecoderCapabilities()
{
    return CAPABILITY_REFERENCE_FRAME_INVALIDATION_HEVC |
           CAPABILITY_REFERENCE_FRAME_INVALIDATION_AV1;
}

bool PlVkRenderer::isPixelFormatSupported(int videoFormat, AVPixelFormat pixelFormat)
{
    if (m_HwDeviceType == AV_HWDEVICE_TYPE_VULKAN) {
        return pixelFormat == AV_PIX_FMT_VULKAN;
    }
    else if (m_Backend) {
        return m_Backend->isPixelFormatSupported(videoFormat, pixelFormat);
    }
    else {
        if (pixelFormat == AV_PIX_FMT_VULKAN) {
            // Vulkan frames are always supported
            return true;
        }
        else if (videoFormat & VIDEO_FORMAT_MASK_YUV444) {
            if (videoFormat & VIDEO_FORMAT_MASK_10BIT) {
                switch (pixelFormat) {
                case AV_PIX_FMT_P410:
                case AV_PIX_FMT_YUV444P10:
                    return true;
                default:
                    return false;
                }
            }
            else {
                switch (pixelFormat) {
                case AV_PIX_FMT_NV24:
                case AV_PIX_FMT_NV42:
                case AV_PIX_FMT_YUV444P:
                case AV_PIX_FMT_YUVJ444P:
                    return true;
                default:
                    return false;
                }
            }
        }
        else if (videoFormat & VIDEO_FORMAT_MASK_10BIT) {
            switch (pixelFormat) {
            case AV_PIX_FMT_P010:
            case AV_PIX_FMT_YUV420P10:
                return true;
            default:
                return false;
            }
        }
        else {
            switch (pixelFormat) {
            case AV_PIX_FMT_NV12:
            case AV_PIX_FMT_NV21:
            case AV_PIX_FMT_YUV420P:
            case AV_PIX_FMT_YUVJ420P:
                return true;
            default:
                return false;
            }
        }
    }
}

AVPixelFormat PlVkRenderer::getPreferredPixelFormat(int videoFormat)
{
    if (m_Backend) {
        return m_Backend->getPreferredPixelFormat(videoFormat);
    }
    else {
        return AV_PIX_FMT_VULKAN;
    }
}
