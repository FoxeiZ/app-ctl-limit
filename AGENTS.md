# Project Guidelines: app-ctl-limit (Zygisk Throttler)

This document defines the strict development standards, architectural invariants, safety rules, and verification requirements for all agents working in this repository. For deep dives on subsystem design, dependencies, ShadowHook `UNIQUE` mode, frame pacing, and `SIGRTMIN + 5` IPC, load the `zygisk-architecture` skill.

---

## 1. Tooling & Environment Constraints

- **Python Package Management (`uv`)**: Always invoke Python scripts and tools through `uv` (e.g., `uv run python build.py ...`, `uv run pyright build.py`, `uv run python -m unittest ...`). Never invoke `python` directly.
- **Never Use Auto-Fix to Verify Lint**: `pyproject.toml` sets `fix = true` under `[tool.ruff]`, so bare `uv run ruff check .` silently modifies files and prints `All checks passed!` even when errors exist. Verification MUST run `uv run ruff check --no-fix ...` and be judged by its exit code and error count; run `--fix` only as a separate, deliberate step.
- **Toolchain**: Target Android 12 to 15 (API 26+) on `arm64-v8a` (plus `armeabi-v7a` for helper compatibility) using Android NDK `30.0.16248370` and CMake `4.1.2`.
- **C++ Standard**: Modern C++20 (`-std=gnu++20` or `-std=c++20`) compiled with `-fno-exceptions -fno-rtti -fvisibility=hidden -fvisibility-inlines-hidden`, and ANSI C for third-party files.
- **SELinux Constraint**: SELinux must remain `Enforcing` at all times during testing. Never run `setenforce 0`.

---

## 2. Core Architecture & Linkage Invariants

- **Three Isolated Contexts**:
  - **In-App (`native/app/`)**: Runs in `untrusted_app` after Zygote fork; implements `IAppSubsystem` (`init`, `post_specialize`, `shutdown`); never writes sysfs cgroups; unloads via `DLCLOSE_MODULE_LIBRARY` in `preAppSpecialize` if unconfigured; loads UI helpers via `InMemoryDexClassLoader` with zero disk footprint.
  - **Root Companion (`native/companion/`)**: Runs as UID 0 via Zygisk `connectCompanion()`; implements `IRootSubsystem` (`init`, `apply_to_process`); manages cgroups, cpusets, `/data/adb/modules/zygisk_throttler/config.json` (reloaded via `stat.st_mtime`), and helper staging.
  - **CLI (`native/cli/` -> `/system/bin/zctl`)**: Updates `config.json` atomically (`temp` -> `fsync` -> `rename`), applies live cgroup/cpuset changes, writes `/data/data/<pkg>/cache/throttler_overlay.json`, and notifies render threads via `SIGRTMIN + 5` (`sigqueue`).
- **Dependencies & Static Linkage**: Keep external libraries as Git submodules under `native/thirdparty/` (`cJSON`, `shadowhook`). Link `shadowhook_static` and `cjson_static` statically; output binaries must depend only on `{liblog.so, libdl.so, libm.so, libc.so}` (never link `libEGL.so` or `libvulkan.so` in `DT_NEEDED`).
- **Graphics Hooks & Frame Pacing**:
  - Use `SHADOWHOOK_MODE_UNIQUE` without `SHADOWHOOK_STACK_SCOPE()`.
  - Guard reentrant presentation paths with `PresentationScope` and `is_hooked_symbol_address`; filter out `getpid() == gettid()` UI redraws and never resize `VRI[...]` window surfaces via `ANativeWindow_fromSurface`.
  - Keep `config.json` preserved across module updates via `customize.sh` (only install default if absent).

---

## 3. Coding & Logging Standards

### C++20, Java/JNI & Hook Standards
- **Formatting & Structure**: Follow `.clang-format` (`WebKit` base, 4-space indent, no tabs, attached braces, right-aligned pointers `T *p`). Keep functions small with shallow nesting and early returns.
- **No Exceptions or RTTI**: Never use `throw`, `try`/`catch`, `dynamic_cast`, or `typeid`; report errors via explicit return values, `errno`, or status enums.
- **No Non-Trivial `thread_local` Destructors**: Never declare `thread_local` variables with non-trivial destructors (e.g., `std::vector`, `std::string`) in `libzygisk_throttler.so`; Clang emits `__cxa_thread_atexit`, which aborts on temp-root `/memfd:zygisk-module (deleted)`. Use trivially-destructible POD/raw pointers with `pthread_key_create` cleanup or stack buffers, verified via `check-elf`.
- **Subsystem & Hook Boundaries**: Route hooks through `HookRegistry` (`RTLD_NOLOAD` first, deferred fallback second). Preserve 16 KB page alignment (`-Wl,-z,max-page-size=16384`) on helper targets like `shadowhook_nothing`.
- **Java & JNI Discipline**: Regenerate `*_dex.hpp` headers via `uv run python build.py dex` whenever `java/throttler/*.java` changes. Wrap JNI scopes in `JniLocalFrame`, obtain `JNIEnv *` via `jni_utils::get_jni_env()`, clear exceptions via `jni_utils::clear_if_exception()`, and keep Java/JNI signatures strictly synchronized.

