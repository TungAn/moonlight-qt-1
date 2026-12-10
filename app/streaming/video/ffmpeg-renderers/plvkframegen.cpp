#include "plvkframegen.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QMutex>
#include <QRegularExpression>
#include <QSettings>
#include <QStringList>

#include <SDL.h>

#include <windows.h>

#include <cstring>

// Frame generation pipeline overview (one decoded frame, multiplier N):
//
//   decoded frame --pl_render--> m_Real --copy--> source layer (iteration % 2)
//   signal sync S+1 --> plugin dispatch(N-1)
//   for each generated frame k = 1..N-1:
//     plugin acquire() --> plugin signals sync when frame k is in the destination
//     wait sync --> copy destination --> m_Generated[k-1] --> signal "read" (k < N-1)
//
// Copies run on libplacebo's graphics queue (locked through pl_vulkan) and
// synchronize with libplacebo through pl_vulkan_hold_ex()/release_ex() on a
// local timeline semaphore. The renderer then presents m_Generated[] and
// m_Real with its own pacing.

namespace {

constexpr const wchar_t* k_PluginFileName = L"pyrolight-lsfg.dll";
constexpr const char* k_ShaderDllName = "lsfg-vk.dll";

void pluginLog(void*, const char* message)
{
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "Frame generation plugin: %s", message);
}

// The plugin and its instance (shaders and pipelines) live for the process:
// creating an instance is slow, and renderers are recreated on every reset.
struct PluginState {
    QMutex lock;
    bool loadAttempted = false;
    const PyroFgApi* api = nullptr;
    PyroFgInstance* instance = nullptr;
    QString instanceDeviceId;
    QString instanceShaderDll;
};

PluginState& pluginState()
{
    static PluginState state;
    return state;
}

const PyroFgApi* loadPlugin()
{
    PluginState& state = pluginState();
    if (state.loadAttempted) {
        return state.api;
    }
    state.loadAttempted = true;

    QString path = qEnvironmentVariable("PYROLIGHT_FRAMEGEN_PLUGIN");
    if (path.isEmpty()) {
        path = QDir(QCoreApplication::applicationDirPath()).filePath(QString::fromWCharArray(k_PluginFileName));
    }
    path = QDir::toNativeSeparators(path);

    if (!QFileInfo::exists(path)) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "Frame generation requested, but the plugin %s was not found",
                    qPrintable(path));
        return nullptr;
    }

    HMODULE module = LoadLibraryExW(reinterpret_cast<LPCWSTR>(path.utf16()), nullptr,
                                    LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
    if (module == nullptr) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "Unable to load frame generation plugin %s: error %lu",
                     qPrintable(path), GetLastError());
        return nullptr;
    }

    auto getApi = reinterpret_cast<PyroFgGetApiFn>(GetProcAddress(module, PYRO_FG_ENTRY_POINT));
    const PyroFgApi* api = getApi != nullptr ? getApi() : nullptr;
    if (api == nullptr || api->abiVersion != PYRO_FG_ABI_VERSION || api->structSize < sizeof(PyroFgApi)) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "Frame generation plugin %s is incompatible (ABI %u, expected %u)",
                     qPrintable(path), api != nullptr ? api->abiVersion : 0, PYRO_FG_ABI_VERSION);
        // Keep the module loaded: unloading a plugin that may have started
        // threads is not safe, and this happens at most once per process.
        return nullptr;
    }

    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "Frame generation plugin loaded: %s (%s)",
                api->describe != nullptr ? api->describe() : "unknown",
                qPrintable(path));
    state.api = api;
    return api;
}

// Steam libraries from libraryfolders.vdf, including the Steam directory itself
QStringList steamLibraries()
{
    QStringList libraries;
    QSettings steam(QStringLiteral("HKEY_CURRENT_USER\\Software\\Valve\\Steam"), QSettings::NativeFormat);
    const QString steamPath = steam.value(QStringLiteral("SteamPath")).toString();
    if (steamPath.isEmpty()) {
        return libraries;
    }
    libraries.append(QDir::cleanPath(steamPath));

    QFile vdf(QDir(steamPath).filePath(QStringLiteral("steamapps/libraryfolders.vdf")));
    if (vdf.open(QIODevice::ReadOnly | QIODevice::Text)) {
        static const QRegularExpression pathEntry(QStringLiteral("\"path\"\\s+\"([^\"]+)\""));
        const QString contents = QString::fromUtf8(vdf.readAll());
        auto it = pathEntry.globalMatch(contents);
        while (it.hasNext()) {
            QString library = it.next().captured(1);
            library.replace(QStringLiteral("\\\\"), QStringLiteral("\\"));
            library = QDir::cleanPath(library);
            if (!libraries.contains(library, Qt::CaseInsensitive)) {
                libraries.append(library);
            }
        }
    }
    return libraries;
}

