import os
import tempfile
import unittest
from argparse import Namespace
from pathlib import Path
from unittest.mock import patch

import build


class TestBuildScript(unittest.TestCase):
    def test_resolve_release_version(self):
        with patch.dict(os.environ, {}, clear=False):
            os.environ.pop("RELEASE_VERSION", None)
            self.assertEqual(build._resolve_release_version(None), build.VER_NAME)
            self.assertEqual(build._resolve_release_version("v1.2.3"), "1.2.3")
            self.assertEqual(build._resolve_release_version("v1.2.3-rc.1"), "1.2.3-rc.1")
            self.assertEqual(build._resolve_release_version("2.0.0"), "2.0.0")
            self.assertEqual(build._resolve_release_version("  "), build.VER_NAME)

        with patch.dict(os.environ, {"RELEASE_VERSION": "v1.5.0-beta.2"}, clear=False):
            self.assertEqual(build._resolve_release_version(None), "1.5.0-beta.2")
            self.assertEqual(build._resolve_release_version("v1.6.0"), "1.6.0")

    def test_parse_version_tuple_numeric_ordering(self):
        platforms = ["android-9", "android-35", "android-26", "android-10"]
        ordered = sorted(platforms, key=build._parse_version_tuple, reverse=True)
        self.assertEqual(ordered, ["android-35", "android-26", "android-10", "android-9"])

        tools = ["9.0.0", "35.0.0", "34.0.0", "35.0.1"]
        ordered_tools = sorted(tools, key=build._parse_version_tuple, reverse=True)
        self.assertEqual(ordered_tools, ["35.0.1", "35.0.0", "34.0.0", "9.0.0"])

    def test_deploy_cmd_passes_raw_build_type(self):
        args = Namespace(target="zctl", device=None, abi="arm64", dest="/data/local/tmp", build_type="release")
        with patch.object(build, "deploy") as mock_deploy:
            build.deploy_cmd(args)
            mock_deploy.assert_called_once_with(
                "zctl",
                None,
                abi="arm64-v8a",
                dest="/data/local/tmp",
                build_type="release",
            )

    def test_clean_cmd_maps_abi_and_uses_lowercase_build_type(self):
        with tempfile.TemporaryDirectory() as tmp:
            build_dir = Path(tmp)
            target_dir = build_dir / "debug" / "arm64-v8a"
            untouched_dir = build_dir / "release" / "arm64-v8a"
            target_dir.mkdir(parents=True)
            untouched_dir.mkdir(parents=True)

            args = Namespace(abi="arm64", build_type="debug")
            with patch.object(build, "BUILD_DIR", build_dir, create=True):
                build.clean_cmd(args)

            self.assertFalse(target_dir.exists())
            self.assertTrue(untouched_dir.exists())

    def test_flash_forwards_root_argument(self):
        with tempfile.TemporaryDirectory() as tmp:
            fake_zip = Path(tmp) / "fake-debug.zip"
            fake_zip.write_bytes(b"zip")
            args = Namespace(skip=False, device="SER123", root="ksu", reboot=False, force=False)
            with (
                patch.object(build, "ROOT_DIR", Path(tmp), create=True),
                patch.object(build, "build_zip", return_value=fake_zip),
                patch.object(build, "exec_adb_cmd"),
                patch.object(build, "exec_adb_shell") as mock_shell,
            ):
                build.flash(args)
                first_shell_cmd = mock_shell.call_args_list[0].args[0]
                self.assertIn("install_module.sh /data/local/tmp/fake-debug.zip ksu", first_shell_cmd)

    def test_validate_package_integrity(self):
        with tempfile.TemporaryDirectory() as tmp:
            mod = Path(tmp)
            (mod / "lib" / "arm64-v8a").mkdir(parents=True)
            (mod / "lib" / "arm64-v8a" / "libzygisk_throttler.so").write_bytes(b"ok")
            (mod / "lib" / "arm64-v8a" / "libshadowhook_nothing.so").write_bytes(b"ok")
            build.validate_package_integrity(mod)

            foreign = mod / "lib" / "arm64-v8a" / "libEGL.so"
            foreign.write_bytes(b"bad")
            with self.assertRaises(RuntimeError):
                build.validate_package_integrity(mod)
            foreign.unlink()

            dump = mod / "crash.dump"
            dump.write_bytes(b"bad")
            with self.assertRaises(RuntimeError):
                build.validate_package_integrity(mod)

    def test_build_target_returns_library_or_binary_path(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            with (
                patch.object(build, "BUILD_DIR", root / "build", create=True),
                patch.object(build, "BUILD_DIR_NAME", "release", create=True),
                patch.object(build, "BIN_OUTPUT_DIR", root / "bin", create=True),
                patch.object(build, "LIB_OUTPUT_DIR", root / "lib", create=True),
                patch.object(build, "config"),
                patch.object(build, "exec_cmd"),
            ):
                exe_path = build.build_target("zctl", "arm64-v8a", "android-26", build_type="release")
                so_path = build.build_target("shadowhook_nothing", "armeabi-v7a", "android-26", build_type="release")
                self.assertEqual(exe_path, root / "bin" / "arm64-v8a" / "zctl")
                self.assertEqual(so_path, root / "lib" / "armeabi-v7a" / "libshadowhook_nothing.so")

    def test_flash_skip_raises_when_release_dir_empty(self):
        with tempfile.TemporaryDirectory() as tmp:
            args = Namespace(skip=True, device=None, root=None, reboot=False, force=False)
            with (
                patch.object(build, "RELEASE_DIR", Path(tmp), create=True),
                patch.object(build, "BUILD_TYPE", "release"),
                self.assertRaises(FileNotFoundError),
            ):
                build.flash(args)

    def test_exec_adb_shell_escapes_single_quotes(self):
        with patch.object(build, "exec_cmd") as mock_exec:
            build.exec_adb_shell("echo 'hi'", device="SER1", root=True)
            cmd = mock_exec.call_args.args[0]
            self.assertEqual(cmd, ["adb", "-s", "SER1", "shell", "exec su -c 'echo '\"'\"'hi'\"'\"''"])

    def test_dex_header_matches_source_sha256(self):
        with tempfile.TemporaryDirectory() as tmp:
            java_src = Path(tmp) / "Demo.java"
            header = Path(tmp) / "demo_dex.hpp"
            java_src.write_text("class Demo {}\n", encoding="utf-8")
            src_hash = build._file_sha256(java_src)
            header.write_text(f"// auto-generated\n// source-sha256: {src_hash}\n", encoding="utf-8")
            self.assertTrue(build._dex_header_matches_source(java_src, header))

            java_src.write_text("class Demo { int x; }\n", encoding="utf-8")
            self.assertFalse(build._dex_header_matches_source(java_src, header))

    def test_validate_elf_binaries_passes_and_rejects_violations(self):
        with tempfile.TemporaryDirectory() as tmp:
            lib_dir = Path(tmp) / "lib"
            arm64 = lib_dir / "arm64-v8a"
            arm64.mkdir(parents=True)
            (arm64 / "libzygisk_throttler.so").write_bytes(b"elf")
            (arm64 / "libshadowhook_nothing.so").write_bytes(b"elf")
            fake_bin = Path(tmp) / "bin"

            good_dyn = (
                "  0x0000000000000001 (NEEDED) Shared library: [liblog.so]\n"
                "  0x0000000000000001 (NEEDED) Shared library: [libc.so]\n"
            )
            good_nm = "                 U __android_log_print\n                 U dlopen\n"
            good_phdr = (
                "  LOAD 0x000000 0x0 0x0 0x1d2 0x1d2 R 0x4000\n"
                "  LOAD 0x0001d8 0x41d8 0x41d8 0x90 0xe28 RW 0x4000\n"
            )

            with patch.object(build, "exec_out", side_effect=[good_dyn, good_nm, good_phdr]):
                build.validate_elf_binaries(lib_dir, ["arm64-v8a"], llvm_bin=fake_bin)

            bad_dyn = good_dyn + "  0x0000000000000001 (NEEDED) Shared library: [libEGL.so]\n"
            with (
                patch.object(build, "exec_out", side_effect=[bad_dyn, good_nm, good_phdr]),
                self.assertRaises(RuntimeError) as ctx,
            ):
                build.validate_elf_binaries(lib_dir, ["arm64-v8a"], llvm_bin=fake_bin)
            self.assertIn("libEGL.so", str(ctx.exception))

            bad_nm = good_nm + "                 U __cxa_thread_atexit_impl@LIBC\n"
            with (
                patch.object(build, "exec_out", side_effect=[good_dyn, bad_nm, good_phdr]),
                self.assertRaises(RuntimeError) as ctx,
            ):
                build.validate_elf_binaries(lib_dir, ["arm64-v8a"], llvm_bin=fake_bin)
            self.assertIn("__cxa_thread_atexit_impl", str(ctx.exception))

            bad_phdr = "  LOAD 0x000000 0x0 0x0 0x1d2 0x1d2 R 0x1000\n"
            with (
                patch.object(build, "exec_out", side_effect=[good_dyn, good_nm, bad_phdr]),
                self.assertRaises(RuntimeError) as ctx,
            ):
                build.validate_elf_binaries(lib_dir, ["arm64-v8a"], llvm_bin=fake_bin)
            self.assertIn("0x1000", str(ctx.exception))

    def test_check_hooks_against_dumps(self):
        with tempfile.TemporaryDirectory() as tmp:
            missing_dir = Path(tmp) / "does_not_exist"
            self.assertTrue(build.check_hooks_against_dumps(missing_dir, llvm_bin=Path(tmp)))

            snap = Path(tmp) / "libs" / "dev1" / "lib64"
            snap.mkdir(parents=True)
            for lib_name in build.HOOKED_SYMBOLS:
                (snap / lib_name).write_bytes(b"elf")

            def fake_nm(cmd: list[str]) -> str:
                so_name = Path(cmd[-1]).name
                syms = build.HOOKED_SYMBOLS[so_name]
                return "\n".join(f"0000000000001000 T {s}@@VER" for s in syms)

            with patch.object(build, "exec_out", side_effect=fake_nm):
                self.assertTrue(build.check_hooks_against_dumps(Path(tmp) / "libs", llvm_bin=Path(tmp)))

            def fake_nm_missing(cmd: list[str]) -> str:
                so_name = Path(cmd[-1]).name
                syms = build.HOOKED_SYMBOLS[so_name]
                if so_name == "libandroid.so":
                    syms = [s for s in syms if s != "ANativeWindow_fromSurface"]
                return "\n".join(f"0000000000001000 T {s}" for s in syms)

            with (
                patch.object(build, "exec_out", side_effect=fake_nm_missing),
                self.assertRaises(RuntimeError) as ctx,
            ):
                build.check_hooks_against_dumps(Path(tmp) / "libs", llvm_bin=Path(tmp))
            self.assertIn("ANativeWindow_fromSurface", str(ctx.exception))


if __name__ == "__main__":
    unittest.main()
