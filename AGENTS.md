# Project Guidelines & Architecture Reference: app-ctl-limit (Zygisk Throttler)

This document defines the strict development standards, architectural rules, technology specifications, and safety invariants for all agents and contributors working in this repository.

---

## 1. Tooling & Environment Constraints

- **Python Package Management**: Always invoke Python scripts and tools using `uv` (e.g. `uv run python build.py ...`). Do not invoke `python` directly.
- **Toolchain**: Built targeting Android 12 to 15 (API 26+) on `arm64-v8a` using Android NDK `30.0.16248370` and CMake `4.1.2`.
- **C++ Standard**: Code must adhere strictly to modern C++20 (`-std=gnu++20` or `-std=c++20`) and ANSI C for third-party files.
- **SELinux Constraint**: SELinux must remain `Enforcing` at all times during testing. Never set SELinux to permissive (`setenforce 0`).

---

## 2. Architecture & Subsystem Boundaries

The codebase strictly decouples in-app hooks, root daemon actions, and CLI commands:

- **In-App Context (`native/app/`)**:
  - Runs in the sandboxed target application process after Zygote fork (`untrusted_app` SELinux domain).
  - Must not attempt to directly write to root sysfs cgroup files (SELinux domain blocks this).
  - All in-app features must implement the `IAppSubsystem` interface (`init`, `post_specialize`, `shutdown`).
  - Graphics presentation hooks must use ShadowHook for deferred and inline interception.
  - If a package is not configured for throttling, the module MUST call `api->setOption(zygisk::Option::DLCLOSE_MODULE_LIBRARY)` during `preAppSpecialize` to completely unload itself.
  - In-process overlay HUD is loaded via `dalvik.system.InMemoryDexClassLoader` with 0 disk footprint.

- **Root Companion Context (`native/companion/`)**:
  - Runs as UID 0 in the root mount namespace.
  - Receives IPC requests from target processes via the Zygisk companion socket (`connectCompanion()`).
  - Handles privileged operations: creating cgroups, writing `cpu.max` / `cpu.cfs_quota_us`, setting `/dev/cpuset`, and reading `/data/adb/modules/zygisk_throttler/config.json`.
  - All root-level features must implement the `IRootSubsystem` interface (`init`, `apply_to_process`).

- **CLI Control Context (`native/cli/`)**:
  - Compiles into the standalone `zctl` binary placed in `/system/bin/zctl`.
  - Modifies `config.json` atomically (`write to temp file` -> `fsync` -> `rename`).
  - Applies live cgroup and cpuset adjustments directly to running processes matching the package name.
  - Notifies active in-app hooks via POSIX Real-Time signal (`SIGRTMIN + 5`).

---

## 3. Directory & File Structure

