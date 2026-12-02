# Project Guidelines & Architecture Reference: app-ctl-limit (Zygisk Throttler)

This document defines the strict development standards, architectural rules, technology specifications, and safety invariants for all agents and contributors working in this repository.

---

## 1. Tooling & Environment Constraints

- **Python Package Management (`uv`)**: Always invoke Python scripts and tools through `uv` (e.g., `uv run python build.py ...`, `uv run pyright build.py`, `uv run python -m unittest ...`). Never invoke `python` directly.
- **Never Use Auto-Fix to Verify Lint**: `pyproject.toml` sets `fix = true` under `[tool.ruff]`, so bare `uv run ruff check .` silently modifies files and prints `All checks passed!` even when errors exist. Verification MUST run `uv run ruff check --no-fix ...` and be judged by its exit code and error count; run `--fix` only as a separate, deliberate step.
- **Toolchain**: Built targeting Android 12 to 15 (API 26+) on `arm64-v8a` (plus `armeabi-v7a` for helper compatibility) using Android NDK `30.0.16248370` and CMake `4.1.2`.
- **C++ Standard**: Code must adhere strictly to modern C++20 (`-std=gnu++20` or `-std=c++20`) compiled with `-fno-exceptions -fno-rtti -fvisibility=hidden -fvisibility-inlines-hidden`, and ANSI C for third-party files.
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
app-ctl-limit/
├── .agents/
│   ├── rules/                           # Repository safety rules
│   └── skills/
│       └── zygisk-testing-verification/ # On-device testing, flashing, and presentation runbook
├── docs/                                # Separate Git repo (gitignored): workstream plans, investigations, corrections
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
    ├── sys_utils.hpp                    # Shared CLOCK_MONOTONIC, cpu_set_t, and sysfs I/O helpers
    ├── ipc_io.hpp                       # Shared EINTR-safe socket read/write helpers
    ├── subsystem.hpp                    # IAppSubsystem and IRootSubsystem interfaces
    ├── config.hpp / config.cpp          # ConfigManager (cJSON parsing, stat cache, atomic save)
    ├── main.cpp                         # Zygisk module registration and companion entrypoint
    ├── app/                             # In-app controllers
    │   ├── app_manager.hpp / .cpp       # In-app subsystem lifecycle & IPC coordinator
    │   ├── hook_registry.hpp / .cpp     # Centralized ShadowHook UNIQUE registry & Vulkan proc dispatcher
    │   ├── dlopen_wrap.c                # Linker -Wl,--wrap=dlopen redirect for temp-root ShadowHook helper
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
    │   ├── helper_staging.hpp / .cpp    # Temp-root ShadowHook helper lookup, refresh & atomic staging
    │   ├── cgroup_subsystem.hpp / .cpp  # Cgroup v2 (cpu.max) and v1 fallback manager
    │   └── cpuset_subsystem.hpp / .cpp  # Cpuset (/dev/cpuset) manager
    ├── cli/                             # Standalone command-line utility
    │   ├── command.hpp / command.cpp    # POSIX command tree and argument parser
    │   ├── cli_helpers.hpp              # Shared package & process helper utilities for zctl
    │   ├── live_sync.hpp / .cpp         # Per-app cache sync and SIGRTMIN + 5 signal dispatch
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

### C++20, Java/JNI & Hook Standards (Primary)
- **Formatting & Structure**: Follow `.clang-format` (`WebKit` base, 4-space indent, no tabs, attached braces, right-aligned pointers `T *p`). Break large routines into small, single-responsibility functions with shallow nesting and early returns.
- **No Exceptions or RTTI**: Native targets compile with `-fno-exceptions -fno-rtti -fvisibility=hidden -fvisibility-inlines-hidden`. Never use `throw`, `try`/`catch`, `dynamic_cast`, or `typeid`; report errors via explicit return values, `errno`, or status enums.
- **No Non-Trivial `thread_local` Destructors**: Never declare `thread_local` variables with non-trivial destructors (such as `std::vector` or `std::string`) inside `libzygisk_throttler.so`. Clang emits `__cxa_thread_atexit`, which calls Bionic linker `increment_dso_handle_reference_counter` and aborts (`SIGABRT: Couldn't find soinfo by dso_handle`) on temp-root `/memfd:zygisk-module (deleted)` processes where the module `soinfo` is hidden from the linker list. Use trivially-destructible `thread_local` POD/raw pointers with `pthread_key_create` cleanup or stack-local buffers, and verify zero `__cxa_thread_atexit*` imports via `uv run python build.py -t release check-elf`.
- **Subsystem & Hook Boundaries**:
  - Implement `IAppSubsystem` (`init`, `post_specialize`, `shutdown`) for in-app features and `IRootSubsystem` (`init`, `apply_to_process`) for companion features.
  - Route inline/deferred hooks through `HookRegistry` (`RTLD_NOLOAD` first, deferred fallback second, `SHADOWHOOK_MODE_UNIQUE` without `SHADOWHOOK_STACK_SCOPE()`). Guard reentrant graphics paths with `PresentationScope` and `is_hooked_symbol_address`.
  - Keep `libEGL.so` and `libvulkan.so` out of `DT_NEEDED`; preserve 16 KB page alignment (`-Wl,-z,max-page-size=16384`) on helper targets like `shadowhook_nothing`.
