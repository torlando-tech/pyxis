"""Keep every microReticulum checkout on the gitlink's exact commit.

The gitlink is the source of truth for the recursive checkout.  The other
locations are independent declarations used by PlatformIO, the release audit,
CI, and the native x86 flow; each one must contain exactly one full SHA.
"""

from __future__ import annotations

import re
import subprocess
from pathlib import Path

import pytest


ROOT = Path(__file__).resolve().parents[2]
SUBMODULE_PATH = "deps/microReticulum"
PIN = "9dd3fa664792d23d6941985edc70aea05b77dcbc"
OTHER_PIN = "1" * 40
THIRD_PIN = "2" * 40
SHA = re.compile(r"[0-9a-f]{40}")

PLATFORMIO = "platformio.ini"
GITLINK = "gitlink"
SUBMODULE = "checked-out submodule"
AUDIT = "tools/audit_release_build.py"
WORKFLOW = ".github/workflows/test.yml"
CMAKE = "tests/native/nomadnet_x86_flow/CMakeLists.txt"
RUN_FLOW = "tests/native/nomadnet_x86_flow/run_flow.py"
LOCATIONS = (PLATFORMIO, GITLINK, SUBMODULE, AUDIT, WORKFLOW, CMAKE, RUN_FLOW)

# These patterns intentionally return lists: converting them to sets would hide
# duplicate declarations, which is one of the drift modes this test protects.
FILE_PATTERNS = {
    PLATFORMIO: re.compile(
        r"(?m)^[ \t]*https?://\S*microReticulum\.git#([^\s;]+)"
    ),
    AUDIT: re.compile(
        r"(?m)^[ \t]*\"microReticulum\"[ \t]*:[ \t]*\"([^\"]+)\""
    ),
    CMAKE: re.compile(
        r"(?m)^[ \t]*set[ \t]*\([ \t]*PYXIS_MANIFEST_MICRORETICULUM[ \t]+"
        r"\"([^\"]+)\"[ \t]*\)"
    ),
    RUN_FLOW: re.compile(
        r"(?m)^[ \t]*MANIFEST_MICRORETICULUM[ \t]*=[ \t]*"
        r"[\"']([^\"']+)[\"']"
    ),
}

FILE_LOCATIONS = (PLATFORMIO, AUDIT, WORKFLOW, CMAKE, RUN_FLOW)
WORKFLOW_STEP = re.compile(r"(?m)^[ \t]*-[ \t]+(?:name|uses):")
WORKFLOW_JOB = re.compile(r"(?m)^  ([A-Za-z0-9_.-]+):[ \t]*$")
WORKFLOW_REPOSITORY = re.compile(
    r"(?m)^[ \t]*repository:[ \t]*torlando-tech/microReticulum[ \t]*$"
)
WORKFLOW_REF = re.compile(
    r"(?m)^[ \t]*ref:[ \t]*[\"']?([^\s\"'#]+)"
)


def _workflow_job_blocks(text: str) -> list[tuple[str, str]]:
    jobs = re.search(r"(?m)^jobs:[ \t]*$", text)
    if jobs is None:
        return []
    job_text = text[jobs.end() :]
    next_section = re.search(r"(?m)^[^\s#]", job_text)
    if next_section:
        job_text = job_text[: next_section.start()]

    starts = list(WORKFLOW_JOB.finditer(job_text))
    blocks = []
    for index, start in enumerate(starts):
        end = starts[index + 1].start() if index + 1 < len(starts) else len(job_text)
        blocks.append((start.group(1), job_text[start.start() : end]))
    return blocks


def _workflow_pins_by_job(text: str) -> dict[str, tuple[list[str], int]]:
    """Return refs and checkout-step counts for each applicable CI job."""

    jobs = {}
    for name, job in _workflow_job_blocks(text):
        starts = list(WORKFLOW_STEP.finditer(job))
        pins: list[str] = []
        declarations = 0
        for index, start in enumerate(starts):
            end = starts[index + 1].start() if index + 1 < len(starts) else len(job)
            step = job[start.start() : end]
            if WORKFLOW_REPOSITORY.search(step):
                declarations += 1
                pins.extend(WORKFLOW_REF.findall(step))
        if declarations:
            jobs[name] = (pins, declarations)
    return jobs


def _read_text(root: Path, location: str, errors: list[str]) -> str | None:
    path = root / location
    if not path.is_file():
        errors.append(f"{location}: missing file {location}")
        return None
    try:
        return path.read_text()
    except (OSError, UnicodeError) as error:
        errors.append(f"{location}: cannot read pin: {error}")
        return None


