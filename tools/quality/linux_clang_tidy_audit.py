#!/usr/bin/env python3
# Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
# SPDX-License-Identifier: CPAL-1.0
"""Host-side helper for the containerized Linux clang-tidy lane.

The lane itself runs inside a pinned Linux image so the glibc header model is
real.  This helper stays on the host and owns the parts that must match the
reviewed analyzer policy in ``tools/clang_tidy.py``:

* emit the first-party line filter,
* build the annotation-stripped copy for the ``misc-include-cleaner`` audit,
* compare the audit diagnostics against the reviewed Linux baseline.

It imports the policy module instead of copying its tables, so a baseline or
stripping change cannot drift between the hosted and local lanes.
"""

from __future__ import annotations

import argparse
import importlib.util
import sys
from pathlib import Path
from typing import TYPE_CHECKING, Protocol, cast

if TYPE_CHECKING:
    from collections.abc import Mapping
    from types import ModuleType

ROOT = Path(__file__).resolve().parents[2]
CLANG_TIDY_MODULE = ROOT / "tools" / "clang_tidy.py"


class _Baseline(Protocol):
    """The reviewed baseline attributes the helper reads."""

    platform: str
    tool_version: str
    allowlist: Mapping[str, tuple[tuple[int, int, str], ...]]


class _ClangTidyPolicy(Protocol):
    """The reviewed policy functions the helper calls."""

    def first_party_line_filter(self) -> str:
        """Return the first-party line-filter JSON."""
        ...

    def tracked_first_party_files(self) -> list[str]:
        """Return every tracked first-party C/C++ source and header."""
        ...

    def strip_include_cleaner_nolints(self, text: str) -> str:
        """Remove every include-cleaner NOLINT while preserving line count."""
        ...

    def include_cleaner_baseline(
        self, platform_name: str, tool_version: str
    ) -> _Baseline:
        """Return the reviewed baseline for one platform and tool version."""
        ...

    def _flat_include_cleaner_allowlist(
        self, allowlist: Mapping[str, tuple[tuple[int, int, str], ...]]
    ) -> set[str]:
        """Return the canonical ``path:line:column: message`` allowlist."""
        ...

    def _include_cleaner_diagnostics(
        self, output: str, copy_root: Path
    ) -> tuple[set[str], list[str]]:
        """Return the exact diagnostics and unparsable errors in one output."""
        ...

    def _include_cleaner_difference(
        self, observed: set[str], allowlist: set[str]
    ) -> tuple[list[str], list[str]]:
        """Return the new and stale diagnostics for one exact allowlist."""
        ...


def _load_policy() -> _ClangTidyPolicy:
    """Load ``tools/clang_tidy.py`` without adding a tools package shim."""
    spec = importlib.util.spec_from_file_location(
        "mpmc_linux_clang_tidy_policy", CLANG_TIDY_MODULE
    )
    if spec is None or spec.loader is None:
        message = f"cannot load {CLANG_TIDY_MODULE}"
        raise SystemExit(message)
    module: ModuleType = importlib.util.module_from_spec(spec)
    # Register the module before execution: dataclasses resolve their module
    # through sys.modules, and Python 3.14 requires the entry to exist.
    sys.modules[spec.name] = module
    spec.loader.exec_module(module)
    return cast("_ClangTidyPolicy", module)


def _emit_line_filter() -> int:
    """Print the first-party line filter JSON."""
    sys.stdout.write(_load_policy().first_party_line_filter())
    sys.stdout.write("\n")
    return 0


def _prepare_audit_copy(destination: Path) -> int:
    """Write every first-party file with include-cleaner NOLINTs removed."""
    policy = _load_policy()
    sources = policy.tracked_first_party_files()
    if not sources:
        message = "no tracked first-party C/C++ files to audit"
        raise SystemExit(message)
    destination.mkdir(parents=True, exist_ok=True)
    for source in sources:
        text = (ROOT / source).read_text(encoding="utf-8", errors="replace")
        target = destination / source
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_text(policy.strip_include_cleaner_nolints(text), encoding="utf-8")
    print(f"linux_clang_tidy: prepared {len(sources)} first-party files")  # noqa: T201
    return 0


