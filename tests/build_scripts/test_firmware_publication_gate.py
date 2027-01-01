from pathlib import Path

import pytest
import yaml

from tools import verify_release_publication as gate


ROOT = Path(__file__).resolve().parents[2]
SHA = "a" * 40


def workflow(name: str) -> dict:
    return yaml.safe_load((ROOT / ".github" / "workflows" / name).read_text())


def triggers(document: dict) -> dict:
    # PyYAML 6 parses the YAML 1.1 key `on` as True.
    return document.get("on", document.get(True))


def successful_run(ref: str = "main") -> dict:
    return {
        "name": "Test",
        "path": ".github/workflows/test.yml",
        "event": "push",
        "head_sha": SHA,
        "head_branch": ref,
        "conclusion": "success",
    }


def successful_jobs() -> list[dict]:
    # The Actions jobs API exposes display names in `name`, not workflow keys.
    return [
        {"name": aliases[1], "status": "completed", "conclusion": "success"}
        for aliases in gate.REQUIRED_TEST_JOBS.values()
    ]


def fake_api(run: dict, jobs: list[dict], main_sha: str = SHA, tag_sha: str = SHA):
    def get(repository: str, path: str, token: str) -> dict:
        assert repository == "torlando-tech/pyxis"
        assert token == "token"
        if path == "actions/runs/42":
            return run
        if path == "actions/runs/42/jobs?per_page=100":
            return {"jobs": jobs}
        if path == "branches/main":
            return {"commit": {"sha": main_sha}}
        if path.startswith("git/ref/tags/"):
            return {"object": {"sha": tag_sha}}
        raise AssertionError(path)

    return get


def validate(run: dict, jobs: list[dict], ref: str = "main", **kwargs):
    return gate.validate_publication(
        repository="torlando-tech/pyxis",
        run_id=42,
        expected_sha=SHA,
        expected_ref=ref,
        token="token",
        get=fake_api(run, jobs, **kwargs),
    )


def test_failed_test_job_blocks_publication():
    jobs = successful_jobs()
    jobs[0]["conclusion"] = "failure"

    with pytest.raises(gate.PublicationError, match="did not succeed"):
        validate(successful_run(), jobs)


def test_absent_required_test_job_blocks_publication():
    jobs = successful_jobs()[1:]

    with pytest.raises(gate.PublicationError, match="absent or ambiguous"):
        validate(successful_run(), jobs)


def test_required_inventory_covers_every_test_workflow_job():
    test = workflow("test.yml")

    assert set(gate.REQUIRED_TEST_JOBS) == set(test["jobs"])
    for job_id, job in test["jobs"].items():
        assert job["name"] in gate.REQUIRED_TEST_JOBS[job_id]


def test_incomplete_firmware_job_inventory_blocks_publication():
    jobs = [
        job
        for job in successful_jobs()
        if job["name"] != "T-Deck test firmware and base memory budget"
    ]

    with pytest.raises(gate.PublicationError, match="tdeck-test"):
        validate(successful_run(), jobs)


def test_failed_firmware_budget_job_blocks_publication():
    jobs = successful_jobs()
    budget_job = next(
        job for job in jobs if job["name"] == "T-Deck test firmware and base memory budget"
    )
    budget_job["conclusion"] = "failure"

    with pytest.raises(gate.PublicationError, match="did not succeed: tdeck-test"):
        validate(successful_run(), jobs)


def test_failed_test_workflow_blocks_publication():
    run = successful_run()
    run["conclusion"] = "failure"

    with pytest.raises(gate.PublicationError, match="did not complete successfully"):
        validate(run, successful_jobs())


def test_incomplete_lint_job_inventory_blocks_publication():
    jobs = [
        job
        for job in successful_jobs()
        if job["name"] != "Narrow Python and portable C++ lint gates"
    ]

    with pytest.raises(gate.PublicationError, match="lint"):
        validate(successful_run(), jobs)


def test_exact_successful_main_run_allows_publication():
    result = validate(successful_run(), successful_jobs())

    assert result["build_sha"] == SHA
    assert result["published_ref"] == "refs/heads/main"
    assert set(result["test_jobs"]) == set(gate.REQUIRED_TEST_JOBS)


def test_tag_must_point_at_the_exact_tested_sha():
    run = successful_run("v1.2.3")
    result = validate(run, successful_jobs(), ref="v1.2.3")
    assert result["published_ref"] == "refs/tags/v1.2.3"

    with pytest.raises(gate.PublicationError, match="tag does not point"):
        validate(run, successful_jobs(), ref="v1.2.3", tag_sha="b" * 40)