- **Java & JNI Discipline**:
  - Keep `java/throttler/*.java` lightweight with zero disk footprint at runtime; regenerate `*_dex.hpp` headers via `uv run python build.py dex` whenever Java sources change.
  - Wrap JNI scopes in `JniLocalFrame`, obtain `JNIEnv *` via `jni_utils::get_jni_env()`, and check/clear pending Java exceptions via `jni_utils::clear_if_exception()` after every JNI lookup or invocation. Keep Java method declarations and JNI signatures strictly synchronized.

### Python Tooling Standards (Loose - `build.py` & `tests/`)
- Python is used only for build automation and host tests (`build.py`, `tests/test_build.py`). Follow `pyproject.toml` Ruff formatting (`line-length = 120`) and strict Pyright checks on `build.py` without over-engineering helper scripts.

### Commenting & Logging
- **No Emojis**: Do not use emojis anywhere in generated code, docstrings, comments, commit messages, or log output.
- **Commenting Guidelines**:
  - Keep comments minimal and concise. Only comment complex logic or non-obvious design choices.
  - One-line comments must start with a lowercase letter (e.g., `// calculate frame delta`), unless starting with a capitalized symbol or identifier.
- **Logging Standards**:
  - Use `__android_log_print` with log tags prefixed with `ZygiskThrottler` (e.g., `ZygiskThrottler`, `ZygiskThrottlerCompanion`, `ZygiskThrottlerCgroup`, `ZygiskThrottlerLimiter`, `ZygiskThrottlerOverlay`, `ZygiskThrottlerHooks`).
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
- Multi-ABI Helper Libraries: When packaging `libshadowhook_nothing.so`, both 64-bit (`arm64-v8a`) and 32-bit (`armeabi-v7a`) variants are built and placed under `$MODPATH/helper/lib64/` and `$MODPATH/helper/lib/` inside the module directory (without bind-mounting `/system/lib*` or modifying `/system/etc/public.libraries.txt`). The root companion atomically stages the matching ABI copy into each configured app's `code_cache/libshadowhook_nothing.so`, `HookRegistry` redirects ShadowHook's `dlopen` via `-Wl,--wrap=dlopen`, and `uninstall.sh` removes staged `code_cache` copies on module uninstall.

---

## 10. Script, Build & Verification Guidelines (Agent Operational Rules)

- **Strict Prohibition on Script-Based File Reading or Editing**:
  - Do not use Python or any script to read, open, inspect, search, or edit files.
  - Always use built-in file tools (`read_file`, `edit_file`, `write_file`) for reading and editing, and standard CLI tools (`Select-String`, `rg`, `grep`) for searching.
  - Permitted `uv` Python scripting exceptions are strictly restricted to commands requiring complex shell escaping or tasks strictly requiring a Python library.
