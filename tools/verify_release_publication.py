#!/usr/bin/env python3
"""Block firmware publication unless Test succeeded for the exact published SHA."""

from __future__ import annotations

import argparse
import json
import os
import re
import sys
from typing import Callable
from urllib.error import HTTPError, URLError
from urllib.parse import quote
from urllib.request import Request, urlopen


REQUIRED_TEST_JOBS = {
    "pyxis-pytest": ("pyxis-pytest", "Pyxis pytest suite (Linux)"),
    "microlxmf-native": (
        "microlxmf-native",
        "microLXMF native telemetry bridge (pinned source)",
    ),
    "microreticulum-native": (
        "microreticulum-native",
        "microReticulum native unit tests (PlatformIO native17)",
    ),
    "tdeck-test": (
        "tdeck-test",
        "T-Deck test firmware and base memory budget",
    ),
    "lint": (
        "lint",
        "Narrow Python and portable C++ lint gates",
    ),
}
TAG_PATTERN = re.compile(r"v[0-9]+\.[0-9]+\.[0-9]+(-[0-9A-Za-z.-]+)?")
SHA_PATTERN = re.compile(r"[0-9a-fA-F]{40}")


class PublicationError(RuntimeError):
    """The publication preconditions are absent, failed, or ambiguous."""


ApiGet = Callable[[str, str, str], dict]


def api_get(repository: str, path: str, token: str) -> dict:
    if not token:
        raise PublicationError("GH_TOKEN is required for publication verification")
    request = Request(
        f"https://api.github.com/repos/{repository}/{path}",
        headers={
            "Accept": "application/vnd.github+json",
            "Authorization": f"Bearer {token}",
            "X-GitHub-Api-Version": "2022-11-28",
        },
    )
    try:
        with urlopen(request, timeout=20) as response:
            return json.loads(response.read())
    except (HTTPError, URLError, TimeoutError, json.JSONDecodeError) as exc:
        raise PublicationError(f"GitHub API verification failed for {path}: {exc}") from exc


def _normalise_ref(ref: str) -> str:
    if ref.startswith("refs/heads/"):
        return ref[len("refs/heads/") :]
    if ref.startswith("refs/tags/"):
        return ref[len("refs/tags/") :]
    return ref


def _job_matches(job: dict, aliases: tuple[str, ...]) -> bool:
    return job.get("job_id") in aliases or job.get("name") in aliases


def _tag_commit(get: ApiGet, repository: str, tag_ref: dict, token: str) -> str | None:
    target = tag_ref.get("object", {})
    for _ in range(3):
        if target.get("type") != "tag":
            return target.get("sha")
        tagged = get(repository, "git/tags/" + str(target.get("sha", "")), token)
        target = tagged.get("object", {})
    raise PublicationError("release tag has too many nested tag objects")


def validate_publication(
    *,
    repository: str,
    run_id: int,
    expected_sha: str,
    expected_ref: str,
    token: str,
    get: ApiGet = api_get,
) -> dict:
    """Validate the run, all required Test jobs, and the still-current ref."""
    if not re.fullmatch(r"[^/]+/[^/]+", repository):
        raise PublicationError("repository must be owner/name")
    if not SHA_PATTERN.fullmatch(expected_sha):
        raise PublicationError("expected publication SHA must be a full Git SHA")
    run_path = f"actions/runs/{run_id}"
    run = get(repository, run_path, token)
    jobs_payload = get(repository, run_path + "/jobs?per_page=100", token)
    if run.get("name") != "Test" or run.get("path") != ".github/workflows/test.yml":
        raise PublicationError("the triggering workflow is not the Test workflow")
    if run.get("event") != "push":
        raise PublicationError("only push Test runs can publish firmware")
    if run.get("head_sha") != expected_sha:
        raise PublicationError("Test run SHA does not match the publication SHA")
    if _normalise_ref(str(run.get("head_branch", ""))) != _normalise_ref(expected_ref):
        raise PublicationError("Test run ref does not match the publication ref")
    if run.get("conclusion") != "success":
        raise PublicationError("Test workflow did not complete successfully")

    jobs = jobs_payload.get("jobs")
    if not isinstance(jobs, list):
        raise PublicationError("Test workflow returned no job results")
    for job_id, aliases in REQUIRED_TEST_JOBS.items():
        matches = [job for job in jobs if isinstance(job, dict) and _job_matches(job, aliases)]
        if len(matches) != 1:
            raise PublicationError(f"required Test job is absent or ambiguous: {job_id}")
        job = matches[0]
        if job.get("status") != "completed" or job.get("conclusion") != "success":
            raise PublicationError(f"required Test job did not succeed: {job_id}")

    ref = _normalise_ref(expected_ref)
    if ref == "main":
        branch = get(repository, "branches/main", token)
        current_sha = branch.get("commit", {}).get("sha")
        if current_sha != expected_sha:
            raise PublicationError("main has advanced beyond the tested publication SHA")
        published_ref = "refs/heads/main"
    else:
        if not TAG_PATTERN.fullmatch(ref):
            raise PublicationError("only main or a valid v* release tag can publish")
        tag = get(repository, "git/ref/tags/" + quote(ref, safe=""), token)
        current_sha = _tag_commit(get, repository, tag, token)
        if current_sha != expected_sha:
            raise PublicationError("release tag does not point at the tested publication SHA")
        published_ref = "refs/tags/" + ref
    return {
        "build_sha": expected_sha,
        "published_ref": published_ref,
        "test_jobs": {job_id: "success" for job_id in REQUIRED_TEST_JOBS},
    }


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--repository", default=os.environ.get("GITHUB_REPOSITORY"))
    parser.add_argument("--run-id", type=int, default=int(os.environ.get("GITHUB_RUN_ID", "0")))
    parser.add_argument("--expected-sha", required=True)
    parser.add_argument("--expected-ref", required=True)
    parser.add_argument("--token", default=os.environ.get("GH_TOKEN") or os.environ.get("GITHUB_TOKEN"))
    args = parser.parse_args(argv)
    try:
        if not args.repository or not args.run_id:
            raise PublicationError("repository and workflow run ID are required")
        result = validate_publication(
            repository=args.repository,
            run_id=args.run_id,
            expected_sha=args.expected_sha,
            expected_ref=args.expected_ref,
            token=args.token or "",
        )
    except PublicationError as exc:
        print(f"publication blocked: {exc}", file=sys.stderr)
        return 1
    print(json.dumps(result, sort_keys=True))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
