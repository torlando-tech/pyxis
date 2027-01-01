"""Compile and execute the portable LVGL watchdog registration test."""

from pathlib import Path

from native_test import compile_and_run


HERE = Path(__file__).resolve().parent


def test_lvgl_watchdog_registration(tmp_path):
    result = compile_and_run(
        tmp_path,
        name="lvgl_watchdog",
        sources=[HERE / "test_lvgl_watchdog.cpp"],
        include_dirs=[HERE / "lvgl_watchdog_stubs"],
    )
    assert "12 passed, 0 failed" in result.stdout
