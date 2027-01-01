"""Compile and run bounded chat window tests with ASan/UBSan."""
from pathlib import Path

from native_test import compile_and_run

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]


def test_chat_window(tmp_path):
    ran = compile_and_run(
        tmp_path,
        name="test_chat_window",
        sources=[HERE / "test_chat_window.cpp"],
        include_dirs=[ROOT / "lib/tdeck_ui/UI/LXMF"],
        sanitize=True,
        timeout=60,
    )
    assert "0 failed" in ran.stdout