QString findShaderDll()
{
    const QString overridePath = qEnvironmentVariable("PYROLIGHT_LSFG_DLL");
    if (!overridePath.isEmpty()) {
        return QFileInfo::exists(overridePath) ? QDir::toNativeSeparators(overridePath) : QString();
    }

    const QString local = QDir(QCoreApplication::applicationDirPath()).filePath(QString::fromLatin1(k_ShaderDllName));
    if (QFileInfo::exists(local)) {
        return QDir::toNativeSeparators(local);
    }

    for (const QString& library : steamLibraries()) {
        const QString candidate = QDir(library).filePath(
            QStringLiteral("steamapps/common/Lossless Scaling/") + QString::fromLatin1(k_ShaderDllName));
        if (QFileInfo::exists(candidate)) {
            return QDir::toNativeSeparators(candidate);
        }
    }
    return QString();
}

bool hasExtension(pl_vulkan vulkan, const char* name)
{
    for (int i = 0; i < vulkan->num_extensions; i++) {
        if (strcmp(vulkan->extensions[i], name) == 0) {
            return true;
        }
    }
    return false;
}

#ifdef VK_KHR_internally_synchronized_queues
bool usesInternallySynchronizedQueues(pl_vulkan vulkan)
{
    for (auto* next = reinterpret_cast<const VkBaseInStructure*>(vulkan->features); next != nullptr; next = next->pNext) {
        if (next->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_INTERNALLY_SYNCHRONIZED_QUEUES_FEATURES_KHR) {
            return reinterpret_cast<const VkPhysicalDeviceInternallySynchronizedQueuesFeaturesKHR*>(next)->internallySynchronizedQueues;
        }
    }
    return false;
}
#else
bool usesInternallySynchronizedQueues(pl_vulkan)
{
    return false;
}
#endif

VkImageMemoryBarrier imageBarrier(VkImage image, VkImageLayout oldLayout, VkImageLayout newLayout,
                                  VkAccessFlags srcAccess, VkAccessFlags dstAccess,
                                  uint32_t baseLayer, uint32_t layerCount)
{
    VkImageMemoryBarrier barrier = {};
    barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    barrier.srcAccessMask = srcAccess;
    barrier.dstAccessMask = dstAccess;
    barrier.oldLayout = oldLayout;
    barrier.newLayout = newLayout;
    barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.image = image;
    barrier.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    barrier.subresourceRange.baseMipLevel = 0;
    barrier.subresourceRange.levelCount = 1;
    barrier.subresourceRange.baseArrayLayer = baseLayer;
    barrier.subresourceRange.layerCount = layerCount;
    return barrier;
}

} // namespace

const std::vector<const char*>& PlVkFrameGenerator::requiredDeviceExtensions()
{
    static const std::vector<const char*> extensions = {
        VK_KHR_EXTERNAL_MEMORY_WIN32_EXTENSION_NAME,
        VK_KHR_EXTERNAL_SEMAPHORE_WIN32_EXTENSION_NAME,
    };
    return extensions;
}

std::unique_ptr<PlVkFrameGenerator> PlVkFrameGenerator::create(pl_vulkan vulkan, const FRAMEGEN_PARAMETERS& params)
{
    std::unique_ptr<PlVkFrameGenerator> generator(new PlVkFrameGenerator());
    if (!generator->initialize(vulkan, params)) {
        return nullptr;
    }
    return generator;
}

