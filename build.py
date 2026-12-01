# pyright: reportConstantRedefinition=false

import contextlib
import functools
import json
import operator
import os
import re
import shutil
import subprocess as sp
import sys
import zipfile
from argparse import ArgumentParser, Namespace
from collections.abc import Sequence
from hashlib import sha256
from pathlib import Path
from typing import Any

MODULE_ID = "zygisk_throttler"
MODULE_NAME = "Zygisk Throttler"
VER_NAME = "1.0.0"
BUILD_TYPE = "debug"


def _resolve_release_version(cli_version: str | None) -> str:
    raw = cli_version if cli_version is not None else os.getenv("RELEASE_VERSION", "")
    cleaned = raw.strip().removeprefix("v")
    return cleaned or VER_NAME


def _parse_version_tuple(name: str) -> tuple[int, ...]:
    return tuple(int(token) for token in name.replace("-", ".").split(".") if token.isdigit())


def _find_latest_cmake_bin(android_home: Path) -> Path | None:
    cmake_root = android_home / "cmake"
    if not cmake_root.is_dir():
        return None
    candidates = sorted(
        (p for p in cmake_root.iterdir() if p.is_dir() and (p / "bin").is_dir()),
        key=lambda p: _parse_version_tuple(p.name),
        reverse=True,
    )
    return (candidates[0] / "bin") if candidates else None


def initialize(args: Namespace):
    global \
        ANDROID_HOME, \
        ANDROID_NDK_HOME, \
        PLATFORM, \
        CMAKE_TOOLCHAIN_FILE, \
        ROOT_DIR, \
        BUILD_DIR, \
        OUTPUT_DIR, \
        SOURCE_DIR, \
        RELEASE_NAME, \
        NATIVE_OUTPUT_DIR, \
        BIN_OUTPUT_DIR, \
        LIB_OUTPUT_DIR, \
        BUILD_TYPE, \
        UNSTRIPPED_OUTPUT_DIR, \
        RELEASE_DIR, \
        BUILD_DIR_NAME
    ROOT_DIR = Path(__file__).parent.resolve()
    android_home = os.getenv("ANDROID_HOME")
    if android_home is None:
        android_home = os.getenv("ANDROID_SDK_ROOT")
    if android_home is None:
        raise ValueError("Please add ANDROID_SDK_ROOT or ANDROID_HOME to your environment variable!")
    ANDROID_HOME = Path(android_home)
    cmake_bin_dir = _find_latest_cmake_bin(ANDROID_HOME)
    if cmake_bin_dir is not None and str(cmake_bin_dir) not in os.environ.get("PATH", ""):
        os.environ["PATH"] = f"{cmake_bin_dir}{os.pathsep}{os.environ.get('PATH', '')}"

    with (ROOT_DIR / "project-config.json").open(encoding="utf-8") as f:
        project_config = json.load(f)
        if args.ndk:
            ndk_ver = args.ndk
        else:
            if "ndkVer" not in project_config:
                raise ValueError("ndkVer not exist!")
            ndk_ver = project_config["ndkVer"]
            if ndk_ver == "":
                raise ValueError("ndkVer should not be empty!")
        ANDROID_NDK_HOME = ANDROID_HOME / "ndk" / ndk_ver
        if not Path(ANDROID_NDK_HOME).is_dir():
            raise ValueError(f"Ndk {ndk_ver} not exist: {ANDROID_NDK_HOME}")
        if "platform" not in project_config:
            raise ValueError("platform not exist!")
        PLATFORM = project_config["platform"]

    CMAKE_TOOLCHAIN_FILE = ANDROID_NDK_HOME / "build/cmake/android.toolchain.cmake"
    BUILD_TYPE = args.build_type
    BUILD_DIR = (ROOT_DIR / "my_build").absolute()
    OUTPUT_DIR = (ROOT_DIR / "output").absolute()
    build_type_list = [BUILD_TYPE]
    BUILD_DIR_NAME = "-".join(build_type_list)
    NATIVE_OUTPUT_DIR = OUTPUT_DIR / "native" / BUILD_DIR_NAME
    BIN_OUTPUT_DIR = NATIVE_OUTPUT_DIR / "bin"
    LIB_OUTPUT_DIR = NATIVE_OUTPUT_DIR / "lib"
    UNSTRIPPED_OUTPUT_DIR = OUTPUT_DIR / "unstripped" / BUILD_DIR_NAME
    RELEASE_DIR = ROOT_DIR / "release"
    SOURCE_DIR = ROOT_DIR / "native"
    RELEASE_NAME = _resolve_release_version(getattr(args, "version", None))


def exec_out(cmd: Sequence[str]) -> str:
    p = sp.Popen(cmd, stdout=sp.PIPE)
    if p.stdout is None:
        raise RuntimeError("subprocess stdout is None")
    content = p.stdout.read().decode("utf-8").strip()
    p.wait()
    return content


def exec_cmd(cmd: Sequence[str], ignore_error: bool = False, *args: Any, **kwargs: Any):
    p = sp.Popen(cmd, *args, **kwargs)
    v = p.wait()
    if not ignore_error and v != 0:
        raise RuntimeError(f"exec return non-zero: {v} {cmd}")


def exec_adb_cmd(c: list[str], device: str | None = None, *args: Any, **kwargs: Any):
    cmd = ["adb"]
    if device is not None:
        cmd += ["-s", device]
    cmd += c
    exec_cmd(cmd, *args, **kwargs)


def exec_adb_shell(c: str, device: str | None = None, root: bool = False, *args: Any, **kwargs: Any):
    cmd = ["adb"]
    if device is not None:
        cmd += ["-s", device]
    cmd += ["shell"]
    if root:
        escaped = c.replace("'", "'\"'\"'")
        cmd += [f"exec su -c '{escaped}'"]
    else:
        cmd += [c]
    exec_cmd(cmd, *args, **kwargs)


