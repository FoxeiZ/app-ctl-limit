# Zygisk Throttler (`app-ctl-limit`)

A Magisk / KernelSU / APatch Zygisk module for per-application resource throttling, monotonic FPS pacing, in-process HUD overlay, GPU/device identity spoofing, resolution scaling, and OpenGL ES texture control on Android 12–15 (`arm64-v8a` / `armeabi-v7a`).

## Features

- **FPS Limiter**: Monotonic cadence-preserving frame pacer hooking EGL (`eglSwapBuffers`, `eglSwapBuffersWithDamage*`), Vulkan (`vkQueuePresentKHR`), and `Surface` presentation via ShadowHook (`SHADOWHOOK_MODE_UNIQUE`).
- **In-Process FPS HUD Overlay**: Zero-disk-footprint DecorView overlay loaded via `InMemoryDexClassLoader`, with customizable template (`%fps%`, `%frame_time%`, `%target_fps%`), alignment, colors, opacities, and pixel offsets.
- **CPU Core Affinity & Cgroup Quota**: Root companion daemon enforces Linux cgroup v2 (`cpu.max`) / v1 (`cpu.cfs_quota_us`) and `/dev/cpuset` pinning alongside in-process `sched_setaffinity`.
- **GPU & Device Spoofing**: Spoofs OpenGL ES (`glGetString`), Vulkan (`vkGetPhysicalDeviceProperties*`), and `ro.product.model` / `ro.product.manufacturer` with built-in presets (`adreno-750`, `mali-g715`, `apple-a16`, `adreno-660`).
- **Resolution Scaling**: Downscales render buffers and viewports (`auto`, `buffer`, `viewport` modes) with per-Activity touch coordinate remapping.
- **Texture Control**: Downscales uncompressed OpenGL ES textures (`downscale_factor`, `max_dimension`) and optionally converts to 16-bit (`RGBA4444` / `RGB565`).
- **Live `zctl` CLI**: Standalone `/system/bin/zctl` utility with atomic `config.json` updates, live cgroup/cpuset adjustments, and POSIX real-time signal (`SIGRTMIN + 5`) notifications to running apps.
- **Selective Hooking**: System UIDs (`< 10000`), `system_server`, and unconfigured packages immediately unload via `DLCLOSE_MODULE_LIBRARY`.

## Prerequisites

- [uv](https://docs.astral.sh/uv/) (Python 3.12+)
- Android SDK with `ANDROID_HOME` (or `ANDROID_SDK_ROOT`) set, including:
  - Android NDK matching `ndkVer` in `project-config.json`
  - Android SDK CMake + Ninja
  - Android SDK `platforms/` and `build-tools/` (`d8`) plus `javac` (JDK 8+)

## Temporary root / late-loaded KernelSU

### ShadowHook helper staging (persistent root and temporary root)

The module packages `libshadowhook_nothing.so` under `helper/` inside the module
directory rather than mounting it into `/system/lib*` or modifying
`/system/etc/public.libraries.txt`:

- the root companion stages `libshadowhook_nothing.so` into the target app's
  `code_cache` during specialization (and refreshes it when size or `mtime` changes);
- the app redirects ShadowHook's single `dlopen("libshadowhook_nothing.so")`
  to that copy (`-Wl,--wrap=dlopen`), so both persistent-root and temporary-root
  setups share the exact same path;
- `uninstall.sh` removes staged `code_cache/libshadowhook_nothing.so` files on
  module removal.

When KernelSU (or another LKM) is loaded **after** boot and `/system/bin` is
not mounted, invoke `zctl` using its module path:

```bash
adb shell su -c "/data/adb/modules/zygisk_throttler/system/bin/zctl list"
```

CPU quota additionally needs a kernel that exposes `cpu.cfs_quota_us`
(cgroup v1) or `cpu.max` (v2). Some MediaTek kernels ship `cpuctl` without CFS
bandwidth control; affinity still works there, quota cannot be enforced.

## Building & Packaging

Always invoke Python commands through `uv`:

```bash
# configure CMake and generate compile_commands.json
uv run python build.py config -a arm64-v8a

# compile Java overlays to in-memory DEX C++ headers
uv run python build.py dex

# build flashable module zip (debug or release)
uv run python build.py -t debug zip
uv run python build.py -t release zip

# build and flash directly to a connected device
uv run python build.py -t release flash --reboot

# lint and type-check build.py
uv run ruff check build.py tests/test_build.py
uv run pyright build.py

# run host Python unit tests
uv run python -m unittest discover -s tests -p "test_*.py" -v

# build and run host C++20 unit tests
cmake -S tests -B my_build/host_tests
cmake --build my_build/host_tests --config Release
ctest --test-dir my_build/host_tests -C Release --output-on-failure
```

Flashable archives are written to `release/`.

## Configuration & `zctl` CLI

Configuration is stored at `/data/adb/modules/zygisk_throttler/config.json` and preserved across module upgrades.

```bash
# inspect status and configured profiles
zctl status
zctl list
zctl get com.example.game

# configure FPS limit and HUD overlay (applies live to running apps)
zctl set fps com.example.game --fps 45
zctl set overlay com.example.game --enable --align top-right --template "%fps% FPS (%frame_time% ms)"

# configure CPU core pinning and CFS quota
zctl set cpu com.example.game --cores 0-3 --quota 70

# configure GPU spoofing, resolution scaling, and texture control
zctl set gpu com.example.game --preset adreno-750
zctl set res com.example.game --mode auto --scale 0.75
zctl set tex com.example.game --downscale 2 --max-size 1024 --16bit

# remove an app profile and live-unthrottle running processes
zctl remove com.example.game
```

## Architecture

- `native/app/`: Sandboxed in-app controllers (`AppManager`, `HookRegistry`, `JniUtils`, `FpsLimiterController`, `FpsOverlayController`, `AffinityController`, `GpuSpoofController`, `ResolutionController`, `TextureController`).
- `native/companion/`: UID 0 Zygisk companion daemon (`CompanionManager`, `CgroupSubsystem`, `CpusetSubsystem`).
- `native/cli/`: Standalone `zctl` command-line utility.
- `java/throttler/`: In-memory DEX UI helpers (`FpsOverlay.java`, `ResolutionHook.java`).
- `template/`: Magisk / KernelSU module template and installer scripts.