def _read_file_pins(root: Path, location: str, errors: list[str]) -> list[str]:
    text = _read_text(root, location, errors)
    if text is None:
        return []
    return FILE_PATTERNS[location].findall(text)


def _read_workflow_pins(
    root: Path, errors: list[str]
) -> dict[str, tuple[list[str], int]]:
    text = _read_text(root, WORKFLOW, errors)
    if text is None:
        return {}
    return _workflow_pins_by_job(text)


def _read_gitlink(root: Path) -> tuple[list[str], list[str]]:
    result = subprocess.run(
        ["git", "ls-tree", "HEAD", SUBMODULE_PATH],
        cwd=root,
        text=True,
        capture_output=True,
        check=False,
    )
    if result.returncode:
        detail = result.stderr.strip() or result.stdout.strip()
        return [], [f"{GITLINK}: git ls-tree failed: {detail}"]

    pins: list[str] = []
    errors: list[str] = []
    for line in result.stdout.splitlines():
        match = re.fullmatch(
            rf"160000[ \t]+commit[ \t]+([^\t]+)\t{re.escape(SUBMODULE_PATH)}",
            line,
        )
        if match:
            pins.append(match.group(1))
        else:
            errors.append(f"{GITLINK}: unexpected git ls-tree entry: {line}")
    return pins, errors


def _read_submodule(root: Path) -> tuple[list[str], list[str]]:
    path = root / SUBMODULE_PATH
    if not path.is_dir():
        return [], [f"{SUBMODULE}: missing recursive checkout"]

    top = subprocess.run(
        ["git", "rev-parse", "--show-toplevel"],
        cwd=path,
        text=True,
        capture_output=True,
        check=False,
    )
    if top.returncode or Path(top.stdout.strip()).resolve() != path.resolve():
        return [], [f"{SUBMODULE}: directory is not an independent checkout"]

    head = subprocess.run(
        ["git", "rev-parse", "HEAD"],
        cwd=path,
        text=True,
        capture_output=True,
        check=False,
    )
    if head.returncode:
        detail = head.stderr.strip() or head.stdout.strip()
        return [], [f"{SUBMODULE}: git rev-parse failed: {detail}"]
    return [head.stdout.strip()], []


def _single_valid_pin(pins: list[str]) -> str | None:
    if len(pins) == 1 and SHA.fullmatch(pins[0]):
        return pins[0]
    return None


def alignment_mismatches(
    root: Path,
    gitlink_pins: list[str],
    submodule_pins: list[str],
    *,
    expected_sha: str | None = None,
    git_errors: list[str] | None = None,
) -> list[str]:
    """Return every declaration error instead of failing on the first one.

    ``expected_sha`` is explicit in fixture tests so even a drifted gitlink can
    be checked against a known-good commit.  For a real checkout it defaults to
    the gitlink, falling back to PlatformIO or a workflow declaration when the
    gitlink is unavailable.
    """

    errors = list(git_errors or [])
    workflow_jobs = _read_workflow_pins(root, errors)
    pins = {
        location: _read_file_pins(root, location, errors)
        for location in FILE_LOCATIONS
        if location != WORKFLOW
    }
    pins[WORKFLOW] = [
        value for values, _ in workflow_jobs.values() for value in values
    ]
    pins[GITLINK] = list(gitlink_pins)
    pins[SUBMODULE] = list(submodule_pins)

    for location in LOCATIONS:
        if location == WORKFLOW:
            if not workflow_jobs:
                errors.append(f"{WORKFLOW}: missing microReticulum pin")
            for job, (values, declarations) in workflow_jobs.items():
                job_location = f"{WORKFLOW} job {job}"
                if len(values) < declarations:
                    errors.append(f"{job_location}: missing microReticulum pin")
                declaration_count = max(declarations, len(values))
                if declaration_count > 1:
                    errors.append(
                        f"{job_location}: duplicate microReticulum pins "
                        f"({declaration_count}): " + ", ".join(values)
                    )
                for value in values:
                    if not SHA.fullmatch(value):
                        errors.append(
                            f"{job_location}: invalid microReticulum pin {value!r}"
                        )
            continue

        values = pins[location]
        if not values:
            errors.append(f"{location}: missing microReticulum pin")
            continue
        if len(values) > 1:
            errors.append(
                f"{location}: duplicate microReticulum pins ({len(values)}): "
                + ", ".join(values)
            )
        for value in values:
            if not SHA.fullmatch(value):
                errors.append(f"{location}: invalid microReticulum pin {value!r}")

    reference = expected_sha or _single_valid_pin(pins[GITLINK])
    if reference is None:
        reference = _single_valid_pin(pins[PLATFORMIO])
    if reference is None:
        reference = next(
            (value for value in pins[WORKFLOW] if SHA.fullmatch(value)), None
        )
    if reference is not None:
        for location in LOCATIONS:
            if location == WORKFLOW:
                for job, (values, _) in workflow_jobs.items():
                    for value in values:
                        if SHA.fullmatch(value) and value != reference:
                            errors.append(
                                f"{WORKFLOW} job {job}: {value} != expected "
                                f"microReticulum {reference}"
                            )
                continue
            for value in pins[location]:
                if SHA.fullmatch(value) and value != reference:
                    errors.append(
                        f"{location}: {value} != expected microReticulum {reference}"
                    )
    return errors


