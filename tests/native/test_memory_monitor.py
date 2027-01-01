from pathlib import Path
import subprocess

from native_test import find_cxx


ROOT = Path(__file__).resolve().parents[2]
STUBS = ROOT / "tests/native/memory_monitor_stubs"


def test_memory_monitor(tmp_path):
    cxx = find_cxx()
    binary = tmp_path / "test_memory_monitor"
    cmd = [
        cxx,
        "-std=c++17",
        "-Wall",
        "-Wextra",
        "-Werror",
        # The production heap API uses size_t; host stubs are 64-bit.
        "-Wno-error=format",
        "-pedantic",
        "-DMEMORY_INSTRUMENTATION_ENABLED",
        f"-I{STUBS}",
        f"-I{ROOT / 'lib/microreticulum-shim'}",
        str(ROOT / "lib/microreticulum-shim/Instrumentation/MemoryMonitor.cpp"),
        str(ROOT / "tests/native/test_memory_monitor.cpp"),
        "-o",
        str(binary),
    ]
    compiled = subprocess.run(cmd, capture_output=True, text=True, timeout=30)
    assert compiled.returncode == 0, compiled.stdout + compiled.stderr

    ran = subprocess.run([str(binary)], capture_output=True, text=True, timeout=30)
    assert ran.returncode == 0, ran.stdout + ran.stderr
    assert "5 passed, 0 failed" in ran.stdout