try:
    GIT_COMMIT_COUNT = int(exec_out(["git", "rev-list", "HEAD", "--count"]))
    GIT_COMMIT_HASH = exec_out(["git", "rev-parse", "--verify", "--short", "HEAD"])
except Exception:
    GIT_COMMIT_COUNT = 1
    GIT_COMMIT_HASH = "dev"


LIBRARY_TARGETS = {MODULE_ID, "shadowhook_nothing"}


def config(abi: str, plat: str, build_type: str | None = None):
    resolved_build_type = BUILD_TYPE if build_type is None else build_type
    bin_build_type = BUILD_TYPE_CHOICES_MAP[resolved_build_type]
    build_dir = BUILD_DIR / BUILD_DIR_NAME / abi
    lib_output_dir = LIB_OUTPUT_DIR / abi
    bin_output_dir = BIN_OUTPUT_DIR / abi
    unstripped_output_dir = UNSTRIPPED_OUTPUT_DIR / abi
    exec_cmd(
        [
            "cmake",
            f"-H{SOURCE_DIR}",
            f"-B{build_dir}",
            f"-DANDROID_ABI={abi}",
            f"-DANDROID_PLATFORM={plat}",
            f"-DANDROID_NDK={ANDROID_NDK_HOME}",
            "-DANDROID_STL=c++_static",
            "-DANDROID_SUPPORT_FLEXIBLE_PAGE_SIZES=ON",
            f"-DCMAKE_TOOLCHAIN_FILE={CMAKE_TOOLCHAIN_FILE}",
            f"-DCMAKE_RUNTIME_OUTPUT_DIRECTORY={bin_output_dir}",
            f"-DCMAKE_LIBRARY_OUTPUT_DIRECTORY={lib_output_dir}",
            f"-DDEBUG_SYMBOLS_PATH={unstripped_output_dir}",
            f"-DCMAKE_BUILD_TYPE={bin_build_type}",
            f"-DMODULE_NAME={MODULE_ID}",
            "-DCMAKE_EXPORT_COMPILE_COMMANDS=ON",
            "-G",
            "Ninja",
        ]
    )


def build_target(target: str, abi: str, plat: str, build_type: str | None = None) -> Path:
    resolved_build_type = BUILD_TYPE if build_type is None else build_type
    build_dir = BUILD_DIR / BUILD_DIR_NAME / abi
    bin_output_dir = BIN_OUTPUT_DIR / abi
    lib_output_dir = LIB_OUTPUT_DIR / abi
    config(abi, plat, build_type=resolved_build_type)
    exec_cmd(["cmake", "--build", str(build_dir), "--", target, f"-j{os.cpu_count()}"])
    if target in LIBRARY_TARGETS:
        return lib_output_dir / f"lib{target}.so"
    return bin_output_dir / target


def build_all(abi: str, plat: str, build_type: str | None = None, force: bool = False):
    resolved_build_type = BUILD_TYPE if build_type is None else build_type
    lib_output_dir = LIB_OUTPUT_DIR / abi
    bin_output_dir = BIN_OUTPUT_DIR / abi
    if force:
        shutil.rmtree(lib_output_dir, ignore_errors=True)
        shutil.rmtree(bin_output_dir, ignore_errors=True)
        shutil.rmtree(UNSTRIPPED_OUTPUT_DIR / abi, ignore_errors=True)
    build_dir = BUILD_DIR / BUILD_DIR_NAME / abi
    config(abi, plat, build_type=resolved_build_type)
    exec_cmd(["cmake", "--build", str(build_dir), "--", f"-j{os.cpu_count()}"])


def get_device_abi(device: str | None = None) -> str:
    cmd = ["adb"]
    if device is not None:
        cmd += ["-s", device]
    cmd += ["shell", "getprop ro.product.cpu.abi"]
    return exec_out(cmd)


SUPPORTED_ABIS = ["arm64-v8a", "armeabi-v7a"]


def deploy(target: str, device: str | None, abi: str | None, dest: str, build_type: str | None = None):
    resolved_build_type = BUILD_TYPE if build_type is None else build_type
    if abi is None:
        abi = get_device_abi(device)
    if abi not in SUPPORTED_ABIS:
        raise ValueError(f"device has unsupported abi: {abi}")
    print("** Deploying", abi)
    output = build_target(target, abi, PLATFORM, build_type=resolved_build_type)
    exec_adb_cmd(["push", str(output), dest], device=device)
    exec_adb_cmd(["shell", f"chmod +x {dest}/{output.name}"], device=device)
    print(f"Deploy {output.name} to {dest}/{output.name}")


ABI_NAME_ALIAS = {
    "arm64-v8a": ["arm64", "a64", "aarch64", "arm64_v8a"],
    "armeabi-v7a": ["armeabi", "arm", "arm32", "a32", "armeabi_v7a"],
    "x86": ["i386", "x32"],
    "x86_64": ["x64", "x86-64"],
    "riscv64": ["riscv"],
}
ABI_CHOICES = list(ABI_NAME_ALIAS.keys()) + functools.reduce(operator.iadd, ABI_NAME_ALIAS.values(), [])  # type: ignore
ABI_MAP: dict[str | None, str | None] = {None: None}


def initialize_abi_alias():
    for k, aliases in ABI_NAME_ALIAS.items():
        ABI_MAP[k] = k
        for v in aliases:
            ABI_MAP[v] = k