bool PlVkFrameGenerator::initialize(pl_vulkan vulkan, const FRAMEGEN_PARAMETERS& params)
{
    m_Vulkan = vulkan;
    m_Multiplier = SDL_clamp(params.multiplier, 2, k_MaxMultiplier);
    m_FlowScale = SDL_clamp(params.flowScale, 0.25f, 1.0f);
    m_PerformanceMode = params.performanceMode;

    for (const char* extension : requiredDeviceExtensions()) {
        if (!hasExtension(vulkan, extension)) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "Frame generation unavailable: the Vulkan device lacks %s",
                        extension);
            return false;
        }
    }
    if (usesInternallySynchronizedQueues(vulkan)) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "Frame generation unavailable with internally synchronized Vulkan queues");
        return false;
    }

    if (!loadDeviceFunctions()) {
        return false;
    }

    // The plugin's device must be the same GPU as the renderer's
    auto getProperties = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(
        vulkan->get_proc_addr(vulkan->instance, "vkGetPhysicalDeviceProperties"));
    VkPhysicalDeviceProperties properties = {};
    getProperties(vulkan->phys_device, &properties);
    char deviceId[16];
    SDL_snprintf(deviceId, sizeof(deviceId), "%04x:%04x", properties.vendorID, properties.deviceID);

    const QString shaderDll = findShaderDll();
    if (shaderDll.isEmpty()) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "Frame generation unavailable: %s was not found. Install Lossless Scaling from Steam, "
                    "or set PYROLIGHT_LSFG_DLL to its path.",
                    k_ShaderDllName);
        return false;
    }

    {
        PluginState& state = pluginState();
        QMutexLocker locker(&state.lock);

        m_Api = loadPlugin();
        if (m_Api == nullptr) {
            return false;
        }

        if (state.instance != nullptr &&
                (state.instanceDeviceId != QLatin1String(deviceId) || state.instanceShaderDll != shaderDll)) {
            m_Api->destroyInstance(state.instance);
            state.instance = nullptr;
        }

        if (state.instance == nullptr) {
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "Creating frame generation instance on %s (%s) with shaders from %s",
                        properties.deviceName, deviceId, qPrintable(shaderDll));
            char error[512] = {};
            const uint64_t start = SDL_GetTicks64();
            state.instance = m_Api->createInstance(deviceId,
                                                   reinterpret_cast<const wchar_t*>(shaderDll.utf16()),
                                                   1, pluginLog, nullptr,
                                                   error, sizeof(error));
            if (state.instance == nullptr) {
                SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                             "Unable to create frame generation instance: %s", error);
                return false;
            }
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "Frame generation instance created in %u ms",
                        (unsigned)(SDL_GetTicks64() - start));
            state.instanceDeviceId = QLatin1String(deviceId);
            state.instanceShaderDll = shaderDll;
        }
        m_Instance = state.instance;
    }

    // Our copies run on libplacebo's graphics queue
    m_QueueFamily = vulkan->queue_graphics.index;
    fn_vkGetDeviceQueue(vulkan->device, m_QueueFamily, 0, &m_Queue);

    VkCommandPoolCreateInfo poolInfo = {};
    poolInfo.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    poolInfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    poolInfo.queueFamilyIndex = m_QueueFamily;
    if (fn_vkCreateCommandPool(vulkan->device, &poolInfo, nullptr, &m_CommandPool) != VK_SUCCESS) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "Frame generation: vkCreateCommandPool() failed");
        return false;
    }

    VkCommandBufferAllocateInfo allocInfo = {};
    allocInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    allocInfo.commandPool = m_CommandPool;
    allocInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    allocInfo.commandBufferCount = k_CommandBufferCount;
    if (fn_vkAllocateCommandBuffers(vulkan->device, &allocInfo, m_CommandBuffers) != VK_SUCCESS) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "Frame generation: vkAllocateCommandBuffers() failed");
        return false;
    }

    VkSemaphoreTypeCreateInfo typeInfo = {};
    typeInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO;
    typeInfo.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
    typeInfo.initialValue = 0;
    VkSemaphoreCreateInfo semaphoreInfo = {};
    semaphoreInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
    semaphoreInfo.pNext = &typeInfo;
    if (fn_vkCreateSemaphore(vulkan->device, &semaphoreInfo, nullptr, &m_Local) != VK_SUCCESS) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "Frame generation: vkCreateSemaphore() failed");
        return false;
    }

    m_TimingThread = std::thread(&PlVkFrameGenerator::timingLoop, this);

    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "Frame generation enabled: %dx, flow scale %.2f%s",
                m_Multiplier, m_FlowScale, m_PerformanceMode ? ", performance mode" : "");
    return true;
}

#define LOAD_DEVICE_FUNCTION(name) \
    fn_##name = reinterpret_cast<PFN_##name>(getDeviceProcAddr(m_Vulkan->device, #name)); \
    if (fn_##name == nullptr) { \
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "Frame generation: missing Vulkan function " #name); \
        return false; \
    }

bool PlVkFrameGenerator::loadDeviceFunctions()
{
    fn_vkGetPhysicalDeviceMemoryProperties = reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties>(
        m_Vulkan->get_proc_addr(m_Vulkan->instance, "vkGetPhysicalDeviceMemoryProperties"));
    auto getDeviceProcAddr = reinterpret_cast<PFN_vkGetDeviceProcAddr>(
        m_Vulkan->get_proc_addr(m_Vulkan->instance, "vkGetDeviceProcAddr"));
    if (fn_vkGetPhysicalDeviceMemoryProperties == nullptr || getDeviceProcAddr == nullptr) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "Frame generation: missing Vulkan instance functions");
        return false;
    }

    LOAD_DEVICE_FUNCTION(vkCreateImage);
    LOAD_DEVICE_FUNCTION(vkDestroyImage);
    LOAD_DEVICE_FUNCTION(vkGetImageMemoryRequirements);
    LOAD_DEVICE_FUNCTION(vkAllocateMemory);
    LOAD_DEVICE_FUNCTION(vkFreeMemory);
    LOAD_DEVICE_FUNCTION(vkBindImageMemory);
    LOAD_DEVICE_FUNCTION(vkCreateSemaphore);
    LOAD_DEVICE_FUNCTION(vkDestroySemaphore);
    LOAD_DEVICE_FUNCTION(vkImportSemaphoreWin32HandleKHR);
    LOAD_DEVICE_FUNCTION(vkWaitSemaphores);
    LOAD_DEVICE_FUNCTION(vkSignalSemaphore);
    LOAD_DEVICE_FUNCTION(vkGetDeviceQueue);
    LOAD_DEVICE_FUNCTION(vkCreateCommandPool);
    LOAD_DEVICE_FUNCTION(vkDestroyCommandPool);
    LOAD_DEVICE_FUNCTION(vkAllocateCommandBuffers);
    LOAD_DEVICE_FUNCTION(vkResetCommandBuffer);
    LOAD_DEVICE_FUNCTION(vkBeginCommandBuffer);
    LOAD_DEVICE_FUNCTION(vkEndCommandBuffer);
    LOAD_DEVICE_FUNCTION(vkCmdPipelineBarrier);
    LOAD_DEVICE_FUNCTION(vkCmdCopyImage);
    LOAD_DEVICE_FUNCTION(vkQueueSubmit);
    return true;
}

