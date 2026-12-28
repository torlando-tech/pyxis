from pathlib import Path

from native_test import compile_and_run


ROOT = Path(__file__).resolve().parents[2]


def test_stack_telemetry(tmp_path):
    result = compile_and_run(
        tmp_path,
        name="stack_telemetry",
        sources=[ROOT / "tests/native/test_stack_telemetry.cpp"],
        include_dirs=[],
    )
    assert "4 passed, 0 failed" in result.stdout