def _read_rc(path: Path) -> int | None:
    """Return the recorded job exit status, or None when it is malformed."""
    try:
        return int(path.read_text(encoding="utf-8").strip())
    except (OSError, ValueError):
        return None


def _check_audit(output_directory: Path, copy_root: Path, tool_version: str) -> int:
    """Compare every recorded audit job against the reviewed Linux baseline."""
    policy = _load_policy()
    baseline = policy.include_cleaner_baseline("linux", tool_version)
    expected = policy._flat_include_cleaner_allowlist(  # noqa: SLF001 - policy owner
        baseline.allowlist
    )
    logs = sorted(output_directory.glob("*.log"))
    if not logs:
        message = f"no include-cleaner audit logs under {output_directory}"
        raise SystemExit(message)
    observed: set[str] = set()
    failures: list[tuple[str, str]] = []
    for log in logs:
        output = log.read_text(encoding="utf-8", errors="replace")
        found, malformed = policy._include_cleaner_diagnostics(  # noqa: SLF001
            output, copy_root
        )
        observed.update(found)
        returncode = _read_rc(log.with_suffix(".rc"))
        if malformed:
            failures.append((log.stem, "\n".join(malformed)))
        elif returncode is None:
            failures.append((log.stem, "missing or malformed exit status"))
        elif returncode != 0 and not found:
            failures.append((log.stem, output))
    new, stale = policy._include_cleaner_difference(  # noqa: SLF001 - policy owner
        observed, expected
    )
    for diagnostic in new:
        print(  # noqa: T201
            f"linux_clang_tidy: include-cleaner audit: new diagnostic: {diagnostic}",
            file=sys.stderr,
        )
    for diagnostic in stale:
        print(  # noqa: T201
            "linux_clang_tidy: include-cleaner audit: stale allowlist entry: "
            f"{diagnostic}",
            file=sys.stderr,
        )
    for label, output in failures:
        print(  # noqa: T201
            f"linux_clang_tidy: include-cleaner audit job {label}:", file=sys.stderr
        )
        print(output, file=sys.stderr)  # noqa: T201
    if failures or new or stale:
        print(  # noqa: T201
            "linux_clang_tidy: include-cleaner audit failed "
            f"({len(new)} new, {len(stale)} stale, {len(failures)} unparsed)",
            file=sys.stderr,
        )
        return 1
    print(  # noqa: T201
        "linux_clang_tidy: include-cleaner audit: "
        f"{len(logs)} units reproduced {len(expected)} reviewed "
        f"{baseline.platform} clang-tidy {baseline.tool_version} diagnostics"
    )
    return 0


def _parse_args(argv: list[str] | None) -> argparse.Namespace:
    """Parse the helper's mode arguments."""
    parser = argparse.ArgumentParser()
    parser.add_argument("--line-filter", action="store_true")
    parser.add_argument("--prepare", type=Path)
    parser.add_argument("--check", type=Path)
    parser.add_argument("--copy-root", type=Path)
    parser.add_argument("--tool-version")
    args = parser.parse_args(argv)
    modes = [args.line_filter, args.prepare is not None, args.check is not None]
    if sum(modes) != 1:
        parser.error("choose exactly one of --line-filter, --prepare, or --check")
    if args.check is not None and (args.copy_root is None or args.tool_version is None):
        parser.error("--check requires --copy-root and --tool-version")
    return args


def main(argv: list[str] | None = None) -> int:
    """Run the selected helper mode."""
    args = _parse_args(argv)
    if args.line_filter:
        return _emit_line_filter()
    if args.prepare is not None:
        return _prepare_audit_copy(args.prepare)
    return _check_audit(args.check, args.copy_root, args.tool_version)


if __name__ == "__main__":  # pragma: no cover
    raise SystemExit(main())