PlVkFrameGenerator::~PlVkFrameGenerator()
{
    if (m_Vulkan == nullptr) {
        return;
    }

    destroyContext();

    if (m_TimingThread.joinable()) {
        {
            std::lock_guard<std::mutex> lock(m_TimingLock);
            m_TimingStop = true;
        }
        m_TimingCv.notify_all();
        m_TimingThread.join();
    }

    if (m_CommandPool != VK_NULL_HANDLE) {
        fn_vkDestroyCommandPool(m_Vulkan->device, m_CommandPool, nullptr);
    }
    if (m_Local != VK_NULL_HANDLE) {
        fn_vkDestroySemaphore(m_Vulkan->device, m_Local, nullptr);
    }
    // The plugin instance is shared across renderers and kept for the process
}

bool PlVkFrameGenerator::waitLocal(uint64_t value)
{
    if (value == 0 || m_Local == VK_NULL_HANDLE) {
        return true;
    }
    VkSemaphoreWaitInfo waitInfo = {};
    waitInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO;
    waitInfo.semaphoreCount = 1;
    waitInfo.pSemaphores = &m_Local;
    waitInfo.pValues = &value;
    // One second is far beyond any frame; a timeout means the GPU is stuck
    return fn_vkWaitSemaphores(m_Vulkan->device, &waitInfo, 1000000000ULL) == VK_SUCCESS;
}

void PlVkFrameGenerator::abortIteration()
{
    // Unblock any plugin work waiting for a value we will never signal, so
    // destroying the context cannot hang.
    if (m_Sync != VK_NULL_HANDLE) {
        VkSemaphoreSignalInfo signalInfo = {};
        signalInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO;
        signalInfo.semaphore = m_Sync;
        signalInfo.value = m_SyncValue + 1000;
        fn_vkSignalSemaphore(m_Vulkan->device, &signalInfo);
        m_SyncValue = signalInfo.value;
    }
}

bool PlVkFrameGenerator::waitSemaphore(VkSemaphore semaphore, uint64_t value, uint64_t timeoutNs)
{
    VkSemaphoreWaitInfo waitInfo = {};
    waitInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO;
    waitInfo.semaphoreCount = 1;
    waitInfo.pSemaphores = &semaphore;
    waitInfo.pValues = &value;
    return fn_vkWaitSemaphores(m_Vulkan->device, &waitInfo, timeoutNs) == VK_SUCCESS;
}

void PlVkFrameGenerator::timingLoop()
{
    std::unique_lock<std::mutex> lock(m_TimingLock);
    for (;;) {
        m_TimingCv.wait(lock, [this] { return m_TimingStop || !m_TimingQueue.empty(); });
        if (m_TimingStop) {
            return;
        }

        // Only time a frame when the thread is caught up, so each wait starts
        // before the signal it times
        const bool caughtUp = m_TimingQueue.size() == 1;
        const TimingSample sample = m_TimingQueue.front();
        m_TimingQueue.pop_front();
        if (!caughtUp) {
            continue;
        }

        // m_Sync and m_Local stay valid while busy: drainTiming() waits for it
        m_TimingBusy = true;
        const VkSemaphore sync = m_Sync;
        const VkSemaphore local = m_Local;
        lock.unlock();

        const uint64_t timeoutNs = 500000000ULL;
        uint64_t times[4] = {};
        bool ok = waitSemaphore(local, sample.realRendered, timeoutNs);
        times[0] = LiGetMicroseconds();
        ok = ok && waitSemaphore(sync, sample.sourceReady, timeoutNs);
        times[1] = LiGetMicroseconds();
        ok = ok && waitSemaphore(sync, sample.lastReady, timeoutNs);
        times[2] = LiGetMicroseconds();
        ok = ok && waitSemaphore(local, sample.lastCopied, timeoutNs);
        times[3] = LiGetMicroseconds();
        if (ok) {
            m_TimingCopyInUs += times[1] - times[0];
            m_TimingGenerateUs += times[2] - times[1];
            m_TimingCopyOutUs += times[3] - times[2];
            m_TimingSamples++;
        }

        lock.lock();
        m_TimingBusy = false;
        m_TimingCv.notify_all();
    }
}

void PlVkFrameGenerator::drainTiming()
{
    std::unique_lock<std::mutex> lock(m_TimingLock);
    m_TimingQueue.clear();
    m_TimingCv.wait(lock, [this] { return !m_TimingBusy; });
}

PlVkFrameGenerator::GpuTiming PlVkFrameGenerator::gpuTiming() const
{
    GpuTiming timing;
    timing.samples = m_TimingSamples.load();
    timing.copyInUs = m_TimingCopyInUs.load();
    timing.generateUs = m_TimingGenerateUs.load();
    timing.copyOutUs = m_TimingCopyOutUs.load();
    return timing;
}

