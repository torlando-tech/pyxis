"""Contract checks for the Linux CI discovery jobs."""

from __future__ import annotations

from pathlib import Path
import re

import yaml

ROOT = Path(__file__).resolve().parents[2]
WORKFLOW = yaml.safe_load((ROOT / ".github/workflows/test.yml").read_text())
JOBS = WORKFLOW["jobs"]
SIDEBAND_MATRIX = (
    "tests/reference/test_sideband_location_vectors.py::"
    "test_fixture_has_required_protocol_matrix_and_schema"
)


def _run_text(job_id: str) -> str:
    return "\n".join(
        " ".join(step.get("run", "").replace("\\\n", " ").split())
        for step in JOBS[job_id]["steps"]
    )


def test_linux_pytest_runs_tools_and_only_offline_sideband_matrix():
    run = _run_text("pyxis-pytest")
    assert (
        "python3 -m pytest -q -rs tests/tools " + SIDEBAND_MATRIX
    ) in run
    assert run.count("tests/reference/test_sideband_location_vectors.py") == 1
    assert "SIDEBAND_SRC=" not in run
    assert "command -v \"$tool\"" in run
    assert "command -v clang++" in run
    assert "command -v g++" in run
    assert "grep -q 'SKIPPED'" in run


def test_microlxmf_job_uses_platformio_pin_and_rejects_skips():
    platformio = (ROOT / "platformio.ini").read_text()
    pin = re.search(
        r"https://github\.com/torlando-tech/microLXMF\.git#([0-9a-f]{40})",
        platformio,
    ).group(1)
    checkout = next(
        step
        for step in JOBS["microlxmf-native"]["steps"]
        if step.get("with", {}).get("repository") == "torlando-tech/microLXMF"
    )
    assert checkout["with"]["ref"] == pin
    assert checkout["with"]["path"] == ".ci/microLXMF"
    microreticulum_pin = re.search(
        r"https://github\.com/torlando-tech/microReticulum\.git#([0-9a-f]{40})",
        platformio,
    ).group(1)
    microreticulum_checkout = next(
        step
        for step in JOBS["microlxmf-native"]["steps"]
        if step.get("with", {}).get("repository") == "torlando-tech/microReticulum"
    )
    assert microreticulum_checkout["with"]["ref"] == microreticulum_pin
    assert microreticulum_checkout["with"]["path"] == ".ci/microReticulum"

    verify = next(
        step
        for step in JOBS["microlxmf-native"]["steps"]
        if step.get("name") == "Verify pinned source and bridge prerequisites"
    )
    assert verify["env"]["PYXIS_MICROLXMF_SRC"].endswith("/.ci/microLXMF")
    assert verify["env"]["PYXIS_MICRORETICULUM_SRC"].endswith("/.ci/microReticulum")
    assert "conformance-bridge/CMakeLists.txt" in verify["run"]
    assert "src/LXMF/LXMessage.cpp" in verify["run"]
    assert "command -v \"$tool\"" in verify["run"]

    run_step = next(
        step
        for step in JOBS["microlxmf-native"]["steps"]
        if step.get("name") == "Run pinned microLXMF native test"
    )
    assert run_step["env"]["PYXIS_MICROLXMF_SRC"].endswith("/.ci/microLXMF")
    assert run_step["env"]["PYXIS_MICRORETICULUM_SRC"].endswith("/.ci/microReticulum")
    run = _run_text("microlxmf-native")
    assert (
        "PYXIS_RUN_MICROLXMF_NATIVE=1 python3 -m pytest -q -rs "
        "tests/reference/test_microlxmf_telemetry_field.py"
    ) in run
    assert "grep -q 'SKIPPED'" in run

    receive_step = next(
        step
        for step in JOBS["microlxmf-native"]["steps"]
        if step.get("name") == "Run pinned microLXMF receive test"
    )
    assert receive_step["env"]["PYXIS_MICROLXMF_SRC"].endswith("/.ci/microLXMF")
    assert receive_step["env"]["PYXIS_MICRORETICULUM_SRC"].endswith("/.ci/microReticulum")
    assert "tests/reference/test_microlxmf_receive.py" in receive_step["run"]
    assert "microlxmf-receive-pytest.log" in receive_step["run"]
    assert "grep -q 'SKIPPED'" in receive_step["run"]


def test_existing_real_peer_and_native17_jobs_remain():
    pyxis_steps = JOBS["pyxis-pytest"]["steps"]
    assert "Build NomadNet real-peer client" in {
        step.get("name") for step in pyxis_steps
    }
    assert "cmake --build build/nomadnet-x86-flow --parallel" in _run_text(
        "pyxis-pytest"
    )
    assert "microreticulum-native" in JOBS
    native17 = _run_text("microreticulum-native")
    for suite in (
        "test_os",
        "test_bytes",
        "test_msgpack",
        "test_crypto",
        "test_filesystem",
        "test_objects",
        "test_general",
        "test_reference",
        "test_example",
        "test_collections",
        "test_interop",
    ):
        assert f"pio test -e native17 -f {suite}" in native17
