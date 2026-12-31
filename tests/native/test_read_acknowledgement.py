"""Compile and run portable read-boundary validation tests."""
from pathlib import Path

from native_test import compile_and_run

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]


def test_read_acknowledgement(tmp_path):
    ran = compile_and_run(
        tmp_path,
        name="test_read_acknowledgement",
        sources=[HERE / "test_read_acknowledgement.cpp"],
        include_dirs=[ROOT / "lib/tdeck_ui/UI/LXMF", HERE],
        sanitize=True,
        timeout=60,
    )
    assert "0 failed" in ran.stdout