initialize_abi_alias()
DEFAULT_ABI = "arm64-v8a"
ABI_TO_ARCH = {
    "arm64-v8a": "aarch64",
    "armeabi-v7a": "arm",
    "x86_64": "x86_64",
    "x86": "i386",
    "riscv64": "riscv64",
}
# https://topjohnwu.github.io/Magisk/guides.html#variables
ABI_TO_MAGISK_ARCH = {
    "arm64-v8a": "arm64",
    "armeabi-v7a": "arm",
    "x86_64": "x64",
    "x86": "x86",
    "riscv64": "riscv64",
}
BUILD_TYPE_CHOICES = ["debug", "release"]
BUILD_TYPE_CHOICES_MAP = {"debug": "Debug", "release": "RelWithDebInfo"}


def _file_sha256(path: Path) -> str:
    return sha256(path.read_bytes()).hexdigest()


def _dex_header_matches_source(java_src: Path, header_out: Path) -> bool:
    if not header_out.exists():
        return False
    expected = f"// source-sha256: {_file_sha256(java_src)}"
    try:
        with header_out.open("r", encoding="utf-8") as f:
            for _ in range(5):
                line = f.readline()
                if not line:
                    break
                if line.strip() == expected:
                    return True
    except OSError:
        return False
    return False


def _build_java_dex(java_src: Path, header_out: Path):
    print("** Compiling Java overlay to DEX...")
    platforms_dir = ANDROID_HOME / "platforms"
    android_jar = None
    for p in sorted(platforms_dir.glob("android-*"), key=lambda path: _parse_version_tuple(path.name), reverse=True):
        candidate = p / "android.jar"
        if candidate.exists():
            android_jar = candidate
            break
    if not android_jar:
        raise RuntimeError("android.jar not found in ANDROID_HOME/platforms")

    build_tools_dir = ANDROID_HOME / "build-tools"
    d8_bin = None
    for b in sorted(build_tools_dir.glob("*"), key=lambda path: _parse_version_tuple(path.name), reverse=True):
        candidate = b / ("d8.bat" if os.name == "nt" else "d8")
        if candidate.exists():
            d8_bin = candidate
            break
    if not d8_bin:
        raise RuntimeError("d8 tool not found in ANDROID_HOME/build-tools")

    classes_dir = BUILD_DIR / "java_classes"
    dex_dir = BUILD_DIR / "dex_output"
    shutil.rmtree(classes_dir, ignore_errors=True)
    shutil.rmtree(dex_dir, ignore_errors=True)
    classes_dir.mkdir(parents=True, exist_ok=True)
    dex_dir.mkdir(parents=True, exist_ok=True)

    javac_cmd = [
        "javac",
        "-source",
        "8",
        "-target",
        "8",
        "-Xlint:-options",
        "-cp",
        str(android_jar),
        "-d",
        str(classes_dir),
        str(java_src),
    ]
    exec_cmd(javac_cmd)

    class_files = [str(f) for f in classes_dir.rglob("*.class")]
    d8_cmd = [str(d8_bin), "--min-api", "26", "--output", str(dex_dir), *class_files]
    exec_cmd(d8_cmd)

    dex_file = dex_dir / "classes.dex"
    if not dex_file.exists():
        raise RuntimeError(f"dex generation failed: {dex_file} not found")

    with Path(dex_file).open("rb") as f:
        dex_bytes = f.read()

    header_out.parent.mkdir(parents=True, exist_ok=True)
    var_name = f"g_{header_out.stem}"
    rel_src = java_src.relative_to(ROOT_DIR).as_posix()
    src_hash = _file_sha256(java_src)
    with Path(header_out).open("w", encoding="utf-8", newline="\n") as f:
        f.write(f"// auto-generated by build.py from {rel_src}\n")
        f.write(f"// source-sha256: {src_hash}\n")
        f.write("#pragma once\n\n")
        f.write("#include <cstdint>\n\n")
        f.write(f"// size: {len(dex_bytes)} bytes\n")
        f.write(f"inline constexpr uint8_t {var_name}[] = {{\n")
        for i, b in enumerate(dex_bytes):
            if i % 12 == 0:
                f.write("    ")
            f.write(f"0x{b:02x}, ")
            if i % 12 == 11 or i == len(dex_bytes) - 1:
                f.write("\n")
        f.write("};\n")

    print(f"** Successfully generated {header_out} ({len(dex_bytes)} bytes)")


def build_java_dex(force: bool = False):
    src_list = [
        "FpsOverlay.java",
        "ResolutionHook.java",
    ]
    header_list = [
        "fps_overlay_dex.hpp",
        "resolution_hook_dex.hpp",
    ]
    for src, header in zip(src_list, header_list, strict=True):
        java_src = ROOT_DIR / "java" / "throttler" / src
        header_out = ROOT_DIR / "native" / "app" / header
        if not java_src.exists():
            continue

        if not force and _dex_header_matches_source(java_src, header_out):
            continue
        try:
            _build_java_dex(java_src=java_src, header_out=header_out)
        except Exception as e:
            print(f"** Error generating Java DEX: {e}")
            raise


def dex_cmd(args: Namespace):
    build_java_dex(force=True)


def build_cmd(args: Namespace):
    build_java_dex(force=args.force)
    abi = ABI_MAP[args.abi]
    if abi is None:
        raise ValueError("ABI must be specified for build command")

    if args.target is None:
        build_all(
            abi=abi,
            plat=PLATFORM,
            build_type=args.build_type,
            force=args.force,
        )
    else:
        build_target(
            args.target,
            abi=abi,
            plat=PLATFORM,
            build_type=args.build_type,
        )


def config_cmd(args: Namespace):
    abi = ABI_MAP[args.abi]
    if abi is None:
        raise ValueError("ABI must be specified for config command")
    config(abi, plat=PLATFORM, build_type=args.build_type)


def deploy_cmd(args: Namespace):
    deploy(
        args.target,
        args.device,
        abi=ABI_MAP[args.abi],
        dest=args.dest,
        build_type=args.build_type,
    )


