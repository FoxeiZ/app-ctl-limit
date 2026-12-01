# On-Device Diagnostic Probe (`com.throttler.probe`)

Minimal self-contained Android test APK for deterministic on-device verification of Zygisk Throttler hooks without relying solely on commercial games.

## What It Tests

- `ProbeActivity` (`--es mode gles`, default):
  - Java `android.os.Build.MODEL` and `MANUFACTURER` (`PROBE_BUILD`)
  - Native `__system_property_get` and `__system_property_read_callback` (`PROBE_SYSPROP_GET`, `PROBE_SYSPROP_CB`)
  - Thread CPU affinity via `sched_getaffinity` (`PROBE_AFFINITY`)
  - `ANativeWindow_getWidth/Height` and `eglQuerySurface` (`PROBE_DIMS`)
  - OpenGL ES 3 `glGetString` direct and via `eglGetProcAddress` (`PROBE_GLES_DIRECT`, `PROBE_GLES_GPA`)
  - Texture upload via `glTexImage2D` (direct RGBA/RGB, `eglGetProcAddress`, and PBO) inspected with `glGetTexLevelParameteriv` (`PROBE_TEX_*`)
  - Vulkan `vkGetPhysicalDeviceProperties`, `vkGetPhysicalDeviceProperties2`, and `vkGetInstanceProcAddr` (`PROBE_VK_PROPS_*`)
- `ProbeActivity` (`--es mode vulkan`):
  - Creates a `VkSurfaceKHR` + swapchain and measures `vkQueuePresentKHR` frame rate (`PROBE_VK_PRESENT`).
- `ProbeActivity` (`--es mode pbo_bug`):
  - Exercises non-null PBO offset `(void*)64` upload under `GL_PIXEL_UNPACK_BUFFER` to verify PBO safety under spoofed `GL_VERSION`.
- `ProbeSubActivity` (`android:process=":sub"`):
  - Runs an EGL render loop in a `:sub` process to verify subprocess cache sync and `SIGRTMIN+5` live reload (`BUG-02`).

## Build & Install

```bash
uv run python build.py probe
uv run python build.py probe --install -s <device_serial>
```

Output is written to `output/probe/probe.apk` and is never packaged into module zips.