```text
e:/dev/projects/app-ctl-limit/
├── .agents/
│   └── skills/
│       └── zygisk-testing-verification/ # On-device testing, flashing, and presentation runbook
├── build.py                             # Python build automation and packaging tool (always run via uv)
├── project-config.json                  # NDK version and platform target configuration
├── java/                                # Java source for in-process UI components
│   └── throttler/
│       ├── FpsOverlay.java              # DecorView HUD implementation
│       └── ResolutionHook.java          # SurfaceView/TextureView & touch scaling helper
├── scripts/
│   └── install_module.sh                # Root installation helper (Magisk / KernelSU / APatch)
├── template/                            # Magisk/KernelSU flashable module template
│   ├── config.json                      # Default modular configuration template
│   ├── customize.sh                     # Module installer script
│   ├── module.prop                      # Module metadata
│   ├── post-fs-data.sh                  # Boot script for post-fs-data phase
│   ├── service.sh                       # Late boot service script
│   ├── sepolicy.rule                    # Custom SELinux policy rules
│   ├── uninstall.sh                     # Cleanup script on module uninstall
│   └── verify.sh                        # Installer integrity verification
└── native/                              # Native C/C++ source code
    ├── CMakeLists.txt                   # CMake build configuration
    ├── zygisk.hpp                       # Zygisk API header (v4)
    ├── types.hpp                        # Core structs, IPC headers, subsystem configs
    ├── ipc_io.hpp                       # Shared EINTR-safe socket read/write helpers
    ├── subsystem.hpp                    # IAppSubsystem and IRootSubsystem interfaces
    ├── config.hpp / config.cpp          # ConfigManager (cJSON parsing, stat cache, atomic save)
    ├── main.cpp                         # Zygisk module registration and companion entrypoint
    ├── app/                             # In-app controllers
    │   ├── app_manager.hpp / .cpp       # In-app subsystem lifecycle & IPC coordinator
    │   ├── hook_registry.hpp / .cpp     # Centralized ShadowHook UNIQUE registry & Vulkan proc dispatcher
    │   ├── jni_utils.hpp / .cpp         # Shared JNI thread auto-detach, local frame, and DEX helpers
    │   ├── affinity_controller.hpp / .cpp # sched_setaffinity CPU core pinning
    │   ├── fps_limiter_controller.hpp / .cpp # Monotonic clock frame pacing & signal handler
    │   ├── fps_overlay_controller.hpp / .cpp # In-memory DEX HUD loader and JNI bridge
    │   ├── fps_overlay_dex.hpp          # Bytecode header generated from FpsOverlay.java
    │   ├── gpu_spoof_controller.hpp / .cpp # OpenGL ES, Vulkan, and property spoofing hooks
    │   ├── resolution_controller.hpp / .cpp # Buffer/viewport resolution scaling controller
    │   ├── resolution_hook_dex.hpp      # Bytecode header generated from ResolutionHook.java
    │   ├── texture_controller.hpp / .cpp # OpenGL ES texture downscaling and 16-bit conversion
    │   ├── hidden_api.hpp / .cpp        # ART hidden API exemptions via meta-reflection
    │   ├── template_formatter.hpp / .cpp # HUD string template substitution engine
    │   └── graphics_hooks.hpp / .cpp    # ShadowHook interception of EGL, Vulkan & Surface presentation
    ├── companion/                       # Root companion controllers (run as UID 0)
    │   ├── companion_manager.hpp / .cpp # Root daemon socket server and IPC dispatcher
    │   ├── cgroup_subsystem.hpp / .cpp  # Cgroup v2 (cpu.max) and v1 fallback manager
    │   └── cpuset_subsystem.hpp / .cpp  # Cpuset (/dev/cpuset) manager
    ├── cli/                             # Standalone command-line utility
    │   ├── command.hpp / command.cpp    # POSIX command tree and argument parser
    │   └── main.cpp                     # zctl command definitions and live dispatch
    └── thirdparty/                      # Official Git submodules
        ├── cJSON/                       # DaveGamble/cJSON submodule
        └── shadowhook/                  # bytedance/android-inline-hook submodule
```

---

## 4. Technologies & Dependencies

