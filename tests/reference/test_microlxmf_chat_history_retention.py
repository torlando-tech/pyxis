"""Build and run the real microLXMF chat-history retention regression."""

from __future__ import annotations

import os
from pathlib import Path
import subprocess

import pytest

ROOT = Path(__file__).resolve().parents[2]
DEFAULT_MICROLXMF = ROOT / ".pio" / "libdeps" / "tdeck" / "microLXMF"


def test_pinned_microlxmf_chat_history_retention(tmp_path):
    if os.environ.get("PYXIS_RUN_MICROLXMF_NATIVE") != "1":
        pytest.skip("set PYXIS_RUN_MICROLXMF_NATIVE=1 for the dependency-level test")

    microlxmf = Path(os.environ.get("PYXIS_MICROLXMF_SRC", DEFAULT_MICROLXMF))
    bridge = microlxmf / "conformance-bridge"
    source = microlxmf / "src"
    if not (source / "LXMF" / "LXMessage.cpp").is_file():
        pytest.fail(f"pinned microLXMF source is unavailable at {microlxmf}")

    # The bridge's legacy native fetch lacks <cstdint>. Use the already
    # attested firmware-pinned source instead of changing any dependency pin.
    default_microreticulum = ROOT / ".ci" / "microReticulum"
    if not default_microreticulum.is_dir():
        default_microreticulum = ROOT / ".pio" / "libdeps" / "tdeck" / "microReticulum"
    microreticulum = Path(
        os.environ.get("PYXIS_MICRORETICULUM_SRC", default_microreticulum)
    )
    if not (microreticulum / "CMakeLists.txt").is_file():
        pytest.fail(f"native microReticulum source is unavailable at {microreticulum}")

    expected = "82d2e54d721d9e4ce3ffc0049d9996aa5632390a"
    actual = subprocess.run(
        ["git", "-C", str(microlxmf), "rev-parse", "HEAD"],
        capture_output=True,
        text=True,
        check=True,
    ).stdout.strip()
    assert actual == expected

    build = tmp_path / "build"
    configure = subprocess.run(
        [
            "cmake",
            "-S",
            str(ROOT / "tests" / "microlxmf"),
            "-B",
            str(build),
            f"-DMICROLXMF_BRIDGE_DIR={bridge}",
            f"-DMICROLXMF_SRC={source}",
            f"-DPYXIS_ROOT={ROOT}",
            f"-DFETCHCONTENT_SOURCE_DIR_MICRORETICULUM={microreticulum}",
            "-DCMAKE_BUILD_TYPE=Debug",
        ],
        capture_output=True,
        text=True,
        timeout=300,
    )
    assert configure.returncode == 0, configure.stdout + configure.stderr

    compiled = subprocess.run(
        [
            "cmake",
            "--build",
            str(build),
            "--target",
            "test_chat_history_retention",
            "-j2",
        ],
        capture_output=True,
        text=True,
        timeout=600,
    )
    assert compiled.returncode == 0, compiled.stdout + compiled.stderr

    binary = build / "test_chat_history_retention"
    ran = subprocess.run(
        [str(binary)],
        capture_output=True,
        text=True,
        timeout=120,
        env={
            **os.environ,
            "ASAN_OPTIONS": "detect_leaks=1:halt_on_error=1",
            "UBSAN_OPTIONS": "halt_on_error=1:print_stacktrace=1",
        },
    )
    output = ran.stdout + ran.stderr
    assert ran.returncode == 0, output
    assert "real-store retention: arrivals=1000" in output
    assert "chat history retention: real MessageStore test passed" in output