void PlVkFrameGenerator::destroyContext()
{
    // Our copies wait on the plugin and the plugin waits on our copies:
    // finish ours first, then let the plugin drain.
    if (!waitLocal(m_LocalValue)) {
        abortIteration();
    }
    drainTiming();

    if (m_Context != nullptr) {
        m_Api->destroyContext(m_Context);
        m_Context = nullptr;
    }

    pl_tex_destroy(m_Vulkan->gpu, &m_Real);
    for (pl_tex& tex : m_Generated) {
        pl_tex_destroy(m_Vulkan->gpu, &tex);
    }

    if (m_SourceImage != VK_NULL_HANDLE) fn_vkDestroyImage(m_Vulkan->device, m_SourceImage, nullptr);
    if (m_SourceMemory != VK_NULL_HANDLE) fn_vkFreeMemory(m_Vulkan->device, m_SourceMemory, nullptr);
    if (m_DestinationImage != VK_NULL_HANDLE) fn_vkDestroyImage(m_Vulkan->device, m_DestinationImage, nullptr);
    if (m_DestinationMemory != VK_NULL_HANDLE) fn_vkFreeMemory(m_Vulkan->device, m_DestinationMemory, nullptr);
    if (m_Sync != VK_NULL_HANDLE) fn_vkDestroySemaphore(m_Vulkan->device, m_Sync, nullptr);
    m_SourceImage = m_DestinationImage = VK_NULL_HANDLE;
    m_SourceMemory = m_DestinationMemory = VK_NULL_HANDLE;
    m_Sync = VK_NULL_HANDLE;
    m_SyncValue = 0;
    m_LastReadyValue = 0;
    m_Iteration = 0;
    m_Width = m_Height = 0;
}

bool PlVkFrameGenerator::importImage(void* handle, uint32_t layers, VkImageUsageFlags usage,
                                     VkImage* image, VkDeviceMemory* memory)
{
    // Must match the plugin's image exactly (see pyrolight_framegen.h)
    VkExternalMemoryImageCreateInfo externalInfo = {};
    externalInfo.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO;
    externalInfo.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT;

    VkImageCreateInfo imageInfo = {};
    imageInfo.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    imageInfo.pNext = &externalInfo;
    imageInfo.imageType = VK_IMAGE_TYPE_2D;
    imageInfo.format = m_Format;
    imageInfo.extent = { (uint32_t)m_Width, (uint32_t)m_Height, 1 };
    imageInfo.mipLevels = 1;
    imageInfo.arrayLayers = layers;
    imageInfo.samples = VK_SAMPLE_COUNT_1_BIT;
    imageInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
    imageInfo.usage = usage;
    imageInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    imageInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (fn_vkCreateImage(m_Vulkan->device, &imageInfo, nullptr, image) != VK_SUCCESS) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "Frame generation: vkCreateImage() failed");
        return false;
    }

    VkMemoryRequirements requirements = {};
    fn_vkGetImageMemoryRequirements(m_Vulkan->device, *image, &requirements);

    VkPhysicalDeviceMemoryProperties memoryProperties = {};
    fn_vkGetPhysicalDeviceMemoryProperties(m_Vulkan->phys_device, &memoryProperties);
    uint32_t memoryType = UINT32_MAX;
    for (uint32_t i = 0; i < memoryProperties.memoryTypeCount; i++) {
        if ((requirements.memoryTypeBits & (1u << i)) &&
                (memoryProperties.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) {
            memoryType = i;
            break;
        }
    }
    if (memoryType == UINT32_MAX) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "Frame generation: no device-local memory type for shared image");
        return false;
    }

    VkMemoryDedicatedAllocateInfo dedicatedInfo = {};
    dedicatedInfo.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO;
    dedicatedInfo.image = *image;

    VkImportMemoryWin32HandleInfoKHR importInfo = {};
    importInfo.sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_WIN32_HANDLE_INFO_KHR;
    importInfo.pNext = &dedicatedInfo;
    importInfo.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT;
    importInfo.handle = (HANDLE)handle;

    VkMemoryAllocateInfo allocInfo = {};
    allocInfo.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    allocInfo.pNext = &importInfo;
    allocInfo.allocationSize = requirements.size;
    allocInfo.memoryTypeIndex = memoryType;
    VkResult result = fn_vkAllocateMemory(m_Vulkan->device, &allocInfo, nullptr, memory);
    if (result != VK_SUCCESS) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "Frame generation: importing shared image memory failed: %d", result);
        return false;
    }

    result = fn_vkBindImageMemory(m_Vulkan->device, *image, *memory, 0);
    if (result != VK_SUCCESS) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "Frame generation: vkBindImageMemory() failed: %d", result);
        return false;
    }
    return true;
}