def _fixture_root(tmp_path: Path) -> Path:
    """Create a minimal repository with one known-good pin per file location."""

    files = {
        PLATFORMIO: (
            "[env:tdeck]\n"
            "lib_deps =\n"
            f"    https://github.com/torlando-tech/microReticulum.git#{PIN}\n"
        ),
        AUDIT: (
            "PINNED_DEPENDENCIES = {\n"
            f'    "microReticulum": "{PIN}",\n'
            "}\n"
        ),
        WORKFLOW: (
            "jobs:\n"
            "  test:\n"
            "    steps:\n"
            "      - name: Checkout pinned microReticulum reference\n"
            "        uses: actions/checkout@v4\n"
            "        with:\n"
            "          repository: torlando-tech/microReticulum\n"
            f"          ref: {PIN}\n"
            "          path: .ci/microReticulum\n"
        ),
        CMAKE: f'set(PYXIS_MANIFEST_MICRORETICULUM "{PIN}")\n',
        RUN_FLOW: f'MANIFEST_MICRORETICULUM = "{PIN}"\n',
    }
    for relative, content in files.items():
        path = tmp_path / relative
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(content)
    return tmp_path


def _replace_pin(root: Path, location: str, replacement: str) -> None:
    path = root / location
    path.write_text(path.read_text().replace(PIN, replacement))


def _duplicate_pin(root: Path, location: str) -> None:
    path = root / location
    content = path.read_text()
    if location == PLATFORMIO:
        declaration = (
            "    https://github.com/torlando-tech/microReticulum.git#" + PIN + "\n"
        )
    elif location == AUDIT:
        declaration = f'    "microReticulum": "{PIN}",\n'
        content = content.replace("}\n", declaration + "}\n", 1)
        path.write_text(content)
        return
    elif location == WORKFLOW:
        declaration = (
            "\n      - name: Duplicate microReticulum reference\n"
            "        uses: actions/checkout@v4\n"
            "        with:\n"
            "          repository: torlando-tech/microReticulum\n"
            f"          ref: {PIN}\n"
        )
    elif location == CMAKE:
        declaration = f'set(PYXIS_MANIFEST_MICRORETICULUM "{PIN}")\n'
    else:
        declaration = f'MANIFEST_MICRORETICULUM = "{PIN}"\n'
    path.write_text(content + declaration)


def _add_workflow_job(root: Path, name: str, pin: str = PIN) -> None:
    path = root / WORKFLOW
    path.write_text(
        path.read_text()
        + (
            f"  {name}:\n"
            "    steps:\n"
            "      - name: Checkout pinned microReticulum reference\n"
            "        uses: actions/checkout@v4\n"
            "        with:\n"
            "          repository: torlando-tech/microReticulum\n"
            f"          ref: {pin}\n"
            "          path: .ci/microReticulum\n"
        )
    )


@pytest.mark.parametrize("location", LOCATIONS)
def test_drift_in_each_location_is_reported(tmp_path: Path, location: str):
    root = _fixture_root(tmp_path)
    gitlink = [OTHER_PIN if location == GITLINK else PIN]
    submodule = [OTHER_PIN if location == SUBMODULE else PIN]
    if location in FILE_LOCATIONS:
        _replace_pin(root, location, OTHER_PIN)

    mismatches = alignment_mismatches(
        root, gitlink, submodule, expected_sha=PIN
    )

    assert any(
        location in message and OTHER_PIN in message for message in mismatches
    ), mismatches


@pytest.mark.parametrize("location", LOCATIONS)
def test_missing_pin_in_each_location_is_reported(tmp_path: Path, location: str):
    root = _fixture_root(tmp_path)
    gitlink = [] if location == GITLINK else [PIN]
    submodule = [] if location == SUBMODULE else [PIN]
    if location in FILE_LOCATIONS:
        _replace_pin(root, location, "")

    mismatches = alignment_mismatches(
        root, gitlink, submodule, expected_sha=PIN
    )

    assert any(
        location in message and "missing microReticulum pin" in message
        for message in mismatches
    ), mismatches


