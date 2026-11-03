# Device File Isolation & Hooking Safety Rules

This rule strictly governs all development, testing, building, and hooking behavior within the `app-ctl-limit` repository.

---

## 1. Rule 1: No Pulled Device Files in Module Builds

1. **Production Isolation**:
   - You must not pull any file or binary from an Android device into the module package, the `template/` directory, or the `native/` codebase for use in shipping builds.
   - All shared libraries and binaries in the module package must originate strictly from clean local builds (`libzygisk_throttler.so`, `zctl`) or tracked submodules.
2. **Testing Allowance**:
   - Pulling files from a connected Android device is permitted only when strictly required for offline inspection, symbol testing, or diagnostic analysis.
   - Any pulled file must reside exclusively within the `test_dumps/` directory.
   - Files in `test_dumps/` must never be committed to Git or packaged into the module zip.

---

## 2. Rule 2: Strict Selective Hooking (Bootloop Prevention)

1. **No Universal Hooking**:
   - The module must never install hooks universally across all apps or system processes.
   - Unrestricted or global hooking in Zygisk leads to system server crashes, surfaceflinger deadlocks, and device bootloops.
2. **System Process Exclusion**:
   - System UIDs (`uid < 10000`) must be rejected immediately during `preAppSpecialize`. The module must set `api->setOption(zygisk::Option::DLCLOSE_MODULE_LIBRARY)` and return without further processing.
   - `preServerSpecialize` must unconditionally request `DLCLOSE_MODULE_LIBRARY`.
3. **Explicit Package Whitelisting**:
   - The module must query the companion daemon for every candidate app.
   - If the application package is not explicitly registered in `config.json` with at least one enabled throttling mechanism (`fps_limit`, `affinity`, or `cpu_quota`), the module must call `DLCLOSE_MODULE_LIBRARY` and exit immediately.
   - The `defaults` configuration section must never act as a wildcard for unlisted applications.
4. **Conditional Graphics Hooking**:
   - ShadowHook initialization (`shadowhook_init`) and hooking of `eglSwapBuffers` / `vkQueuePresentKHR` must occur only if `active_config_.fps_limit.enabled` is explicitly true for that specific application.
   - Never unload (`DLCLOSE_MODULE_LIBRARY`) after inline hooks or PLT hooks have been placed in process memory.
