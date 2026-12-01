<div align="center">

# Throttler (`app-ctl-limit`)

**Per-application CPU throttling, monotonic FPS pacing, HUD overlay, GPU spoofing, resolution scaling, and GLES texture control for rooted Android**

[![CI](https://img.shields.io/github/actions/workflow/status/FoxeiZ/app-ctl-limit/ci.yml?branch=master&event=push&logo=github&label=CI)](https://github.com/FoxeiZ/app-ctl-limit/actions/workflows/ci.yml?query=event%3Apush+branch%3Amaster+is%3Acompleted)
[![Release](https://img.shields.io/github/v/release/FoxeiZ/app-ctl-limit?include_prereleases&color=orange&label=Download)](https://github.com/FoxeiZ/app-ctl-limit/releases/latest)
[![Android](https://img.shields.io/badge/Android-12--15-3DDC84?logo=android&logoColor=white)](https://github.com/FoxeiZ/app-ctl-limit)
[![ABI](https://img.shields.io/badge/ABI-arm64--v8a%20%7C%20armeabi--v7a-blue)](https://github.com/FoxeiZ/app-ctl-limit)

</div>

---

### About & Disclaimer

> [!WARNING]
> This project is a mix of **human slop and AI slop**. I use AI tools here primarily for bug hunting, code auditing, and refactoring.
>
> This repository is mainly a way for me to learn low-level Android hooking and system internals (Zygisk, inline hooking, EGL/Vulkan/GLES, cgroups/cpusets, JNI, and linker behavior). Because it directly intercepts native graphics and process lifecycle paths, **bugs, crashes, or device-specific quirks can happen**. Test carefully and open an issue with logs/tombstones if something breaks.

---

### Introduction

app-ctl-limit is a Zygisk module with [ShadowHook](https://github.com/bytedance/android-inline-hook) and a companion daemon. It gives per-package control over frame pacing, CPU scheduling, graphics identity, render resolution, and OpenGL ES textures without modifying APK files or system partitions.

Hooking is strictly selective: system UIDs (`< 10000`), `system_server`, and any package not explicitly configured in `config.json` immediately unload the module via `DLCLOSE_MODULE_LIBRARY`.

---

### Features & Usage

Configuration is stored at `/data/adb/modules/zygisk_throttler/config.json` and hot-reloaded without rebooting.

<details>
<summary>FPS Limiter</summary>

```bash
# cap com.example.game to 45 FPS
zctl set fps -p com.example.game --enable --fps 45

# inspect or disable
zctl get fps -p com.example.game
zctl set fps -p com.example.game --disable
```

</details>

<details>
<summary>In-Process FPS HUD</summary>

```bash
# enable top-right HUD with custom format
zctl set overlay -p com.example.game --enable --align tr --template "%fps% FPS (%frame_time% ms)"

# disable overlay
zctl set overlay -p com.example.game --disable
```

</details>

<details>
<summary>CPU Affinity & Quota</summary>

```bash
# pin to cores 0-3 and cap CPU usage to 70%
zctl set cpu -p com.example.game --cores 0-3 --quota 70

# disable CPU limits
zctl set cpu -p com.example.game --disable
```

</details>

<details>
<summary>GPU & Device Spoofing</summary>

```bash
# apply a built-in GPU preset
zctl set gpu -p com.example.game --enable --preset adreno-750

# or set custom strings
zctl set gpu -p com.example.game --enable --vendor "Qualcomm" --renderer "Adreno (TM) 750" --model "SM-S928B"
```

</details>

<details>
<summary>Resolution Scaling</summary>

```bash
# scale resolution to 75% in auto mode
zctl set res -p com.example.game --enable --mode auto --scale 0.75

# or use a fixed viewport size
zctl set res -p com.example.game --enable --mode viewport --width 1280 --height 720
```

</details>

<details>
<summary>GLES Texture Control</summary>

```bash
# halve textures, clamp max dimension to 1024px, and enable 16-bit conversion
zctl set tex -p com.example.game --enable --downscale 2 --max-size 1024 --16bit 1
```

</details>

<details>
<summary>Profile Management</summary>

```bash
zctl status
zctl list
zctl get -p com.example.game
zctl remove -p com.example.game
```

</details>

---

### Compatibility

Targets **Android 12 through Android 15** (`API 26+` NDK target) on `arm64-v8a` and `armeabi-v7a`.

> [!TIP]
> Requires Magisk, KernelSU, or APatch with a working Zygisk implementation (e.g., built-in Zygisk, ZygiskNext, or NeoZygisk).

<details>
<summary>Temporary root / late-loaded KernelSU and kernel notes</summary>

- **Late-loaded LKM (`zctl` path):** When KernelSU (or another LKM) is loaded after boot and `/system/bin` is not mounted, invoke `zctl` directly from the module directory:
  ```bash
  adb shell su -c "/data/adb/modules/zygisk_throttler/system/bin/zctl list"
  ```
- **Kernel CFS bandwidth:** Hard CPU quota requires a kernel exposing `cpu.max` (cgroup v2) or `cpu.cfs_quota_us` (cgroup v1). On kernels without `CONFIG_CFS_BANDWIDTH` (common on some MediaTek builds), CPU affinity and `cpu.shares` still work, while hard CFS quota cannot be enforced.

</details>

---

### Installation

1. Download the latest module zip from [GitHub Releases](https://github.com/FoxeiZ/app-ctl-limit/releases).
2. Flash the zip in Magisk, KernelSU, or APatch.
3. Ensure Zygisk is enabled.
4. Reboot the device (existing `/data/adb/modules/zygisk_throttler/config.json` is preserved on upgrades).
5. Configure target packages using `zctl` in a root shell.

---

### Downloads

| Channel | Source |
| :--- | :--- |
| **Stable & Pre-releases** | [GitHub Releases](https://github.com/FoxeiZ/app-ctl-limit/releases) |
| **CI Builds (`master`)** | [GitHub Actions](https://github.com/FoxeiZ/app-ctl-limit/actions/workflows/ci.yml?query=branch%3Amaster) |

> [!CAUTION]
> GitHub requires you to be **logged in** to download CI workflow artifacts.
>
> Artifacts from Pull Requests may be unstable; stick to tagged Releases or verified `master` CI builds unless testing a specific fix.

---


### Building & Testing from Source

#### Prerequisites

- [uv](https://docs.astral.sh/uv/) (Python 3.12+)
- Android SDK with `ANDROID_HOME` (or `ANDROID_SDK_ROOT`) set:
  - Android NDK matching `ndkVer` in `project-config.json`
  - Android SDK CMake + Ninja
  - Android SDK `platforms/` and `build-tools/` (`d8`, `aapt2`, `apksigner`) plus JDK 11+ (`javac`)

#### Commands

```bash
# configure CMake and generate compile_commands.json
uv run python build.py config -a arm64-v8a

# compile Java overlays to in-memory DEX C++ headers
uv run python build.py dex

# build flashable module zip (runs ELF DT_NEEDED, TLS, and 16 KB page checks)
uv run python build.py -t debug zip
uv run python build.py -t release zip

# build and flash directly to a connected device
uv run python build.py -t release flash --reboot

# build reusable on-device diagnostic probe APK
uv run python build.py probe

# static ELF gate and host verification suites
uv run python build.py -t release check-elf
uv run ruff check --no-fix build.py tests/test_build.py
uv run pyright build.py tests/test_build.py
uv run python -m unittest discover -s tests -p "test_*.py" -v
shellcheck template/*.sh scripts/*.sh

# build and run host C++20 unit tests
cmake -S tests -B my_build/host_tests
cmake --build my_build/host_tests --config Release
ctest --test-dir my_build/host_tests -C Release --output-on-failure
```

Flashable archives are written to `release/`.

---

### Credits

This project builds on the following open-source projects:

- [Zygisk API](https://github.com/topjohnwu/Magisk): Zygote process specialization interface.
- [ShadowHook](https://github.com/bytedance/android-inline-hook): AArch64/ARM inline hooking with deferred symbol resolution.
- [cJSON](https://github.com/DaveGamble/cJSON): Lightweight ANSI C JSON parser and serializer.