def clean_cmd(args: Namespace):
    abi = "*"
    if args.abi is not None:
        mapped = ABI_MAP.get(args.abi, args.abi)
        abi = mapped if mapped is not None else "*"
    build_type = args.build_type or "*"
    for p in Path.glob(BUILD_DIR, f"{build_type}/{abi}"):
        print("Cleaning", p)
        shutil.rmtree(p)


ALLOWED_DT_NEEDED = frozenset({"liblog.so", "libdl.so", "libm.so", "libc.so"})
FORBIDDEN_UNDEFINED_PREFIXES = ("__cxa_thread_atexit",)

HOOKED_SYMBOLS: dict[str, list[str]] = {
    "libgui.so": [
        "_ZN7android7Surface16hook_queueBufferEP13ANativeWindowP19ANativeWindowBufferi",
        "_ZN7android7Surface11queueBufferEP19ANativeWindowBufferi",
        "_ZN7android19BufferQueueProducer11queueBufferEiRKNS_22IGraphicBufferProducer16QueueBufferInputEPNS1_17QueueBufferOutputE",
        "_ZN7android7Surface14setScalingModeEi",
        "_ZN7android21SurfaceComposerClient11Transaction19setDestinationFrameERKNS_2spINS_14SurfaceControlEEERKNS_4RectE",
        "_ZN7android16BLASTBufferQueueC1ERKNSt3__112basic_stringIcNS1_11char_traitsIcEENS1_9allocatorIcEEEEb",
        "_ZN7android16BLASTBufferQueueC2ERKNSt3__112basic_stringIcNS1_11char_traitsIcEENS1_9allocatorIcEEEEb",
        "_ZN7android16BLASTBufferQueue6updateERKNS_2spINS_14SurfaceControlEEEjji",
    ],
    "libnativewindow.so": [
        "ANativeWindow_setBuffersGeometry",
        "ANativeWindow_getWidth",
        "ANativeWindow_getHeight",
        "ANativeWindow_getFormat",
        "ANativeWindow_acquire",
        "ANativeWindow_release",
        "ANativeWindow_queueBuffer",
    ],
    "libandroid.so": [
        "ANativeWindow_setBuffersGeometry",
        "ANativeWindow_getWidth",
        "ANativeWindow_getHeight",
        "ANativeWindow_getFormat",
        "ANativeWindow_acquire",
        "ANativeWindow_release",
        "ANativeWindow_fromSurface",
    ],
    "libEGL.so": [
        "eglSwapBuffers",
        "eglSwapBuffersWithDamageKHR",
        "eglCreateWindowSurface",
        "eglQuerySurface",
        "eglMakeCurrent",
        "eglGetProcAddress",
        "eglGetCurrentContext",
    ],
    "libGLESv2.so": [
        "glGetString",
        "glTexImage2D",
        "glBindFramebuffer",
        "glViewport",
        "glScissor",
        "glGetIntegerv",
        "glBlitFramebuffer",
        "glGenFramebuffers",
        "glGenRenderbuffers",
        "glRenderbufferStorage",
        "glFramebufferRenderbuffer",
    ],
    "libGLESv3.so": [
        "glGetString",
        "glTexImage2D",
        "glBindFramebuffer",
        "glViewport",
        "glScissor",
        "glGetIntegerv",
        "glBlitFramebuffer",
        "glGenFramebuffers",
        "glGenRenderbuffers",
        "glRenderbufferStorage",
        "glFramebufferRenderbuffer",
    ],
    "libGLESv1_CM.so": [
        "glGetString",
        "glTexImage2D",
    ],
    "libvulkan.so": [
        "vkGetInstanceProcAddr",
        "vkGetDeviceProcAddr",
        "vkQueuePresentKHR",
        "vkCreateAndroidSurfaceKHR",
        "vkGetPhysicalDeviceProperties",
        "vkGetPhysicalDeviceProperties2",
    ],
    "libc.so": [
        "__system_property_get",
        "__system_property_read_callback",
    ],
}

VENDOR_HOOKED_SYMBOLS: dict[str, list[str]] = {
    "libEGL_adreno.so": [
        "eglSwapBuffers",
        "eglCreateWindowSurface",
        "eglQuerySurface",
    ],
    "libGLES_mali.so": [
        "eglSwapBuffers",
        "eglCreateWindowSurface",
        "eglQuerySurface",
    ],
}


def _get_ndk_llvm_bin() -> Path:
    prebuilt_root = ANDROID_NDK_HOME / "toolchains" / "llvm" / "prebuilt"
    if not prebuilt_root.is_dir():
        raise FileNotFoundError(f"NDK LLVM prebuilt directory not found: {prebuilt_root}")
    for candidate in sorted(prebuilt_root.iterdir()):
        bin_dir = candidate / "bin"
        if bin_dir.is_dir():
            return bin_dir
    raise FileNotFoundError(f"NDK LLVM bin directory not found under {prebuilt_root}")


def _tool_exe(bin_dir: Path, name: str) -> Path:
    suffix = ".exe" if os.name == "nt" else ""
    return bin_dir / f"{name}{suffix}"


def _parse_dt_needed(readelf_output: str) -> list[str]:
    return re.findall(r"\(NEEDED\)\s+Shared library:\s+\[([^\]]+)\]", readelf_output)


def _parse_load_alignments(readelf_output: str) -> list[str]:
    alignments: list[str] = []
    for line in readelf_output.splitlines():
        tokens = line.split()
        if tokens and tokens[0] == "LOAD":
            alignments.append(tokens[-1])
    return alignments


def _parse_nm_symbols(nm_output: str) -> set[str]:
    symbols: set[str] = set()
    for line in nm_output.splitlines():
        parts = line.strip().split()
        if not parts:
            continue
        raw_sym = parts[-1]
        symbols.add(raw_sym.split("@@", 1)[0].split("@", 1)[0])
    return symbols