- **Verification Is Not a Fix Step**: Never combine lint verification and auto-fix mutation. Use `uv run ruff check --no-fix build.py tests/test_build.py` to verify, and report the verbatim final lines and exit code.
- **Run Verification Commands Separately**: Do not chain lint (`ruff --no-fix`), type check (`pyright`), Python unit tests (`unittest`), host C++ tests (`ctest`), and NDK build (`build.py`) with `;` or `&&` and inspect only the last output. Each command's exit code must be visible on its own.
- **Restore Scratch Edits From a Backup File, Never `git checkout -- <file>`**: When temporarily breaking code to verify a test guards a defect, copy the original bytes to `<file>.revert_tmp`, apply the break, run the test, then restore from the backup and delete `<file>.revert_tmp`. `git checkout --` discards all uncommitted work in that file permanently.
- **Never `git stash` to Obtain a Baseline**: It moves the entire working tree, including work in progress, and depends on remembering to pop it. Measure baselines from tool output or a temporary copy instead.
- **Prove a New Test Actually Guards the Fix**: After fixing a bug, reintroduce the defect (in host C++ tests under `tests/test_core.cpp`, Python tests under `tests/test_build.py`, or device checks) and confirm the new test fails. A test that passes identically before and after the fix proves nothing and must be reported as such rather than counted as coverage.
- **Static Binary, Hook-Symbol & On-Device Probe Verification Gates**:
  - Run `uv run python build.py -t release check-elf` (also executed during `build.py zip`) to assert `libzygisk_throttler.so` `DT_NEEDED` is restricted to `{liblog.so, libdl.so, libm.so, libc.so}`, zero undefined `__cxa_thread_atexit*` imports exist, and `libshadowhook_nothing.so` preserves 16 KB `LOAD` alignment (`0x4000`) across all packaged ABIs.
  - When pulled device libraries exist under `test_dumps/libs/`, run `uv run python build.py check-hooks` to verify every hooked/dlsym-resolved symbol exists in its target `.so` across pulled Android ROM/ABI snapshots (skips cleanly if `test_dumps/libs/` is absent).
  - Use `uv run python build.py probe [--install] [-s <device>]` to build and install the reusable diagnostic harness in `tests/probe_apk/` (`com.throttler.probe`, kept outside `template/` and excluded from module zips) for deterministic on-device verification of GLES, Vulkan, sysprops, JNI `Build`, texture downscaling/16-bit/PBO, affinity, and `:sub` subprocess live sync.
- **Tiered Verification & Walkthrough Standard**:
  - **Host-only changes** (`build.py`, `tests/`, docs): static gates (`ruff check --no-fix`, `pyright`, `unittest`, `check-elf` / `check-hooks` as applicable) are sufficient.
  - **Companion / CLI changes** (`native/companion/`, `native/cli/`): run static gates plus a targeted inline on-device `zctl` / cgroup / live-sync smoke check.
  - **In-app hooks, graphics, resolution, or Java DEX changes** (`native/app/`, `java/throttler/`): follow `.agents/skills/zygisk-testing-verification/SKILL.md` to run the dual-device verification matrix (`M2101K6G` Adreno + `2409BRN2CA` Mali, `SELinux Enforcing`) with HWC/BLAST checks and record results in `walkthrough.md`. Run quick single-check smoke tests inline, and delegate multi-device, screenshot-heavy, or percentile-profiling runs to a `self` subagent so raw logs and image tokens stay out of the main conversation context.

---

## 11. Evidence & Verification Standards (Anti-Hallucination)

- **Tool Calls Are the Only Evidence**: Any claim about repository files, binary symbols, device state, or test results is valid only if a tool call in the current session produced it. Recalled, summarized, or previously generated text is not evidence.
- **Never Trust Compacted Summaries as Fact**: After context compaction or when resuming from checkpoint/notes files, re-read every file you intend to modify or cite. Summaries preserve intent and lose exact symbol names, paths, and identifiers.
- **Markdown Links Are Not Verification**: Writing `[file](file:///...)` proves nothing and never raises an error. Only `read_file`, `rg`, `Select-String`, or a shell existence check (`Test-Path`) counts.
- **Existence Proof Before Planning**: Before writing any plan, task list, or checklist that names a file, verify it exists and record the result (e.g., `Test-Path <path>`). If an expected file is absent, stop and report the discrepancy instead of inventing a replacement path.
- **Cite Symbol Names From Source**: C++ class/method names, JNI method signatures, hook targets, `zctl` flags, and config keys MUST be copied from files read in the current session. Never reconstruct them from memory.
- **Do Not Code Against Unverified Structs, Offsets, or Signatures**: Never reference a struct field, `soinfo`/Bionic offset, JNI signature, or sysfs path unless it was observed directly in source, headers, or inspected binary/device output.
- **`[x]` Means Verified, Not Decided**: A checklist or plan item may only be marked complete with an attached verification command and its verbatim output. "I implemented it" is not completion; "here is the passing command" is.
- **Report Exit Codes**: For every verification command (`ruff --no-fix`, `pyright`, `unittest`, `ctest`, `build.py`, `adb` / `zctl` checks), report the exit code or verbatim summary line. `All checks passed!`, `0 errors`, and `SUCCESS` only count when the command could actually fail.
- **Distinguish Absent From Removed**: Before claiming code or a hook was deleted versus never existed, check history with `git log -- <path>` and `git log -S <symbol> -- <path>`, and state which applies.
- **Surface Contradictions Instead of Resolving Them Silently**: If a plan, guideline, or doc conflicts with the code (for example, `AGENTS.md` vs. `.agents/rules/` vs. `native/`), stop and report the conflict rather than silently picking one side.
- **Sanitize Device Logs & Dumps in Artifacts**: Never commit or paste raw device serials, private user/account data, or pulled device binaries into repo docs, tests, or commit messages. Describe crash/hook shapes with synthetic fixtures (`test_core.cpp`, `test_build.py`), and keep any temporary device pulls strictly inside `test_dumps/`.

