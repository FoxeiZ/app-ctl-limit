import tempfile
import unittest
from argparse import Namespace
from pathlib import Path
from unittest.mock import patch

import build


class TestBuildScript(unittest.TestCase):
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


if __name__ == "__main__":
    unittest.main()