def validate_elf_binaries(lib_dir: Path, abis: Sequence[str], llvm_bin: Path | None = None):
    bin_dir = llvm_bin if llvm_bin is not None else _get_ndk_llvm_bin()
    readelf = _tool_exe(bin_dir, "llvm-readelf")
    nm = _tool_exe(bin_dir, "llvm-nm")
    errors: list[str] = []

    for abi in abis:
        mod_so = lib_dir / abi / f"lib{MODULE_ID}.so"
        if not mod_so.exists():
            errors.append(f"missing built library: {mod_so}")
            continue

        dyn_out = exec_out([str(readelf), "-d", str(mod_so)])
        errors.extend(
            f"{abi} lib{MODULE_ID}.so has forbidden DT_NEEDED: {needed}"
            for needed in _parse_dt_needed(dyn_out)
            if needed not in ALLOWED_DT_NEEDED
        )

        undef_out = exec_out([str(nm), "-D", "-u", str(mod_so)])
        undef_syms = sorted(_parse_nm_symbols(undef_out))
        if not undef_syms:
            errors.append(f"{abi} lib{MODULE_ID}.so has no dynamic undefined symbols (unexpected empty dynsym)")
        errors.extend(
            f"{abi} lib{MODULE_ID}.so imports forbidden TLS destructor symbol '{sym}' "
            "(non-trivial thread_local destructor crashes temp-root /memfd:zygisk-module)"
            for sym in undef_syms
            if sym.startswith(FORBIDDEN_UNDEFINED_PREFIXES)
        )

    helper_abis = list(abis)
    if "armeabi-v7a" not in helper_abis and (lib_dir / "armeabi-v7a" / "libshadowhook_nothing.so").exists():
        helper_abis.append("armeabi-v7a")

    for abi in helper_abis:
        helper_so = lib_dir / abi / "libshadowhook_nothing.so"
        if not helper_so.exists():
            errors.append(f"missing built helper: {helper_so}")
            continue
        phdr_out = exec_out([str(readelf), "-l", str(helper_so)])
        alignments = _parse_load_alignments(phdr_out)
        if not alignments:
            errors.append(f"{abi} libshadowhook_nothing.so has no LOAD segments")
        errors.extend(
            f"{abi} libshadowhook_nothing.so LOAD alignment is {align} (expected 0x4000)"
            for align in alignments
            if align.lower() != "0x4000"
        )

    if errors:
        raise RuntimeError("ELF verification failed:\n  - " + "\n  - ".join(errors))


def check_hooks_against_dumps(libs_dir: Path, llvm_bin: Path | None = None) -> bool:
    if not libs_dir.is_dir():
        print(f"skipping hook symbol check: {libs_dir} does not exist")
        return True

    bin_dir = llvm_bin if llvm_bin is not None else _get_ndk_llvm_bin()
    nm = _tool_exe(bin_dir, "llvm-nm")

    abi_dirs = sorted(
        p for p in libs_dir.rglob("*") if p.is_dir() and p.name in {"lib64", "lib"}
    )
    if not abi_dirs:
        print(f"skipping hook symbol check: no lib/ or lib64/ snapshots under {libs_dir}")
        return True

    errors: list[str] = []
    checked_libs = 0
    for abi_dir in abi_dirs:
        rel = abi_dir.relative_to(libs_dir).as_posix()
        for lib_name, req_syms in HOOKED_SYMBOLS.items():
            so_path = abi_dir / lib_name
            if not so_path.exists():
                errors.append(f"{rel}: missing {lib_name}")
                continue
            checked_libs += 1
            exported = _parse_nm_symbols(exec_out([str(nm), "-D", "--defined-only", str(so_path)]))
            errors.extend(f"{rel}/{lib_name}: missing symbol {sym}" for sym in req_syms if sym not in exported)

        for lib_name, req_syms in VENDOR_HOOKED_SYMBOLS.items():
            so_path = abi_dir / lib_name
            if not so_path.exists():
                continue
            checked_libs += 1
            exported = _parse_nm_symbols(exec_out([str(nm), "-D", "--defined-only", str(so_path)]))
            errors.extend(
                f"{rel}/{lib_name}: missing vendor symbol {sym}" for sym in req_syms if sym not in exported
            )

    if errors:
        raise RuntimeError("hook symbol check failed:\n  - " + "\n  - ".join(errors))

    print(f"hook symbol check passed across {len(abi_dirs)} snapshot(s) ({checked_libs} libraries verified)")
    return True


def check_elf_cmd(args: Namespace):
    mapped = ABI_MAP.get(args.abi) if args.abi else None
    abis = [mapped] if mapped else SUPPORTED_ABIS
    validate_elf_binaries(LIB_OUTPUT_DIR, abis)
    print(f"ELF verification passed for {', '.join(abis)}")


def check_hooks_cmd(args: Namespace):
    libs_dir = Path(args.libs_dir)
    if not libs_dir.is_absolute():
        libs_dir = ROOT_DIR / libs_dir
    check_hooks_against_dumps(libs_dir)


def _find_latest_sdk_platform_jar() -> Path:
    platforms_dir = ANDROID_HOME / "platforms"
    for p in sorted(platforms_dir.glob("android-*"), key=lambda path: _parse_version_tuple(path.name), reverse=True):
        candidate = p / "android.jar"
        if candidate.exists():
            return candidate
    raise RuntimeError("android.jar not found in ANDROID_HOME/platforms")


def _find_latest_build_tools_dir() -> Path:
    build_tools_dir = ANDROID_HOME / "build-tools"
    for b in sorted(build_tools_dir.glob("*"), key=lambda path: _parse_version_tuple(path.name), reverse=True):
        if b.is_dir():
            return b
    raise RuntimeError("build-tools not found in ANDROID_HOME/build-tools")


