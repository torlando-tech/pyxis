from pathlib import Path

from native_test import compile_and_run


HERE = Path(__file__).resolve().parent


def test_stack_telemetry(tmp_path: Path) -> None:
    result = compile_and_run(
        tmp_path,
        name="test_stack_telemetry",
        sources=[HERE / "test_stack_telemetry.cpp"],
        include_dirs=[],
    )
    assert result.stdout.strip().endswith("28 passed, 0 failed"), result.stdout + result.stderr