### Python Tooling & Logging
- **Python (`build.py`, `tests/`)**: Follow `pyproject.toml` Ruff formatting (`line-length = 120`) and strict Pyright checks on `build.py`.
- **Logging**: Use `__android_log_print` with tags prefixed by `ZygiskThrottler` (`ZygiskThrottlerCompanion`, `ZygiskThrottlerCgroup`, `ZygiskThrottlerLimiter`, `ZygiskThrottlerOverlay`, `ZygiskThrottlerHooks`) using `INFO`, `DEBUG`, `WARN`/`ERROR`, and zero emojis.

---

## 4. Device File Isolation & Hooking Safety Rules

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

## 5. Build, Verification & Operational Rules

- **Verification Is Not a Fix Step**: Never combine lint verification and auto-fix mutation. Run `uv run ruff check --no-fix build.py tests/test_build.py` to verify, and report the verbatim final lines and exit code.
- **Run Verification Commands Separately**: Do not chain `ruff --no-fix`, `pyright`, `unittest`, `ctest`, and `build.py` with `;` or `&&` and inspect only the last output; each exit code must be visible on its own.
- **Restore Scratch Edits From Backup, Never `git checkout -- <file>`**: Copy to `<file>.revert_tmp`, apply the test break, restore from backup, and delete `<file>.revert_tmp`.
- **Never `git stash` to Obtain a Baseline**: Measure baselines from tool output or a temporary copy instead.
- **Prove a New Test Actually Guards the Fix**: Reintroduce the defect and confirm the new test fails before counting it as coverage.
- **Static & Probe Gates**: Run `uv run python build.py -t release check-elf` (and `uv run python build.py check-hooks` when `test_dumps/libs/` exists); use `uv run python build.py probe [--install] [-s <device>]` for deterministic on-device testing (`zygisk-testing-verification` skill covers full flags).
- **Tiered Verification & Walkthrough Standard**:
  - **Host-only changes** (`build.py`, `tests/`, docs): static gates (`ruff check --no-fix`, `pyright`, `unittest`, `check-elf` / `check-hooks` as applicable) are sufficient.
  - **Companion / CLI changes** (`native/companion/`, `native/cli/`): run static gates plus a targeted inline on-device `zctl` / cgroup / live-sync smoke check.
  - **In-app hooks, graphics, resolution, or Java DEX changes** (`native/app/`, `java/throttler/`): follow `.agents/skills/zygisk-testing-verification/SKILL.md` to run the dual-device verification matrix (`M2101K6G` Adreno + `2409BRN2CA` Mali, `SELinux Enforcing`) with HWC/BLAST checks and record results in `walkthrough.md`. Never run `flash -r` on `2409BRN2CA` (temp-root only — use hot-reload). Run quick single-check smoke tests inline, and delegate multi-device, screenshot-heavy, or percentile-profiling runs to a `self` subagent (explicitly instructing the subagent to read `.agents/skills/zygisk-testing-verification/SKILL.md` first) so raw logs and image tokens stay out of the main conversation context.
- **GitHub Releases**: Publish releases as regular/latest releases by default (`--prerelease=false --latest`). Only mark a release as a pre-release when the user explicitly requests it.

---

## 6. Evidence & Verification Standards (Anti-Hallucination)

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

## 7. Documentation Workflow (`docs/`)

`docs/` is a separate gitignored repository. Manage it exclusively with `git -C docs ...` (never parent-repo `git add`), and load the `docs-workflow` skill before creating, updating, or moving files in `docs/` or recording a traceback/correction.

---

## 8. Inquiry vs. Implementation Guardrail (RE-Safe Diagnostic Mode)

- **No Unapproved Production Modifications**:
  - When the user asks an exploratory question, requests an explanation ("how does X work?", "why does Y happen?"), or asks to inspect/review/investigate a bug or binary behavior, the agent MUST NOT edit, write, or delete tracked production files (`native/`, `java/`, `template/`, `tests/`, `build.py`, or configs) unless the user explicitly instructs implementation.
- **Permitted RE & Diagnostic Inspection**:
  - Read-only reverse-engineering, binary inspection, and device-diagnostic commands are explicitly permitted during investigation: `llvm-objdump`, `readelf`, `nm`, `strings`, `adb shell` / `logcat` / tombstone inspection, inspecting artifacts inside `test_dumps/`, and disposable host/scratch probes outside tracked production files when needed to verify native ABI, symbol, or hook behavior.
- **Explicit Hard Stop After Diagnostics**:
  - After investigating, report the diagnosed facts and root cause with verbatim source, binary, or log evidence, present 1 to 3 architectural options with explicit trade-offs, and **stop calling tools** to await the user's confirmation before applying changes to production code.
