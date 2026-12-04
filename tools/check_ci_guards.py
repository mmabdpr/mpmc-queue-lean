#!/usr/bin/env python3
# Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
# SPDX-License-Identifier: CPAL-1.0
"""Fail-closed CI guards for generated files and the atomic backend audit.

``generated`` first proves that the generated kernel and trace paths are
tracked, then captures ``git status`` output into a separate command whose exit
status is checked.  A failed Git call, an empty tracked-file list, or non-empty
status output fails the guard; command substitution can no longer turn a Git
failure into a clean result.

``atomics`` runs ``tools/check_shm_atomics.sh`` in required mode.  The audit's
exit 77 means "no disassembler, compiler support, or host architecture", which
is a skip for a local developer but a failure on a supported required CI
runner, so it is reported as an error here.

``--selftest`` exercises both policies with injected runners and a simulated
exit 77 without touching the repository or invoking a compiler.
"""

from __future__ import annotations

import argparse
import subprocess
import sys
from dataclasses import dataclass
from pathlib import Path
from typing import TYPE_CHECKING

if TYPE_CHECKING:
    from collections.abc import Callable, Sequence

ROOT = Path(__file__).resolve().parents[1]
GENERATED_PATHS = ("bindings/c/include/mpmc/detail/kernel.inc",)
GENERATED_PATTERNS = ("bindings/c/tests/kernel_trace*.txt",)
ATOMICS_SCRIPT = ROOT / "tools/check_shm_atomics.sh"
ATOMICS_SKIP = 77


@dataclass(frozen=True)
class CommandResult:
    """The exit status and captured text of one subprocess."""

    returncode: int
    stdout: str
    stderr: str


def _run(command: Sequence[str]) -> CommandResult:
    """Run one command in the repository root without raising on failure."""
    try:
        result = subprocess.run(  # noqa: S603 - fixed argument vector, no shell
            command,
            cwd=ROOT,
            check=False,
            capture_output=True,
            text=True,
        )
    except OSError as error:
        return CommandResult(127, "", str(error))
    return CommandResult(result.returncode, result.stdout, result.stderr)


def _git(arguments: Sequence[str]) -> CommandResult:
    """Run one Git subcommand and return its result."""
    return _run(["git", *arguments])


def generated_failures(
    run_git: Callable[[Sequence[str]], CommandResult],
) -> list[str]:
    """Return the fail-closed failures for the generated-file check."""
    paths = [*GENERATED_PATHS, *GENERATED_PATTERNS]
    listed = run_git(["ls-files", "--error-unmatch", "--", *paths])
    if listed.returncode != 0:
        detail = listed.stderr.strip() or "no error output"
        return [f"git ls-files failed with exit {listed.returncode}: {detail}"]
    if not listed.stdout.strip():
        return ["git ls-files reported no generated files"]
    status = run_git(["status", "--porcelain", "--", *paths])
    if status.returncode != 0:
        detail = status.stderr.strip() or "no error output"
        return [f"git status failed with exit {status.returncode}: {detail}"]
    if status.stdout.strip():
        return [
            "generated kernel or trace files are not clean:",
            status.stdout.rstrip(),
        ]
    return []


def atomics_failures(returncode: int, stderr: str) -> list[str]:
    """Return the required-runner failures for one atomic audit exit status."""
    detail = stderr.strip() or "no diagnostic"
    if returncode == 0:
        return []
    if returncode == ATOMICS_SKIP:
        return [
            (
                f"atomic backend audit skipped with exit {ATOMICS_SKIP} on a "
                f"required runner: {detail}"
            )
        ]
    return [f"atomic backend audit failed with exit {returncode}: {detail}"]


def run_generated() -> int:
    """Check the generated kernel and traces are tracked and unchanged."""
    failures = generated_failures(_git)
    if failures:
        print("\n".join(failures), file=sys.stderr)
        return 1
    print("ci-guards: generated kernel and traces are tracked and clean")
    return 0


def run_atomics(cc: str, root: str, cflags: str) -> int:
    """Run the atomic audit and treat its skip status as a failure."""
    result = _run(["bash", str(ATOMICS_SCRIPT), cc, root, cflags])
    failures = atomics_failures(result.returncode, result.stderr)
    if failures:
        print("\n".join(failures), file=sys.stderr)
        return 1
    sys.stdout.write(result.stdout)
    print("ci-guards: atomic backend audit passed")
    return 0


def _fake_git(
    results: Sequence[CommandResult],
) -> Callable[[Sequence[str]], CommandResult]:
    """Return a Git runner that yields ``results`` in order."""
    pending = iter(results)

    def run_git(_arguments: Sequence[str]) -> CommandResult:
        """Return the next canned Git result."""
        return next(pending)

    return run_git


def _selftest_failures() -> list[str]:
    """Return every failure of the guard policy self-test."""
    failures: list[str] = []
    clean = _fake_git(
        [
            CommandResult(0, "bindings/c/include/mpmc/detail/kernel.inc\n", ""),
            CommandResult(0, "", ""),
        ]
    )
    if generated_failures(clean):
        failures.append("clean generated-file fixture reported a failure")
    cases = {
        "git ls-files failure": [
            CommandResult(1, "", "boom"),
            CommandResult(0, "", ""),
        ],
        "empty tracked list": [
            CommandResult(0, "", ""),
            CommandResult(0, "", ""),
        ],
        "git status failure": [
            CommandResult(0, "kernel.inc\n", ""),
            CommandResult(1, "", "status boom"),
        ],
        "dirty generated file": [
            CommandResult(0, "kernel.inc\n", ""),
            CommandResult(0, " M kernel.inc\n", ""),
        ],
    }
    for label, results in cases.items():
        if not generated_failures(_fake_git(results)):
            failures.append(f"{label} was accepted")
    if atomics_failures(0, ""):
        failures.append("successful atomic audit was rejected")
    if not atomics_failures(1, "audit failed"):
        failures.append("failed atomic audit was accepted")
    if not atomics_failures(ATOMICS_SKIP, "no disassembler"):
        failures.append("required-runner atomic skip was accepted")
    return failures


def selftest() -> int:
    """Run the offline guard-policy self-test."""
    failures = _selftest_failures()
    if failures:
        for failure in failures:
            print(f"selftest: {failure}", file=sys.stderr)
        return 1
    print(
        "ci-guards selftest: ok (separate Git status, dirty/tracked fixtures, "
        "atomic failure and required-runner skip)"
    )
    return 0


def main(argv: list[str] | None = None) -> int:
    """Run the generated-file guard, the atomic audit, or the self-test."""
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    subparsers = parser.add_subparsers(dest="mode")
    subparsers.add_parser("generated", help="check generated files are clean")
    atomics = subparsers.add_parser("atomics", help="run the atomic audit strictly")
    atomics.add_argument("--cc", required=True, help="C compiler command")
    atomics.add_argument("--root", required=True, help="source root")
    atomics.add_argument("--cflags", default="", help="extra compiler flags")
    parser.add_argument(
        "--selftest",
        action="store_true",
        help="run the offline guard-policy self-test",
    )
    args = parser.parse_args(argv)
    if args.selftest:
        return selftest()
    if args.mode == "generated":
        return run_generated()
    if args.mode == "atomics":
        return run_atomics(args.cc, args.root, args.cflags)
    parser.error("choose generated or atomics, or pass --selftest")
    return 1


if __name__ == "__main__":
    raise SystemExit(main())
