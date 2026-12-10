// SPDX-License-Identifier: MIT
//
// Pyrolight frame generation plugin interface.
//
// A frame generation plugin is an optional DLL loaded at stream start by the
// Vulkan renderer. Pyrolight contains no frame generation code of its own: it
// renders each decoded frame into a shared image, asks the plugin to generate
// intermediate frames, and presents them. The plugin owns its own Vulkan
// instance and device on the same GPU and shares memory and a timeline
// semaphore with Pyrolight through opaque Win32 handles.
//
// This header is MIT-licensed so that plugins under any license can implement
// it. Only plain C types cross the boundary, so the plugin may be built with a
// different compiler or C++ runtime than Pyrolight.

#pragma once

#include <stddef.h>
#include <stdint.h>
#include <wchar.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PYRO_FG_ABI_VERSION 1u

// Name of the exported entry point: const PyroFgApi* pyroFgGetApi(void)
#define PYRO_FG_ENTRY_POINT "pyroFgGetApi"

typedef struct PyroFgInstance PyroFgInstance;
typedef struct PyroFgContext PyroFgContext;

typedef void (*PyroFgLogFn)(void* user, const char* message);

// Pixel layout of the shared source and destination images.
typedef enum PyroFgBitDepth {
    PYRO_FG_DEPTH_RGBA8 = 0,       // VK_FORMAT_R8G8B8A8_UNORM
    PYRO_FG_DEPTH_A2B10G10R10 = 1, // VK_FORMAT_A2B10G10R10_UNORM_PACK32
    PYRO_FG_DEPTH_RGBA16F = 2      // VK_FORMAT_R16G16B16A16_SFLOAT
} PyroFgBitDepth;

typedef enum PyroFgColorSpace {
    PYRO_FG_COLORSPACE_SRGB = 0,  // sRGB / BT.709 primaries
    PYRO_FG_COLORSPACE_HDR10 = 1, // BT.2020 primaries
    PYRO_FG_COLORSPACE_SCRGB = 2,
    PYRO_FG_COLORSPACE_DCIP3 = 3
} PyroFgColorSpace;

typedef enum PyroFgTransfer {
    PYRO_FG_TRANSFER_SRGB = 0,
    PYRO_FG_TRANSFER_LINEAR = 1,
    PYRO_FG_TRANSFER_PQ = 2,
    PYRO_FG_TRANSFER_HLG = 3,
    PYRO_FG_TRANSFER_SCRGB = 4,
    PYRO_FG_TRANSFER_DCIP3 = 5
} PyroFgTransfer;

// Win32 handles exported by a context. Pyrolight imports them into its own
// device and closes them afterwards.
//
// - source: one dedicated allocation holding an optimal-tiling 2D image with
//   2 array layers. Before generating frames between the previous and the
//   next frame, the next frame is written to layer (iteration % 2), starting
//   with iteration 0.
// - destination: one dedicated allocation holding an optimal-tiling 2D image
//   with 1 layer, into which every generated frame is written in turn.
// - sync: a timeline semaphore starting at 0 (see dispatch()).
//
// Both images are VK_IMAGE_TYPE_2D, 1 mip level, VK_SAMPLE_COUNT_1_BIT,
// VK_SHARING_MODE_EXCLUSIVE, with the extent and format of the context.
// The source is created with STORAGE | SAMPLED | TRANSFER_DST usage and the
// destination with STORAGE | SAMPLED | TRANSFER_SRC usage. Memory and
// semaphore handles are VK_EXTERNAL_*_HANDLE_TYPE_OPAQUE_WIN32_BIT.
typedef struct PyroFgExports {
    void* sourceMemory;
    void* destinationMemory;
    void* syncSemaphore;
} PyroFgExports;

typedef struct PyroFgApi {
    // PYRO_FG_ABI_VERSION of the plugin, and sizeof(PyroFgApi) it was built with.
    uint32_t abiVersion;
    uint32_t structSize;

    // Human-readable plugin description, for logs.
    const char* (*describe)(void);

    // Create an instance on the physical device matching deviceId, which is
    // the Vulkan device name, "vvvv:dddd" (lowercase hexadecimal vendor and
    // device IDs) or a PCI bus ID. shaderDllPath names the shader DLL the
    // plugin loads its shaders from. Returns NULL on failure with a message
    // in error.
    PyroFgInstance* (*createInstance)(const char* deviceId,
                                      const wchar_t* shaderDllPath,
                                      int allowFp16,
                                      PyroFgLogFn log, void* logUser,
                                      char* error, size_t errorSize);
    void (*destroyInstance)(PyroFgInstance* instance);

    // Create a frame generation context and export its shared resources.
    // flowScale is in (0, 1]; lower is faster and less precise.
    PyroFgContext* (*createContext)(PyroFgInstance* instance,
                                    uint32_t width, uint32_t height,
                                    float flowScale, int performanceMode,
                                    PyroFgBitDepth depth,
                                    PyroFgColorSpace colorSpace,
                                    PyroFgTransfer transfer,
                                    PyroFgExports* exports,
                                    char* error, size_t errorSize);
    // Waits for outstanding generation before destroying the context.
    void (*destroyContext)(PyroFgContext* context);

    // Start generating `total` frames between the previous and the next
    // source frame. Let S be the last value of the sync semaphore, starting
    // at 0. Pyrolight signals S+1 once the next source frame has been
    // written; the plugin then signals S+2 when generated frame 1 is in the
    // destination image. For each further frame k (k >= 2), Pyrolight signals
    // the next value once it has finished reading frame k-1, and the plugin
    // signals the value after that when frame k is ready. After the last
    // frame has been read, the next source frame's signal implies that read.
    //
    // dispatch() blocks until the previous iteration has completed. Each
    // generated frame must be requested with acquire(); request frame 1
    // immediately and frame k only after the read of frame k-1 has been
    // submitted. Return nonzero on success.
    int (*dispatch)(PyroFgContext* context, uint32_t total, char* error, size_t errorSize);
    int (*acquire)(PyroFgContext* context, char* error, size_t errorSize);
} PyroFgApi;

typedef const PyroFgApi* (*PyroFgGetApiFn)(void);

#ifdef __cplusplus
}
#endif