@pytest.mark.parametrize("location", LOCATIONS)
def test_duplicate_pin_in_each_location_is_reported(tmp_path: Path, location: str):
    root = _fixture_root(tmp_path)
    gitlink = [PIN, PIN] if location == GITLINK else [PIN]
    submodule = [PIN, PIN] if location == SUBMODULE else [PIN]
    if location in FILE_LOCATIONS:
        _duplicate_pin(root, location)

    mismatches = alignment_mismatches(
        root, gitlink, submodule, expected_sha=PIN
    )

    assert any(
        location in message and "duplicate microReticulum pins" in message
        for message in mismatches
    ), mismatches


def test_workflow_allows_same_pin_in_multiple_jobs(tmp_path: Path):
    root = _fixture_root(tmp_path)
    _add_workflow_job(root, "second")

    mismatches = alignment_mismatches(root, [PIN], [PIN], expected_sha=PIN)

    assert mismatches == [], mismatches


def test_workflow_rejects_duplicate_pin_within_one_job(tmp_path: Path):
    root = _fixture_root(tmp_path)
    _add_workflow_job(root, "second")
    _duplicate_pin(root, WORKFLOW)

    mismatches = alignment_mismatches(root, [PIN], [PIN], expected_sha=PIN)

    assert any(
        "job second" in message and "duplicate microReticulum pins (2)" in message
        for message in mismatches
    ), mismatches


def test_workflow_reports_cross_job_sha_drift(tmp_path: Path):
    root = _fixture_root(tmp_path)
    _add_workflow_job(root, "second", OTHER_PIN)
    _add_workflow_job(root, "third", THIRD_PIN)

    mismatches = alignment_mismatches(root, [PIN], [PIN], expected_sha=PIN)

    assert any(
        "job second" in message and OTHER_PIN in message for message in mismatches
    ), mismatches
    assert any(
        "job third" in message and THIRD_PIN in message for message in mismatches
    ), mismatches


def test_workflow_key_order_does_not_hide_duplicate_pins(tmp_path: Path):
    root = _fixture_root(tmp_path)
    workflow = root / WORKFLOW
    workflow.write_text(
        workflow.read_text().replace(
            f"          repository: torlando-tech/microReticulum\n          ref: {PIN}\n"
            "          path: .ci/microReticulum\n",
            f"          ref: {PIN}\n          path: .ci/microReticulum\n"
            "          repository: torlando-tech/microReticulum\n",
        )
    )
    workflow.write_text(
        workflow.read_text()
        + "\n      - name: Reordered duplicate microReticulum reference\n"
        + "        uses: actions/checkout@v4\n"
        + "        with:\n"
        + f"          ref: {OTHER_PIN}\n"
        + "          path: .ci/microReticulum-duplicate\n"
        + "          repository: torlando-tech/microReticulum\n"
    )

    mismatches = alignment_mismatches(root, [PIN], [PIN], expected_sha=PIN)

    assert any(WORKFLOW in message and "duplicate" in message for message in mismatches)
    assert any(WORKFLOW in message and OTHER_PIN in message for message in mismatches)


def test_all_mismatches_are_returned_together(tmp_path: Path):
    root = _fixture_root(tmp_path)
    _replace_pin(root, PLATFORMIO, OTHER_PIN)
    _replace_pin(root, WORKFLOW, "")
    _duplicate_pin(root, CMAKE)

    mismatches = alignment_mismatches(root, [PIN], [PIN], expected_sha=PIN)

    assert any(PLATFORMIO in message and OTHER_PIN in message for message in mismatches)
    assert any(WORKFLOW in message and "missing" in message for message in mismatches)
    assert any(CMAKE in message and "duplicate" in message for message in mismatches)


def test_recursive_checkout_dependency_alignment():
    """Run the real comparisons without fetching or contacting a remote."""

    if not (ROOT / SUBMODULE_PATH / ".git").exists():
        pytest.skip("recursive microReticulum submodule is not initialized")

    gitlink, gitlink_errors = _read_gitlink(ROOT)
    submodule, submodule_errors = _read_submodule(ROOT)
    mismatches = alignment_mismatches(
        ROOT,
        gitlink,
        submodule,
        git_errors=gitlink_errors + submodule_errors,
    )

    assert not mismatches, "dependency alignment mismatches:\n" + "\n".join(mismatches)
