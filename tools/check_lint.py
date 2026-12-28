#!/usr/bin/env python3
"""Run the pinned, narrow Python and portable C++ lint gates."""

from __future__ import annotations

import argparse
import os
from pathlib import Path
import re
import shlex
import shutil
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
RUFF_VERSION = "0.14.14"
CLANG_TIDY_VERSION = "18.1.8"
CHAT_PREVIEW_HEADER = ROOT / "lib/tdeck_ui/UI/LXMF/ChatPreview.h"
CHAT_PREVIEW_INCLUDE = ROOT / "lib/tdeck_ui/UI/LXMF"


def _tool(environment_name: str, default_name: str) -> str:
    configured = os.environ.get(environment_name, default_name)
    resolved = shutil.which(configured)
    if resolved is None:
        raise RuntimeError(
            f"{default_name} is required; install the pinned tool or set "
            f"{environment_name} to its executable"
        )
    return resolved


def _check_version(executable: str, expected: str, pattern: str) -> None:
    result = subprocess.run(
        [executable, "--version"], capture_output=True, text=True, check=False
    )
    output = result.stdout + result.stderr
    match = re.search(pattern, output)
    actual = match.group(1) if match else "unknown"
    if result.returncode != 0 or actual != expected:
        raise RuntimeError(
            f"{executable} must be version {expected}; found {actual}\n{output}"
        )


def _run(command: list[str]) -> int:
    print("+", shlex.join(command), flush=True)
    return subprocess.run(command, cwd=ROOT, check=False).returncode


def run_ruff() -> int:
    ruff = _tool("RUFF", "ruff")
    _check_version(ruff, RUFF_VERSION, r"^ruff\s+(\d+\.\d+\.\d+)")
    return _run(
        [
            ruff,
            "check",
            "--no-cache",
            "--config",
            str(ROOT / ".ruff.toml"),
            "--select",
            "E9,F63,F7,F82",
            ".",
        ]
    )


def run_clang_tidy(target: Path) -> int:
    clang_tidy = _tool("CLANG_TIDY", "clang-tidy")
    _check_version(clang_tidy, CLANG_TIDY_VERSION, r"LLVM version\s+(\d+\.\d+\.\d+)")
    # Mirror the native preview test's C++17 language mode, include directory,
    # and strict warning flags. The header is the translation unit so only the
    # pilot header, rather than the test's own diagnostics, is reported.
    return _run(
        [
            clang_tidy,
            str(target),
            "--config-file",
            str(ROOT / ".clang-tidy"),
            "--warnings-as-errors=*",
            "--",
            "-std=c++17",
            f"-I{CHAT_PREVIEW_INCLUDE}",
            "-Wall",
            "-Wextra",
            "-Werror",
            "-pedantic",
            "-x",
            "c++",
        ]
    )


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--gate", choices=("all", "ruff", "clang-tidy"), default="all"
    )
    parser.add_argument(
        "--clang-tidy-target",
        type=Path,
        default=CHAT_PREVIEW_HEADER,
        help="translation unit for the clang-tidy pilot (default: ChatPreview.h)",
    )
    args = parser.parse_args()

    try:
        statuses = []
        if args.gate in ("all", "ruff"):
            statuses.append(run_ruff())
        if args.gate in ("all", "clang-tidy"):
            target = args.clang_tidy_target
            if not target.is_absolute():
                target = Path.cwd() / target
            statuses.append(run_clang_tidy(target.resolve()))
    except (OSError, RuntimeError) as error:
        print(f"lint setup failed: {error}", file=sys.stderr)
        return 2
    return 1 if any(statuses) else 0


if __name__ == "__main__":
    raise SystemExit(main())
