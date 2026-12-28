from pathlib import Path
import subprocess

from native_test import find_cxx


HERE = Path(__file__).resolve().parent
ROOT = HERE.parent.parent
SHIM = HERE / "stack_monitor_shim"
SOURCE = HERE / "test_memory_monitor.cpp"
PRODUCTION = ROOT / "lib/microreticulum-shim/Instrumentation/MemoryMonitor.cpp"


def test_memory_monitor_shared_sample(tmp_path: Path) -> None:
    binary = tmp_path / "test_memory_monitor"
    command = [
        find_cxx(),
        "-std=c++17",
        "-DMEMORY_INSTRUMENTATION_ENABLED",
        "-Wall",
        "-Wextra",
        "-Werror",
        "-Wno-format",
        "-pedantic",
        f"-I{SHIM}",
        f"-I{ROOT / 'lib/microreticulum-shim'}",
        str(SOURCE),
        str(PRODUCTION),
        "-o",
        str(binary),
    ]
    compiled = subprocess.run(command, capture_output=True, text=True, timeout=30)
    assert compiled.returncode == 0, compiled.stdout + compiled.stderr
    ran = subprocess.run([str(binary)], capture_output=True, text=True, timeout=30)
    assert ran.returncode == 0, ran.stdout + ran.stderr
    assert ran.stdout.strip() == "3 passed, 0 failed", ran.stdout + ran.stderr