def _find_keytool() -> Path:
    javac_path = shutil.which("javac")
    if javac_path:
        candidate = Path(javac_path).parent / ("keytool.exe" if os.name == "nt" else "keytool")
        if candidate.exists():
            return candidate
    found = shutil.which("keytool")
    if found:
        return Path(found)
    raise RuntimeError("keytool not found alongside javac or in PATH")


def build_probe_apk(install: bool = False, device: str | None = None) -> Path:
    probe_src = ROOT_DIR / "tests" / "probe_apk"
    if not probe_src.is_dir():
        raise FileNotFoundError(f"probe APK source directory not found: {probe_src}")

    android_jar = _find_latest_sdk_platform_jar()
    bt_dir = _find_latest_build_tools_dir()
    llvm_bin = _get_ndk_llvm_bin()

    clang_name = "aarch64-linux-android26-clang++.cmd" if os.name == "nt" else "aarch64-linux-android26-clang++"
    d8_bin = bt_dir / ("d8.bat" if os.name == "nt" else "d8")
    aapt2_bin = bt_dir / ("aapt2.exe" if os.name == "nt" else "aapt2")
    zipalign_bin = bt_dir / ("zipalign.exe" if os.name == "nt" else "zipalign")
    apksigner_bin = bt_dir / ("apksigner.bat" if os.name == "nt" else "apksigner")

    work_dir = BUILD_DIR / "probe_apk"
    out_dir = OUTPUT_DIR / "probe"
    shutil.rmtree(work_dir, ignore_errors=True)
    classes_dir = work_dir / "classes"
    lib_out = work_dir / "lib" / "arm64-v8a" / "libprobe.so"
    classes_dir.mkdir(parents=True, exist_ok=True)
    lib_out.parent.mkdir(parents=True, exist_ok=True)
    out_dir.mkdir(parents=True, exist_ok=True)

    exec_cmd(
        [
            str(llvm_bin / clang_name),
            "-std=c++17",
            "-O2",
            "-shared",
            "-fPIC",
            "-static-libstdc++",
            str(probe_src / "jni" / "probe.cpp"),
            "-o",
            str(lib_out),
            "-lEGL",
            "-lGLESv3",
            "-lvulkan",
            "-landroid",
            "-llog",
        ]
    )

    java_files = sorted(str(p) for p in (probe_src / "src").rglob("*.java"))
    exec_cmd(["javac", "--release", "11", "-classpath", str(android_jar), "-d", str(classes_dir), *java_files])

    class_files = sorted(str(p) for p in classes_dir.rglob("*.class"))
    exec_cmd([str(d8_bin), "--min-api", "26", "--lib", str(android_jar), "--output", str(work_dir), *class_files])

    unsigned_apk = work_dir / "unsigned.apk"
    aligned_apk = work_dir / "aligned.apk"
    signed_apk = out_dir / "probe.apk"

    exec_cmd(
        [
            str(aapt2_bin),
            "link",
            "-o",
            str(unsigned_apk),
            "--manifest",
            str(probe_src / "AndroidManifest.xml"),
            "-I",
            str(android_jar),
            "--min-sdk-version",
            "26",
            "--target-sdk-version",
            "34",
            "--auto-add-overlay",
        ]
    )

    with zipfile.ZipFile(unsigned_apk, "a") as apk_zip:
        apk_zip.write(work_dir / "classes.dex", "classes.dex", compress_type=zipfile.ZIP_DEFLATED)
        apk_zip.write(lib_out, "lib/arm64-v8a/libprobe.so", compress_type=zipfile.ZIP_STORED)

    exec_cmd([str(zipalign_bin), "-p", "-f", "4", str(unsigned_apk), str(aligned_apk)])

    keystore = out_dir / "probe_debug.keystore"
    if not keystore.exists():
        user_debug_ks = Path.home() / ".android" / "debug.keystore"
        if user_debug_ks.exists():
            shutil.copy2(user_debug_ks, keystore)
        else:
            exec_cmd(
                [
                    str(_find_keytool()),
                    "-genkeypair",
                    "-v",
                    "-keystore",
                    str(keystore),
                    "-storepass",
                    "android",
                    "-alias",
                    "androiddebugkey",
                    "-keypass",
                    "android",
                    "-keyalg",
                    "RSA",
                    "-keysize",
                    "2048",
                    "-validity",
                    "10000",
                    "-dname",
                    "CN=Probe,O=Test,C=US",
                ]
            )

    exec_cmd(
        [
            str(apksigner_bin),
            "sign",
            "--ks",
            str(keystore),
            "--ks-pass",
            "pass:android",
            "--key-pass",
            "pass:android",
            "--out",
            str(signed_apk),
            str(aligned_apk),
        ]
    )
    print(f"* built probe APK: {signed_apk}")

    if install:
        try:
            exec_adb_cmd(["install", "-r", str(signed_apk)], device=device)
        except Exception:
            exec_adb_cmd(["push", str(signed_apk), "/data/local/tmp/probe.apk"], device=device)
            exec_adb_shell(
                "pm install -r /data/local/tmp/probe.apk && rm -f /data/local/tmp/probe.apk",
                device=device,
                root=True,
            )
    return signed_apk


def probe_cmd(args: Namespace):
    build_probe_apk(install=args.install, device=args.device)


def validate_package_integrity(module_path: Path):
    # ensure no test dumps or unapproved device binaries are packaged
    allowed_so_names = {f"lib{MODULE_ID}.so", "libshadowhook_nothing.so"}
    for root, _, fns in os.walk(module_path):
        for fn in fns:
            rel_p = str(Path(root, fn).relative_to(module_path)).replace("\\", "/")
            if "test_dumps" in rel_p or fn.endswith(".dump"):
                raise RuntimeError(f"forbidden test dump detected in module package: {rel_p}")
            if fn.endswith(".so") and fn not in allowed_so_names:
                raise RuntimeError(f"forbidden foreign shared library detected in module package: {rel_p}")


