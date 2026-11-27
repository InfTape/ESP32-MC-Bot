"""Compiles and runs the pure C++20 unit test suite on the host."""

from __future__ import annotations

import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]
CPP_SOURCES = (
    "tests/cpp_unit_tests.cpp",
    "main/protocol/mc_wire.cpp",
    "main/protocol/chunk_palette.cpp",
    "main/protocol/entity_tracker.cpp",
    "main/protocol/slot_reader.cpp",
    "main/protocol/text_component.cpp",
)


def _wsl_path(win_path: Path) -> str:
    drive = win_path.drive.rstrip(":").lower()
    tail = win_path.as_posix().split(":/", 1)[1]
    return f"/mnt/{drive}/{tail}"


class CppCoreUnitTest(unittest.TestCase):
    def test_pure_cpp20_modules(self) -> None:
        sources = [ROOT / rel for rel in CPP_SOURCES]
        include_dir = ROOT / "main"

        for compiler in ("g++", "clang++"):
            exe = shutil.which(compiler)
            if not exe:
                continue
            with tempfile.TemporaryDirectory() as tmp:
                binary = Path(tmp) / ("cpp_unit_tests.exe" if os.name == "nt" else "cpp_unit_tests")
                cmd = [
                    exe, "-std=c++20", "-O2", "-Wall", "-Wextra", "-Werror",
                    "-I", str(include_dir),
                    *map(str, sources),
                    "-o", str(binary),
                ]
                probe = subprocess.run(cmd, capture_output=True, text=True)
                if probe.returncode == 0:
                    run = subprocess.run([str(binary)], capture_output=True, text=True, check=True)
                    self.assertIn("PASS:", run.stdout)
                    return

        if os.name == "nt" and shutil.which("wsl"):
            wsl_root = _wsl_path(ROOT)
            wsl_sources = " ".join(f"'{wsl_root}/{rel}'" for rel in CPP_SOURCES)
            script = (
                "set -e; tmp=$(mktemp -d); trap 'rm -rf \"$tmp\"' EXIT; "
                f"g++ -std=c++20 -O2 -Wall -Wextra -Werror -I '{wsl_root}/main' "
                f"{wsl_sources} -o \"$tmp/cpp_unit_tests\"; "
                "\"$tmp/cpp_unit_tests\""
            )
            run = subprocess.run(["wsl", "--", "bash", "-lc", script], capture_output=True, text=True)
            if run.returncode != 0:
                self.fail(f"WSL g++ C++20 unit tests failed:\n{run.stdout}\n{run.stderr}")
            self.assertIn("PASS:", run.stdout)
            return

        self.skipTest("No usable host C++20 compiler (g++/clang++/WSL g++) found")


if __name__ == "__main__":
    unittest.main()