| Component | Upstream / Specification | Integration Method | Purpose |
| :--- | :--- | :--- | :--- |
| **Zygisk Framework** | Zygisk API v2 (API version 4) | Inlined header (`native/zygisk.hpp`) | Process specialization interception in Zygote and Root Companion IPC |
| **ShadowHook** | [bytedance/android-inline-hook](https://github.com/bytedance/android-inline-hook) | Git submodule (`native/thirdparty/shadowhook`) | AArch64 inline hooking with trampolines and deferred `dlopen` resolution |
| **cJSON** | [DaveGamble/cJSON](https://github.com/DaveGamble/cJSON) | Git submodule (`native/thirdparty/cJSON`) | High-speed ANSI C JSON parsing and atomic file serialization |
| **Linux Cgroups** | Cgroup v2 (`/sys/fs/cgroup`) & v1 (`/dev/cpuctl`) | Native sysfs writes via companion daemon | Hard CPU CFS quota and bandwidth limits |
| **Linux Cpusets** | `/dev/cpuset/zygisk_throttler/<pkg>` | Native sysfs writes via companion daemon | Kernel-level CPU core pinning |
| **Graphics APIs** | Khronos EGL (`libEGL.so`) & Vulkan (`libvulkan.so`) | NDK headers only (runtime-hooked via ShadowHook; not linked in `DT_NEEDED`) | Intercepting `eglSwapBuffers` and `vkQueuePresentKHR` without eagerly loading vendor drivers |
| **ShadowHook Helper** | `libshadowhook_nothing.so` | Native CMake target from submodule source | Dynamically probes Bionic linker `soinfo` offsets without hardcoding |

### Dependency Management & Linkage Rules
- **Official Git Submodules**: All external libraries must remain tracked via Git submodules under `native/thirdparty/`. Do not vendor unmanaged copies.
- **Static Linking**: Third-party libraries (`shadowhook_static`, `cjson_static`) must be compiled as static archives and linked directly into `libzygisk_throttler.so` and `zctl`. Output binaries must remain standalone with no external `.so` dependencies beyond core Android platform libraries (`liblog`, `libdl`, `libm`, `libc`); never link `libEGL.so` or `libvulkan.so` directly into `libzygisk_throttler.so`.

---

## 5. Configuration & Persistence

- **Path**: `/data/adb/modules/zygisk_throttler/config.json`.
- **Integrity**: On module updates or reinstallation via `customize.sh`, any existing `config.json` must be preserved. A new default template is only installed if the file is absent.
- **Hot Reloading**: The root companion checks `stat.st_mtime` to reload config changes immediately without requiring a system reboot.
- **Per-App Cache**: CLI writes runtime parameters to `/data/data/<pkg>/cache/throttler_overlay.json` before signaling the app process.

---

## 6. Graphics Hooking & Frame Pacing Engine

### ShadowHook Hooking Mode (UNIQUE vs SHARED)
- **Problem with SHARED Mode**: In `SHADOWHOOK_MODE_SHARED`, ShadowHook records recursive calls via thread-local stack frames. If `SHADOWHOOK_STACK_SCOPE()` or `SHADOWHOOK_POP_STACK()` is omitted in proxy functions, the stack frame is never popped. Subsequent calls on the same thread are treated as reentrant recursion and routed directly to the original symbol, bypassing the limiter after the first frame.
- **Problem with UNIQUE Mode + Stack Scope**: In `SHADOWHOOK_MODE_UNIQUE`, ShadowHook operates stackless. Calling `SHADOWHOOK_STACK_SCOPE()` in unique mode results in a `SIGSEGV` crash in `sh_hub_pop_stack` because the TLS stack pointer is `NULL`.
- **Architectural Solution**: Initialize ShadowHook in `SHADOWHOOK_MODE_UNIQUE` and completely omit `SHADOWHOOK_STACK_SCOPE()` from all hook proxies. This provides stackless, direct branch detours with zero recursion overhead.

### Multi-Tier Presentation Interception & UI Thread Filtering
1. **Primary Graphics Stream**: When EGL (`eglSwapBuffers`) or Vulkan (`vkQueuePresentKHR`) calls are detected, all Android UI `Surface_queueBuffer` and `ANativeWindow_queueBuffer` calls are skipped for frame pacing and FPS measurement to prevent nested pacing.
2. **Main Thread Redraw Isolation**: Calls where `getpid() == gettid()` are filtered out so that in-process DecorView TextView updates do not contaminate game frame measurements.
3. **Reentrancy Filter (`PresentationScope`)**: An RAII thread-local guard (`static thread_local bool t_in_presentation`) ensures that only the outermost presentation call invokes `pace_frame()`.

### Monotonic Frame Pacing & Cadence Preservation
- Guarded by `std::mutex mutex_` across engine render threads.
- **Quantized Cadence Algorithm**:
  - `target_ns = last_presentation_ns_ + frame_interval_ns_`
  - If `now_ns > target_ns + frame_interval_ns_` (genuine stall): reset baseline `last_presentation_ns_ = now_ns`.
  - If `now_ns < target_ns`: sleep until `target_ns` via `clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, ...)` and set `last_presentation_ns_ = target_ns`.
  - Else (minor jitter): do not sleep, preserve cadence `last_presentation_ns_ = target_ns` so subsequent frames catch up to the quantized timeline.

---

## 7. Live On-The-Fly Updates Architecture

- **POSIX Real-Time Signal IPC (`sigqueue`)**:
  - **Signal**: `SIGRTMIN + 5` (signal 46 on Android Bionic).
  - **Sender (`zctl`)**: Executes `sigqueue(pid, get_fps_signal(), val)`.
  - **Receiver (In-App)**: Signal handler writes to lock-free `std::atomic<bool> s_config_dirty` without allocations (100% async-signal-safe).
  - **Application**: Render thread detects the dirty flag on next frame, reloads cache file, updates pacing interval, and posts configuration updates to the DecorView overlay.

---

## 8. Coding & Logging Standards

- **No Emojis**: Do not use emojis anywhere in generated code, comments, commit messages, or log output.
- **Commenting Guidelines**:
  - Keep comments minimal and concise. Only comment complex logic or non-obvious design choices.
  - One-line comments must start with a lowercase letter (e.g. `// calculate frame delta`), unless starting with a capitalized symbol or identifier.
- **Function Structure**: Functions must have a single, well-defined responsibility. Break large routines into smaller, focused helpers.
- **Logging Standards**:
  - Use `__android_log_print` with log tags prefixed with `ZygiskThrottler` (e.g. `ZygiskThrottler`, `ZygiskThrottlerCompanion`, `ZygiskThrottlerCgroup`, `ZygiskThrottlerLimiter`, `ZygiskThrottlerOverlay`, `ZygiskThrottlerHooks`).
  - Log levels:
    - `INFO`: Start and completion of major operations.
    - `DEBUG`: Intermediate calculation steps, core masks, timing intervals.
    - `WARN` / `ERROR`: Failures, missing files, or fallback activations.

---

## 9. Device File Isolation & Hooking Safety Rules

### Rule 1: No Pulled Device Files in Module Builds
- Never pull files or libraries from an active Android device to bundle inside the module package, template directory, or native codebase.
- Device pulls are permitted exclusively for temporary offline testing and diagnosis, and must be stored only in `test_dumps/`.
- The `test_dumps/` directory is strictly ignored by Git and rejected by `build.py` packaging assertions.
- Never package pulled system libraries (`libEGL.so`, `libvulkan.so`, framework jars, or vendor drivers) into the module zip.

### Rule 2: Strict Selective Hooking (Bootloop Prevention)
- Universal hooking is strictly prohibited. Never hook all processes or install hooks before verifying that a process is an explicitly configured target.
- System and isolated UIDs (`uid % 100000 < 10000` or `> 19999`) must be rejected immediately in `preAppSpecialize` by setting `api->setOption(zygisk::Option::DLCLOSE_MODULE_LIBRARY)` and returning.
- System Server (`preServerSpecialize`) must always unload via `api->setOption(zygisk::Option::DLCLOSE_MODULE_LIBRARY)`.
- The module must query the companion daemon for each app; if the package is not explicitly present in `config.json` with active throttling, it must immediately call `DLCLOSE_MODULE_LIBRARY` and exit.
- Defaults in `config.json` provide fallback settings for configured apps only; they must never act as a wildcard for unlisted applications.
- Graphics presentation hooks must only be installed in `postAppSpecialize` if `fps_limit.enabled`, `overlay.enabled`, or `resolution.enabled` is explicitly `true` for that target app. Likewise, `gpu_spoof`, `resolution`, and `texture` controllers must only install their hooks when their respective subsystem is explicitly enabled.
- Never call `DLCLOSE_MODULE_LIBRARY` after hooks have been placed in memory, as this will trigger SIGSEGV and device bootloops.
- Multi-ABI Helper Libraries: When installing `libshadowhook_nothing.so`, both 64-bit (`arm64-v8a`) and 32-bit (`armeabi-v7a`) variants must be built and placed into `/system/lib64/` and `/system/lib/`, with `public.libraries.txt` updated.