---

## 12. Documentation Workflow (`docs`)

`docs/` is a **separate Git repository**, listed in `.gitignore`. It never enters `app-ctl-limit` application history, so add, commit, diff, and inspect docs exclusively with `git -C docs ...`, never with a parent-repo `git add`.

- **One Folder Per Workstream**: Never scatter planning files into `docs/` root. The root holds only `README.md` (the index).
- **Fixed Workstream Shape**: `<workstream>/plan.md`, `<workstream>/investigations/`, `<workstream>/corrections/`. A workstream's status lives in its `plan.md` and nowhere else.
- **Adding a Workstream**: Create the folder with `plan.md`, `investigations/`, and `corrections/` (even if initially empty) and list it in `docs/README.md`.
- **Keep the Index Updated**: Update `docs/README.md` whenever you add a workstream or move a file; an unindexed doc will not be found.
- **Preserve Docs History**: Rename or move docs files with `git -C docs mv`, never a plain filesystem move.
- **Append-Only Investigations**: Once an investigation note is written, do not rewrite history inside it. New findings get a new file; mistakes get an entry under `corrections/`.
- **Descriptive Doc Commits**: Every `git -C docs commit` message must state what changed and why, especially when a status flips.

### Traceback Procedure (When Something Goes Wrong)

When a claim turns out false, a fix regresses, or a plan drifts from the code, execute all of the following in order:

1. **Establish the timeline before changing anything**: Check file timestamps and `git -C docs log`, and determine whether the error exists in `HEAD`, in the working tree, or only in a summary artifact.
2. **Classify the error**: Distinguish *drifted* (was true, later edits or renames made it false) from *fabricated* (never true), using `git log -- <path>` and `git log -S <symbol> -- <path>`.
3. **Record the evidence, not just the conclusion**: Paste the verification command and its verbatim output, including exit codes (`Test-Path` for paths, `rg`/`Select-String` for symbols, `readelf`/`logcat` for binary/device claims).
4. **Write `corrections/<YYYY-MM-DD>-<slug>.md`** in the owning workstream covering symptom, trace, root cause, corrective action taken, and what remains open.
5. **Fix the status row in `plan.md`** in the same `git -C docs commit` as the correction entry so the plan and postmortem never disagree.
6. **Add a prevention step** to the correction entry if the failure could recur; promote general lessons into Section 11 of this file.
7. **Commit with an ID-referenced message** (e.g., `docs(plan): correct HOOK-02 status after false verification claim`).

Never resolve a contradiction by quietly editing one side. If the code and the plan disagree, report it and record which one changed.

### Session Notes and Agent Brain Are Not Evidence

`checkpoint_NN_*.md` and `compaction_notes.md` are **per-conversation resume state**, not project documentation. Keep them in the agent brain; do not copy them into `docs/`.

- They are rewritten across milestones and cannot serve as shared history.
- They are never a citation: a checkpoint may claim a hook or subsystem is complete, but only a tool call or command run in the current session proves it.
- Promote durable findings (verified root causes, architectural decisions with rationale, corrections) into the owning `docs/<workstream>/` folder with a `git -C docs commit`.

---

## 13. Inquiry vs. Implementation Guardrail (RE-Safe Diagnostic Mode)

- **No Unapproved Production Modifications**:
  - When the user asks an exploratory question, requests an explanation ("how does X work?", "why does Y happen?"), or asks to inspect/review/investigate a bug or binary behavior, the agent MUST NOT edit, write, or delete tracked production files (`native/`, `java/`, `template/`, `tests/`, `build.py`, or configs) unless the user explicitly instructs implementation.
- **Permitted RE & Diagnostic Inspection**:
  - Read-only reverse-engineering, binary inspection, and device-diagnostic commands are explicitly permitted during investigation: `llvm-objdump`, `readelf`, `nm`, `strings`, `adb shell` / `logcat` / tombstone inspection, inspecting artifacts inside `test_dumps/`, and disposable host/scratch probes outside tracked production files when needed to verify native ABI, symbol, or hook behavior.
- **Explicit Hard Stop After Diagnostics**:
  - After investigating, report the diagnosed facts and root cause with verbatim source, binary, or log evidence, present 1 to 3 architectural options with explicit trade-offs, and **stop calling tools** to await the user's confirmation before applying changes to production code.