def build_zip(args: Namespace):
    build_type = BUILD_TYPE
    build_java_dex(force=args.force)
    for abi in SUPPORTED_ABIS:
        build_all(abi=abi, plat=PLATFORM, build_type=build_type, force=args.force)
    # build 32-bit shadowhook_nothing helper when armeabi-v7a is omitted from SUPPORTED_ABIS
    if "armeabi-v7a" not in SUPPORTED_ABIS:
        build_target("shadowhook_nothing", "armeabi-v7a", plat=PLATFORM, build_type=build_type)

    module_path = OUTPUT_DIR / "module" / BUILD_DIR_NAME
    module_template = ROOT_DIR / "template"
    shutil.rmtree(module_path, ignore_errors=True)
    Path(module_path).mkdir(parents=True, exist_ok=True)

    # prepare files
    def fix_crlf(p: Path):
        with Path(p).open(encoding="utf-8") as f:
            text = f.read()
            text = text.replace("\r", "").encode("utf-8")
        with Path(p).open("wb") as f:
            f.write(text)

    def expand_text_file(p: Path, expand: dict[str, str] | None = None):
        if not p.exists():
            return
        with Path(p).open(encoding="utf-8") as f:
            text = f.read()
            if expand:
                for k in expand:
                    v = expand[k]
                    text = text.replace(f"@{k}@", v)
                    text = text.replace(f"${{{k}}}", v)
        with Path(p).open("wb") as f:
            f.write(text.encode("utf-8"))

    shutil.copytree(module_template, module_path, dirs_exist_ok=True)
    shutil.copy(ROOT_DIR / "README.md", module_path / "README.md")

    for p, _, fns in module_path.walk():
        for fn in fns:
            fix_crlf(p / fn)
    expand_text_file(
        module_path / "module.prop",
        {
            "moduleId": MODULE_ID,
            "moduleName": MODULE_NAME,
            "versionName": f"{RELEASE_NAME} ({GIT_COMMIT_COUNT}-{GIT_COMMIT_HASH}-{build_type})",
            "versionCode": str(GIT_COMMIT_COUNT),
        },
    )
    script_vars = {
        "DEBUG": str(build_type == "debug"),
        "SONAME": MODULE_ID,
        "SUPPORTED_ABIS": " ".join(ABI_TO_MAGISK_ARCH[x] for x in SUPPORTED_ABIS),
    }
    expand_text_file(module_path / "customize.sh", script_vars)
    expand_text_file(module_path / "post-fs-data.sh", script_vars)
    expand_text_file(module_path / "service.sh", script_vars)
    expand_text_file(module_path / "uninstall.sh", script_vars)

    # filter empty lines and comments
    with Path(module_path / "sepolicy.rule").open(encoding="utf-8") as f:
        content = f.read()
    with Path(module_path / "sepolicy.rule").open("w", encoding="utf-8", newline="\n") as f:
        f.write(
            "\n".join(
                filter(
                    lambda x: not (x.strip().startswith("#") or x.strip() == ""),
                    content.split("\n"),
                )
            )
            + "\n"
        )

    # copy only expected target binaries to avoid packaging stale single-ABI build artifacts
    expected_artifacts: list[tuple[Path, Path]] = []
    for abi in SUPPORTED_ABIS:
        expected_artifacts.append(
            (LIB_OUTPUT_DIR / abi / f"lib{MODULE_ID}.so", module_path / "lib" / abi / f"lib{MODULE_ID}.so")
        )
        expected_artifacts.append(
            (
                LIB_OUTPUT_DIR / abi / "libshadowhook_nothing.so",
                module_path / "lib" / abi / "libshadowhook_nothing.so",
            )
        )
        expected_artifacts.append((BIN_OUTPUT_DIR / abi / "zctl", module_path / "bin" / abi / "zctl"))
    if "armeabi-v7a" not in SUPPORTED_ABIS:
        expected_artifacts.append(
            (
                LIB_OUTPUT_DIR / "armeabi-v7a" / "libshadowhook_nothing.so",
                module_path / "lib" / "armeabi-v7a" / "libshadowhook_nothing.so",
            )
        )
    for src_file, dst_file in expected_artifacts:
        if not src_file.exists():
            raise FileNotFoundError(f"expected native build artifact not found: {src_file}")
        dst_file.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(src_file, dst_file)
    validate_package_integrity(module_path)
    validate_elf_binaries(LIB_OUTPUT_DIR, SUPPORTED_ABIS)

    # build zip
    build_name = f"{MODULE_NAME}-{RELEASE_NAME}-{GIT_COMMIT_COUNT}-{GIT_COMMIT_HASH}-{build_type}"
    zip_file_name = f"{build_name}.zip".replace(" ", "-")
    output_path = RELEASE_DIR / zip_file_name
    Path(output_path.parent).mkdir(parents=True, exist_ok=True)

    with contextlib.suppress(FileNotFoundError):
        Path(output_path).unlink()

    with zipfile.ZipFile(output_path, "w", compression=zipfile.ZIP_DEFLATED) as out_zip:
        for p, dns, fns in module_path.walk():
            for dn in dns:
                d = p / dn
                rp = str(d.relative_to(module_path)).replace("\\", "/")
                out_zip.mkdir(rp)
            for fn in fns:
                f = p / fn
                rp = str(f.relative_to(module_path)).replace("\\", "/")
                s = sha256()
                with Path(f).open("rb") as fp, out_zip.open(rp, "w") as wf:
                    while data := fp.read(4096):
                        s.update(data)
                        wf.write(data)
                s = s.digest()
                with out_zip.open(rp + ".sha256", "w") as wf:
                    wf.write(s.hex().encode("utf-8"))

    print(f"* output {output_path}")

    if args.save_debug:
        symbols_name = f"{build_name}-symbols.zip".replace(" ", "-")
        symbols_out = ROOT_DIR / "symbols" / symbols_name
        Path(symbols_out.parent).mkdir(parents=True, exist_ok=True)
        with zipfile.ZipFile(symbols_out, "w", compression=zipfile.ZIP_DEFLATED) as out_zip:
            for p, dns, fns in UNSTRIPPED_OUTPUT_DIR.walk():
                for dn in dns:
                    d = p / dn
                    rp = str(d.relative_to(UNSTRIPPED_OUTPUT_DIR)).replace("\\", "/")
                    out_zip.mkdir(rp)
                for fn in fns:
                    f = p / fn
                    rp = str(f.relative_to(UNSTRIPPED_OUTPUT_DIR)).replace("\\", "/")
                    with Path(f).open("rb") as fp:
                        data = fp.read()
                    with out_zip.open(rp, "w") as wf:
                        wf.write(data)
        print(f"* symbols {symbols_out}")

    return output_path


