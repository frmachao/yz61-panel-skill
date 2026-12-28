"""Offline cross-host toolchain selection tests."""
import importlib.util
from pathlib import Path
import subprocess
import sys
import unittest

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
from host_platform import host_ids


def load(name):
    spec = importlib.util.spec_from_file_location(name, ROOT / "tools" / f"{name}.py")
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


class BuildHosts(unittest.TestCase):
    def test_platform_mappings(self):
        cases = [
            ("Darwin", "arm64", ("darwin", "arm64", "aarch64-macos")),
            ("Darwin", "x86_64", ("darwin", "amd64", "x86_64-macos")),
            ("Linux", "aarch64", ("linux", "arm64", "aarch64-linux")),
            ("Linux", "x86_64", ("linux", "amd64", "x86_64-linux")),
        ]
        go = load("bootstrap-host")
        zig = load("native-deps")
        for system, arch, expected in cases:
            with self.subTest(system=system, arch=arch):
                self.assertEqual(host_ids(system, arch), expected)
                self.assertRegex(go.SHA256[expected[:2]], r"^[0-9a-f]{64}$")
                self.assertRegex(zig.ZIG_SHA[expected[2]], r"^[0-9a-f]{64}$")
        self.assertEqual(host_ids("Linux", "arm64"), cases[2][2])
        self.assertEqual(host_ids("Linux", "AMD64"), cases[3][2])
        with self.assertRaises(RuntimeError):
            host_ids("Windows", "AMD64")
        with self.assertRaises(RuntimeError):
            host_ids("Linux", "riscv64")

    def test_cmake_mapping(self):
        # CMake script mode can exercise its host mapping without installing
        # any foreign compiler. The actual build still runs native tools.
        import tempfile
        for system, arch in (("Darwin", "arm64"), ("Darwin", "x86_64"),
                             ("Linux", "aarch64"), ("Linux", "x86_64")):
            with self.subTest(system=system, arch=arch), tempfile.TemporaryDirectory() as directory:
                script = Path(directory) / "mapping.cmake"
                script.write_text(
                    f'set(CMAKE_HOST_SYSTEM_NAME "{system}")\n'
                    f'set(CMAKE_HOST_SYSTEM_PROCESSOR "{arch}")\n'
                    f'include("{ROOT / "native/mips-toolchain.cmake"}")\n'
                    'message(STATUS "ZIG=${ZIG}")\n'
                    'message(STATUS "TARGET=${CMAKE_C_COMPILER_ARG1}")\n'
                )
                output = subprocess.check_output(["cmake", "-P", str(script)], text=True)
                self.assertIn(f"/.tools/zig-{host_ids(system, arch)[2]}-0.14.1/zig", output)
                self.assertIn("-target mipsel-linux-musleabi -mcpu=mips32r2", output)
                self.assertNotIn("musleabihf", output)


if __name__ == "__main__":
    unittest.main()