bool PlVkFrameGenerator::importSemaphore(void* handle)
{
    VkSemaphoreTypeCreateInfo typeInfo = {};
    typeInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO;
    typeInfo.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
    typeInfo.initialValue = 0;
    VkSemaphoreCreateInfo semaphoreInfo = {};
    semaphoreInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
    semaphoreInfo.pNext = &typeInfo;
    if (fn_vkCreateSemaphore(m_Vulkan->device, &semaphoreInfo, nullptr, &m_Sync) != VK_SUCCESS) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "Frame generation: vkCreateSemaphore() failed");
        return false;
    }

    VkImportSemaphoreWin32HandleInfoKHR importInfo = {};
    importInfo.sType = VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_WIN32_HANDLE_INFO_KHR;
    importInfo.semaphore = m_Sync;
    importInfo.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_WIN32_BIT;
    importInfo.handle = (HANDLE)handle;
    VkResult result = fn_vkImportSemaphoreWin32HandleKHR(m_Vulkan->device, &importInfo);
    if (result != VK_SUCCESS) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "Frame generation: importing the sync semaphore failed: %d", result);
        return false;
    }
    return true;
}

bool PlVkFrameGenerator::ensureContext(int width, int height, bool hdr)
{
    if (m_Context != nullptr && width == m_Width && height == m_Height && hdr == m_Hdr) {
        return true;
    }

    destroyContext();

    m_Width = width;
    m_Height = height;
    m_Hdr = hdr;

    // HDR10 frames stay PQ-encoded; SDR frames are generated in sRGB
    const char* formatName;
    PyroFgBitDepth depth;
    PyroFgColorSpace colorSpace;
    PyroFgTransfer transfer;
    if (hdr) {
        m_Format = VK_FORMAT_A2B10G10R10_UNORM_PACK32;
        formatName = "rgb10a2";
        depth = PYRO_FG_DEPTH_A2B10G10R10;
        colorSpace = PYRO_FG_COLORSPACE_HDR10;
        transfer = PYRO_FG_TRANSFER_PQ;
    }
    else {
        m_Format = VK_FORMAT_R8G8B8A8_UNORM;
        formatName = "rgba8";
        depth = PYRO_FG_DEPTH_RGBA8;
        colorSpace = PYRO_FG_COLORSPACE_SRGB;
        transfer = PYRO_FG_TRANSFER_SRGB;
    }

    PyroFgExports exports = {};
    char error[512] = {};
    m_Context = m_Api->createContext(m_Instance, (uint32_t)width, (uint32_t)height,
                                     m_FlowScale, m_PerformanceMode ? 1 : 0,
                                     depth, colorSpace, transfer,
                                     &exports, error, sizeof(error));
    if (m_Context == nullptr) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "Unable to create frame generation context: %s", error);
        return false;
    }

    // Imports of opaque Win32 handles do not take ownership of them
    const bool imported = importImage(exports.sourceMemory, 2,
                                      VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                                      &m_SourceImage, &m_SourceMemory) &&
                          importImage(exports.destinationMemory, 1,
                                      VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                                      &m_DestinationImage, &m_DestinationMemory) &&
                          importSemaphore(exports.syncSemaphore);
    for (void* handle : { exports.sourceMemory, exports.destinationMemory, exports.syncSemaphore }) {
        if (handle != nullptr) {
            CloseHandle((HANDLE)handle);
        }
    }
    if (!imported) {
        destroyContext();
        return false;
    }

    pl_fmt format = pl_find_named_fmt(m_Vulkan->gpu, formatName);
    if (format == nullptr) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "Frame generation: libplacebo lacks format %s", formatName);
        destroyContext();
        return false;
    }

    pl_tex_params texParams = {};
    texParams.w = width;
    texParams.h = height;
    texParams.format = format;
    texParams.sampleable = true;
    texParams.renderable = true;
    texParams.blit_src = true;
    texParams.blit_dst = true;
    m_Real = pl_tex_create(m_Vulkan->gpu, &texParams);
    for (int i = 0; i < m_Multiplier - 1; i++) {
        m_Generated[i] = pl_tex_create(m_Vulkan->gpu, &texParams);
    }

    bool texturesOk = m_Real != nullptr;
    for (int i = 0; i < m_Multiplier - 1; i++) {
        texturesOk = texturesOk && m_Generated[i] != nullptr;
    }
    VkFormat realFormat = VK_FORMAT_UNDEFINED;
    if (texturesOk) {
        pl_vulkan_unwrap(m_Vulkan->gpu, m_Real, &realFormat, nullptr);
    }
    if (!texturesOk || realFormat != m_Format) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "Frame generation: unable to create %dx%d %s textures", width, height, formatName);
        destroyContext();
        return false;
    }

    if (hdr) {
        m_WorkColor = pl_color_space_hdr10;
    }
    else {
        m_WorkColor = pl_color_space_srgb;
    }

    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "Frame generation context: %dx%d %s",
                width, height, hdr ? "HDR10" : "SDR");
    return true;
}