def test_annotated_tag_is_dereferenced_to_the_tested_commit():
    run = successful_run("v1.2.3")
    fallback = fake_api(run, successful_jobs())

    def get(repository: str, path: str, token: str) -> dict:
        if path == "git/ref/tags/v1.2.3":
            return {"object": {"type": "tag", "sha": "c" * 40}}
        if path == "git/tags/" + "c" * 40:
            return {"object": {"type": "commit", "sha": SHA}}
        return fallback(repository, path, token)

    result = gate.validate_publication(
        repository="torlando-tech/pyxis",
        run_id=42,
        expected_sha=SHA,
        expected_ref="v1.2.3",
        token="token",
        get=get,
    )
    assert result["published_ref"] == "refs/tags/v1.2.3"


def test_release_workflow_preserves_pending_tag_publications():
    release = workflow("release-firmware.yml")
    concurrency = release["concurrency"]

    assert concurrency["cancel-in-progress"] is False
    assert concurrency["group"].startswith("firmware-publication-")
    assert "github.event.workflow_run.id" in concurrency["group"]
    assert "head_branch == 'main'" in concurrency["group"]
    assert "refs/heads/main" in concurrency["group"]


def test_pages_deployments_retry_without_masking_failures():
    release = workflow("release-firmware.yml")
    steps = release["jobs"]["build-and-deploy"]["steps"]

    for initial_id, retry_id in (
        ("deploy-root", "deploy-root-retry"),
        ("deploy-flasher", "deploy-flasher-retry"),
        ("deploy-versioned", "deploy-versioned-retry"),
    ):
        initial_index = next(
            index for index, step in enumerate(steps) if step.get("id") == initial_id
        )
        attempts = steps[initial_index : initial_index + 3]
        assert [step.get("uses") for step in attempts] == [
            "peaceiris/actions-gh-pages@v4"
        ] * 3
        assert attempts[0]["continue-on-error"] is True
        assert attempts[1]["id"] == retry_id
        assert attempts[1]["continue-on-error"] is True
        assert "continue-on-error" not in attempts[2]
        assert attempts[1]["if"] == f"steps.{initial_id}.outcome == 'failure'"
        assert attempts[2]["if"] == (
            f"steps.{initial_id}.outcome == 'failure' && "
            f"steps.{retry_id}.outcome == 'failure'"
        )


def test_release_workflow_reuses_test_run_and_checks_out_exact_sha():
    test = workflow("test.yml")
    release = workflow("release-firmware.yml")
    assert triggers(test)["push"]["tags"] == ["v*"]
    assert set(triggers(release)) == {"workflow_run"}
    assert triggers(release)["workflow_run"]["workflows"] == ["Test"]

    verify = release["jobs"]["verify-publication"]
    assert "workflow_run.conclusion == 'success'" in verify["if"]
    assert verify["permissions"] == {"actions": "read", "contents": "read"}
    trusted_checkout = verify["steps"][0]
    assert trusted_checkout["with"]["ref"] == "main"
    assert trusted_checkout["with"]["persist-credentials"] is False
    gate_step = next(step for step in verify["steps"] if step.get("id") == "publication")
    assert "verify_release_publication.py" in gate_step["run"]
    assert all(
        step.get("with", {}).get("ref") != "${{ github.event.workflow_run.head_sha }}"
        for step in verify["steps"]
    )

    job = release["jobs"]["build-and-deploy"]
    assert job["needs"] == "verify-publication"
    assert job["if"] == "needs.verify-publication.result == 'success'"
    assert job["permissions"]["contents"] == "write"
    checkout = job["steps"][0]
    assert checkout["with"]["ref"] == "${{ needs.verify-publication.outputs.approved_sha }}"
    assert job["env"]["BUILD_SHA"] == "${{ needs.verify-publication.outputs.approved_sha }}"
    assert "github.ref" not in (ROOT / ".github/workflows/release-firmware.yml").read_text()


def test_crash_decoding_artifacts_are_private_and_complete():
    release = workflow("release-firmware.yml")
    steps = release["jobs"]["build-and-deploy"]["steps"]
    upload = next(
        step for step in steps if step.get("uses") == "actions/upload-artifact@v4"
    )
    paths = upload["with"]["path"]
    for required in (
        ".pio/build/tdeck-release/firmware.elf",
        ".pio/build/tdeck-release/firmware.map",
        ".pio/crash-decode/build-sha.txt",
        ".pio/crash-decode/build-flags.txt",
        ".pio/crash-decode/dependency-versions.json",
    ):
        assert required in paths
    assert "docs/flasher" not in paths
    metadata = next(
        step for step in steps if step.get("name") == "Prepare access-controlled crash decoding metadata"
    )
    assert "check_firmware_budgets.py" in metadata["run"]
    assert '--build-sha "$BUILD_SHA"' in metadata["run"]
    assert '"source_commit": "${BUILD_SHA}"' in (
        ROOT / ".github/workflows/release-firmware.yml"
    ).read_text()
