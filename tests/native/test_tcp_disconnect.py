"""Compile and run the TCP disconnect frame-drain regression."""

from pathlib import Path
import shutil
import subprocess

import pytest


HERE = Path(__file__).resolve().parent
TCP_STUBS = HERE / "tcp_disconnect"
TEST_SOURCE = HERE / "test_tcp_disconnect.cpp"


def test_tcp_disconnect_drains_complete_frames(tmp_path):
    cxx = shutil.which("clang++") or shutil.which("g++")
    if not cxx:
        pytest.skip("no C++ compiler found")
    binary = tmp_path / "test_tcp_disconnect"
    cmd = [
        cxx,
        "-std=c++17",
        "-Wall",
        "-Wextra",
        "-Werror",
        "-Wno-unused-but-set-variable",
        "-pedantic",
        f"-I{TCP_STUBS}",
        f"-I{HERE}",
        str(TEST_SOURCE),
        "-o",
        str(binary),
    ]
    compiled = subprocess.run(cmd, capture_output=True, text=True, timeout=30)
    assert compiled.returncode == 0, compiled.stdout + compiled.stderr
    ran = subprocess.run([str(binary)], capture_output=True, text=True, timeout=10)
    assert ran.returncode == 0, ran.stdout + ran.stderr
    assert "19 passed, 0 failed" in ran.stdout