VkCommandBuffer PlVkFrameGenerator::nextCommandBuffer()
{
    const int index = m_NextCommandBuffer;
    m_NextCommandBuffer = (m_NextCommandBuffer + 1) % k_CommandBufferCount;

    // Wait for the previous use of this command buffer to complete
    if (!waitLocal(m_CommandBufferValues[index])) {
        return VK_NULL_HANDLE;
    }

    VkCommandBuffer cmd = m_CommandBuffers[index];
    fn_vkResetCommandBuffer(cmd, 0);

    VkCommandBufferBeginInfo beginInfo = {};
    beginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    beginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (fn_vkBeginCommandBuffer(cmd, &beginInfo) != VK_SUCCESS) {
        return VK_NULL_HANDLE;
    }

    // Completion of this submission is the next local value signaled
    m_CommandBufferValues[index] = m_LocalValue + 1;
    return cmd;
}

bool PlVkFrameGenerator::submitCopy(VkCommandBuffer cmd,
                                    const VkSemaphore* waitSemaphores, const uint64_t* waitValues, uint32_t waitCount,
                                    const VkSemaphore* signalSemaphores, const uint64_t* signalValues, uint32_t signalCount)
{
    if (fn_vkEndCommandBuffer(cmd) != VK_SUCCESS) {
        return false;
    }

    VkPipelineStageFlags waitStages[4] = {
        VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
        VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
    };
    SDL_assert(waitCount <= SDL_arraysize(waitStages));

    VkTimelineSemaphoreSubmitInfo timelineInfo = {};
    timelineInfo.sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO;
    timelineInfo.waitSemaphoreValueCount = waitCount;
    timelineInfo.pWaitSemaphoreValues = waitValues;
    timelineInfo.signalSemaphoreValueCount = signalCount;
    timelineInfo.pSignalSemaphoreValues = signalValues;

    VkSubmitInfo submitInfo = {};
    submitInfo.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    submitInfo.pNext = &timelineInfo;
    submitInfo.waitSemaphoreCount = waitCount;
    submitInfo.pWaitSemaphores = waitSemaphores;
    submitInfo.pWaitDstStageMask = waitStages;
    submitInfo.commandBufferCount = 1;
    submitInfo.pCommandBuffers = &cmd;
    submitInfo.signalSemaphoreCount = signalCount;
    submitInfo.pSignalSemaphores = signalSemaphores;

    m_Vulkan->lock_queue(m_Vulkan, m_QueueFamily, 0);
    VkResult result = fn_vkQueueSubmit(m_Queue, 1, &submitInfo, VK_NULL_HANDLE);
    m_Vulkan->unlock_queue(m_Vulkan, m_QueueFamily, 0);
    if (result != VK_SUCCESS) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "Frame generation: vkQueueSubmit() failed: %d", result);
        return false;
    }
    return true;
}

