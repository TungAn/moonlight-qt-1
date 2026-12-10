# Frame generation

Pyrolight on Windows can show generated frames between the streamed ones in
the libplacebo Vulkan renderer. Pyrolight contains no frame generation
algorithm: an optional plugin, `pyrolight-lsfg.dll`, provides it through the
small C interface in
[`pyrolight_framegen.h`](../app/streaming/video/ffmpeg-renderers/framegen/pyrolight_framegen.h)
(MIT). Without the plugin the setting has no effect and streams render
normally.

## Requirements

| Item | Requirement |
| --- | --- |
| Platform | Windows x64 |
| Plugin | `pyrolight-lsfg.dll` next to `Pyrolight.exe`, or its path in `PYROLIGHT_FRAMEGEN_PLUGIN` |
| Shaders | `lsfg-vk.dll` from an installed Lossless Scaling (found through Steam's library folders), next to `Pyrolight.exe`, or its path in `PYROLIGHT_LSFG_DLL` |
| Decoding | Vulkan Video decoding on the rendering GPU; with frame generation on, the Vulkan hwaccel is tried before D3D11VA |
| Display | Refresh rate at least the stream frame rate times the multiplier, V-Sync on; frame pacing, fixed-refresh pacing and VRR off |

The plugin is built separately from lsfg-vk, which is licensed for
non-commercial use only and is not part of this repository or its releases.
Each user supplies their own plugin build and their own Lossless Scaling copy.

## Settings

| Setting | Values | Effect |
| --- | --- | --- |
| Frame generation | Off, 2x, 3x, 4x | Presented frames per streamed frame |
| Flow | 100%, 75%, 50%, 25% | Motion estimation resolution; lower costs less GPU time |
| Performance mode | On, off | Lighter generation model |

The settings belong to the streaming profile. They are read when the renderer
is created, so they apply from the next stream.

The performance overlay (Ctrl+Alt+Shift+S) shows a
`Frame generation Nx` line with the presented and generated frame rates and a
timing line: the render thread time spent generating (including waiting for
the previous generation to finish on the GPU) and its total time per source
frame, which must stay below the source frame interval. When frame
generation is unavailable or stopped, the line says so. When a renderer
closes, the log records the frame counts and average times.

## Design

`PlVkFrameGenerator` (`plvkframegen.*`) runs on the renderer thread:

1. The plugin creates its own Vulkan device on the renderer's GPU (matched by
   PCI vendor and device ID) and, per stream size, exports a two-layer source
   image, a destination image and a timeline semaphore as opaque Win32
   handles. The renderer imports them into its libplacebo device, which
   enables `VK_KHR_external_memory_win32` and
   `VK_KHR_external_semaphore_win32` when frame generation is requested.
2. Each decoded frame is rendered without overlays into an RGB texture
   (8-bit sRGB for SDR, 10-bit PQ BT.2020 for HDR10) and copied into the source
   layer for this frame. The plugin then generates the frames between the
   previous and the current source frame, and each one is copied out into a
   renderer texture.
3. The generated frames and then the source frame are drawn with overlays and
   presented. With V-Sync (a FIFO present mode) they are presented back to
   back and the swapchain shows one per refresh, as the lsfg-vk Vulkan layer
   does; other present modes spread them evenly over the measured source frame
   interval on the CPU.

Copies run on libplacebo's graphics queue under its queue lock and
synchronize with libplacebo through `pl_vulkan_hold_ex()` and
`pl_vulkan_release_ex()`. Because the queue is borrowed with
`vkGetDeviceQueue()`, frame generation keeps externally synchronized queues,
as PyroWave does.

The plugin instance (shader modules and pipelines) is created once per
process and reused by later renderers on the same GPU; a context is created
per renderer and stream size.

Interpolation needs the next real frame, so the source frame is shown
(N-1)/N of a stream frame later than without frame generation.

## Failure handling

Frame generation never blocks a stream. A missing plugin or shader DLL, a
device without the external-handle extensions, VRR presentation, fixed-refresh
pacing or a plugin error is logged and the stream renders without it. An error
during a stream signals the shared semaphore past every pending wait, destroys
the context and disables frame generation until the renderer is recreated.

## Validation

- Build the Windows target and check that a stream with frame generation off
  behaves as before.
- With the plugin installed, check the log for `Frame generation enabled` and
  `Frame generation context`, check that the overlay's presented rate is the
  stream rate times the multiplier, then compare a 60 FPS stream at 2x on a 120 Hz or
  faster display with frame generation off.
- Toggle HDR and resize the window during a stream; the context is recreated
  for the new size or format.
- Remove the plugin or `lsfg-vk.dll`; the stream must start normally with a
  warning in the log.