def zip_cmd(args: Namespace):
    build_zip(args)


def flash(args: Namespace):
    if args.skip:
        candidates = list(RELEASE_DIR.glob(f"*-{BUILD_TYPE}.zip"))
        if not candidates:
            raise FileNotFoundError(f"no pre-built '*-{BUILD_TYPE}.zip' archive found in {RELEASE_DIR}")
        zip_file = max(candidates, key=os.path.getmtime)
    else:
        zip_file = build_zip(args)
    print("use zip file", zip_file)
    root = args.root
    if root is None:  # noqa: SIM108
        root = ""
    else:
        root = root.lower()
    name = Path(zip_file).name
    exec_adb_cmd(["push", str(zip_file), f"/data/local/tmp/{name}"], device=args.device)
    exec_adb_cmd(
        [
            "push",
            str(ROOT_DIR / "scripts/install_module.sh"),
            "/data/local/tmp/install_module.sh",
        ],
        device=args.device,
    )
    install_cmd = f"sh /data/local/tmp/install_module.sh /data/local/tmp/{name}"
    if root:
        install_cmd = f"{install_cmd} {root}"
    exec_adb_shell(
        install_cmd,
        device=args.device,
        root=True,
    )
    exec_adb_shell(
        f"rm /data/local/tmp/install_module.sh /data/local/tmp/{name}",
        device=args.device,
        root=True,
        ignore_error=True,
    )
    if args.reboot:
        exec_adb_shell(
            "svc power reboot || reboot",
            device=args.device,
            root=True,
            ignore_error=True,
        )


def main():
    ap = ArgumentParser(prog="build", description="")
    ap.add_argument("--ndk", dest="ndk", required=False, help="ndk")
    ap.add_argument("--version", dest="version", required=False, help="override release version")
    ap.add_argument("--save-debug", dest="save_debug", action="store_true")
    ap.add_argument("--force", dest="force", help="build without cache", action="store_true")
    ap.add_argument(
        "-t",
        dest="build_type",
        choices=BUILD_TYPE_CHOICES,
        default=BUILD_TYPE_CHOICES[0],
    )

    subps = ap.add_subparsers(required=True)

    build_args = subps.add_parser("build")
    build_args.add_argument("target", nargs="?")
    build_args.add_argument("-a", dest="abi", choices=ABI_CHOICES, default=DEFAULT_ABI)
    build_args.set_defaults(func=build_cmd)

    config_args = subps.add_parser("config")
    config_args.set_defaults(func=config_cmd)
    config_args.add_argument("-a", dest="abi", choices=ABI_CHOICES, default=DEFAULT_ABI)

    deploy_args = subps.add_parser("deploy")
    deploy_args.add_argument("target")
    deploy_args.set_defaults(func=deploy_cmd)
    deploy_args.add_argument("-s", dest="device", required=False)
    deploy_args.add_argument("-a", dest="abi", choices=ABI_CHOICES, default=None)
    deploy_args.add_argument("-d", dest="dest", default="/data/local/tmp")

    clean_args = subps.add_parser("clean")
    clean_args.add_argument("-a", "--abi", default=None)
    clean_args.set_defaults(func=clean_cmd)

    zip_args = subps.add_parser("zip")
    zip_args.set_defaults(func=zip_cmd)

    dex_args = subps.add_parser("dex")
    dex_args.set_defaults(func=dex_cmd)

    flash_args = subps.add_parser("flash")
    flash_args.add_argument("-s", "--device", dest="device", required=False)
    flash_args.add_argument("--root", dest="root", required=False)
    flash_args.add_argument("-r", "--reboot", dest="reboot", action="store_true")
    flash_args.add_argument("--skip", dest="skip", action="store_true")
    flash_args.set_defaults(func=flash)

    check_elf_args = subps.add_parser("check-elf")
    check_elf_args.add_argument("-a", "--abi", dest="abi", choices=ABI_CHOICES, default=None)
    check_elf_args.set_defaults(func=check_elf_cmd)

    check_hooks_args = subps.add_parser("check-hooks")
    check_hooks_args.add_argument("--libs-dir", dest="libs_dir", default="test_dumps/libs")
    check_hooks_args.set_defaults(func=check_hooks_cmd)

    probe_args = subps.add_parser("probe")
    probe_args.add_argument("-s", "--device", dest="device", required=False)
    probe_args.add_argument("--install", dest="install", action="store_true")
    probe_args.set_defaults(func=probe_cmd)

    args = ap.parse_args(sys.argv[1:])
    initialize(args)
    args.func(args)


if __name__ == "__main__":
    main()