bool PlVkFrameGenerator::process(pl_renderer renderer, const pl_frame& source, Output& output)
{
    const int width = (int)SDL_lroundf(source.crop.x1 - source.crop.x0);
    const int height = (int)SDL_lroundf(source.crop.y1 - source.crop.y0);
    const bool hdr = pl_color_space_is_hdr(&source.color);
    if (width <= 0 || height <= 0 || !ensureContext(width, height, hdr)) {
        return false;
    }

    // 1. Render the decoded frame into the intermediate texture
    pl_frame target = {};
    target.num_planes = 1;
    target.planes[0].texture = m_Real;
    target.planes[0].components = 4;
    target.planes[0].component_mapping[0] = PL_CHANNEL_R;
    target.planes[0].component_mapping[1] = PL_CHANNEL_G;
    target.planes[0].component_mapping[2] = PL_CHANNEL_B;
    target.planes[0].component_mapping[3] = PL_CHANNEL_A;
    target.repr = pl_color_repr_rgb;
    target.color = m_WorkColor;
    if (hdr) {
        target.color.hdr = source.color.hdr;
    }
    target.crop = { 0, 0, (float)width, (float)height };

    pl_frame image = source;
    image.num_overlays = 0;
    image.overlays = nullptr;
    if (!pl_render_image(renderer, &image, &target, &pl_render_fast_params)) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "Frame generation: pl_render_image() failed");
        return false;
    }

    // 2. Copy it into the source layer for this iteration
    VkFormat format;
    const VkImage realImage = pl_vulkan_unwrap(m_Vulkan->gpu, m_Real, &format, nullptr);

    pl_vulkan_hold_params hold = {};
    hold.tex = m_Real;
    hold.layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    hold.qf = VK_QUEUE_FAMILY_IGNORED;
    hold.semaphore = { m_Local, ++m_LocalValue };
    if (!pl_vulkan_hold_ex(m_Vulkan->gpu, &hold)) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "Frame generation: pl_vulkan_hold_ex() failed");
        return false;
    }
    const uint64_t realHeld = m_LocalValue;

    VkCommandBuffer cmd = nextCommandBuffer();
    if (cmd == VK_NULL_HANDLE) {
        abortIteration();
        return false;
    }

    // The first frame fills both layers so the first interpolation is valid
    const uint32_t slot = (uint32_t)(m_Iteration % 2);
    const uint32_t firstLayer = m_Iteration == 0 ? 0 : slot;
    const uint32_t layerCount = m_Iteration == 0 ? 2 : 1;

    VkImageMemoryBarrier toTransfer = imageBarrier(m_SourceImage, VK_IMAGE_LAYOUT_UNDEFINED,
                                                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                                   0, VK_ACCESS_TRANSFER_WRITE_BIT,
                                                   firstLayer, layerCount);
    fn_vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                            0, 0, nullptr, 0, nullptr, 1, &toTransfer);

    VkImageCopy region = {};
    region.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    region.srcSubresource.layerCount = 1;
    region.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    region.dstSubresource.layerCount = 1;
    region.extent = { (uint32_t)width, (uint32_t)height, 1 };
    for (uint32_t layer = firstLayer; layer < firstLayer + layerCount; layer++) {
        region.dstSubresource.baseArrayLayer = layer;
        fn_vkCmdCopyImage(cmd, realImage, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                          m_SourceImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
    }

    VkImageMemoryBarrier toGeneral = imageBarrier(m_SourceImage, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                                  VK_IMAGE_LAYOUT_GENERAL,
                                                  VK_ACCESS_TRANSFER_WRITE_BIT, 0,
                                                  firstLayer, layerCount);
    fn_vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                            0, 0, nullptr, 0, nullptr, 1, &toGeneral);

    {
        // Wait for libplacebo's render and for the plugin to finish the
        // previous iteration, which still reads the layer we overwrite.
        const VkSemaphore waits[] = { m_Local, m_Sync };
        const uint64_t waitValues[] = { realHeld, m_LastReadyValue };
        const uint32_t waitCount = m_LastReadyValue != 0 ? 2 : 1;
        const uint64_t sourceReady = ++m_SyncValue;
        m_LastSourceReady = sourceReady;
        const uint64_t copied = ++m_LocalValue;
        const VkSemaphore signalList[] = { m_Sync, m_Local };
        const uint64_t signalValues[] = { sourceReady, copied };
        if (!submitCopy(cmd, waits, waitValues, waitCount, signalList, signalValues, 2)) {
            abortIteration();
            return false;
        }
    }

    pl_vulkan_release_params release = {};
    release.tex = m_Real;
    release.layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    release.qf = VK_QUEUE_FAMILY_IGNORED;
    release.semaphore = { m_Local, m_LocalValue };
    pl_vulkan_release_ex(m_Vulkan->gpu, &release);

    // 3. Generate frames and copy each one out of the destination image
    const int total = m_Multiplier - 1;
    char error[512] = {};
    if (!m_Api->dispatch(m_Context, (uint32_t)total, error, sizeof(error))) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "Frame generation dispatch failed: %s", error);
        abortIteration();
        return false;
    }
    m_Iteration++;

    for (int k = 0; k < total; k++) {
        if (!m_Api->acquire(m_Context, error, sizeof(error))) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "Frame generation acquire failed: %s", error);
            abortIteration();
            return false;
        }
        const uint64_t frameReady = ++m_SyncValue;
        m_LastReadyValue = frameReady;

        hold = {};
        hold.tex = m_Generated[k];
        hold.layout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        hold.qf = VK_QUEUE_FAMILY_IGNORED;
        hold.semaphore = { m_Local, ++m_LocalValue };
        if (!pl_vulkan_hold_ex(m_Vulkan->gpu, &hold)) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "Frame generation: pl_vulkan_hold_ex() failed");
            abortIteration();
            return false;
        }
        const uint64_t generatedHeld = m_LocalValue;

        cmd = nextCommandBuffer();
        if (cmd == VK_NULL_HANDLE) {
            abortIteration();
            return false;
        }

        // The plugin leaves the destination in GENERAL; the sync semaphore
        // wait makes its writes visible to our transfer.
        region.dstSubresource.baseArrayLayer = 0;
        fn_vkCmdCopyImage(cmd, m_DestinationImage, VK_IMAGE_LAYOUT_GENERAL,
                          pl_vulkan_unwrap(m_Vulkan->gpu, m_Generated[k], &format, nullptr),
                          VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);

        const VkSemaphore waits[] = { m_Local, m_Sync };
        const uint64_t waitValues[] = { generatedHeld, frameReady };
        const bool moreFrames = k + 1 < total;
        const uint64_t copied = ++m_LocalValue;
        const uint64_t frameRead = moreFrames ? ++m_SyncValue : 0;
        const VkSemaphore signalList[] = { m_Local, m_Sync };
        const uint64_t signalValues[] = { copied, frameRead };
        if (!submitCopy(cmd, waits, waitValues, 2, signalList, signalValues, moreFrames ? 2 : 1)) {
            abortIteration();
            return false;
        }

        release = {};
        release.tex = m_Generated[k];
        release.layout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        release.qf = VK_QUEUE_FAMILY_IGNORED;
        release.semaphore = { m_Local, copied };
        pl_vulkan_release_ex(m_Vulkan->gpu, &release);

        output.generated[k] = m_Generated[k];
    }

    {
        std::lock_guard<std::mutex> lock(m_TimingLock);
        m_TimingQueue.push_back({ realHeld, m_LastSourceReady, m_LastReadyValue, m_LocalValue });
    }
    m_TimingCv.notify_one();

    output.generatedCount = total;
    output.real = m_Real;
    output.color = target.color;
    return true;
}
