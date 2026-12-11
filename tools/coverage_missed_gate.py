#!/usr/bin/env python3
# Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
# SPDX-License-Identifier: CPAL-1.0
"""Fail when a declared in-scope range has an unsuppressed missed item.

The C coverage lane measures the whole first-party tree, but only an explicit
checked-in subset is claimed complete.  This gate reads that gap set, reuses
the exact lcov accounting in ``coverage_summary.py`` (branch key
``(line, block, branch)``, maximum hits over every report, and ``BRDA:...,-``
is a miss), applies the checked-in reviewed suppressions, and fails when a
declared line or branch is still missed.  Deleting a suppression record leaves
the item unsuppressed, so the gate names its exact ``file:line:kind`` instead
of relying on a reviewer.  It never widens the check to the whole tree.
"""

from __future__ import annotations

import argparse
import re
import sys
import tempfile
from dataclasses import dataclass
from pathlib import Path
from typing import TYPE_CHECKING

import coverage_summary

if TYPE_CHECKING:
    from collections.abc import Sequence

_GAP_FIELDS = 3
_DECIMAL_LINE = re.compile(r"[1-9][0-9]*")


@dataclass(frozen=True)
class GapRange:
    """One explicitly declared in-scope range of a first-party C source."""

    path: str
    start: int
    end: int
    reason: str


@dataclass(frozen=True, order=True)
class Miss:
    """One unsuppressed missed line or branch inside a declared range."""

    path: str
    line: int
    kind: str
    block: int = -1
    branch: int = -1


def _positive_decimal(raw: str) -> int | None:
    if _DECIMAL_LINE.fullmatch(raw) is None:
        return None
    return int(raw, 10)


def _parse_range(raw_range: str) -> tuple[int, int] | None:
    start_text, separator, end_text = raw_range.partition("-")
    if not separator:
        return None
    start = _positive_decimal(start_text)
    end = _positive_decimal(end_text)
    if start is None or end is None or start > end:
        return None
    return start, end


def _parse_gap_record(
    text: str,
    policy: Path,
    number: int,
    root: Path,
) -> tuple[GapRange | None, list[str]]:
    errors: list[str] = []
    fields = text.split(":", maxsplit=_GAP_FIELDS - 1)
    if len(fields) != _GAP_FIELDS:
        return None, [f"{policy}:{number}: expected path:start-end:reason"]
    raw_path, raw_range, raw_reason = fields
    reason = raw_reason.strip()
    range_lines = _parse_range(raw_range)
    if (
        coverage_summary._first_party_c_path(  # noqa: SLF001 - reuse the exact path policy
            raw_path,
            root,
        )
        is None
    ):
        errors.append(
            f"{policy}:{number}: {raw_path!r} is not an existing exact "
            "first-party C source or header path",
        )
    if range_lines is None:
        errors.append(
            f"{policy}:{number}: {raw_range!r} is not one start-end range of "
            "positive decimal lines",
        )
    if not reason:
        errors.append(f"{policy}:{number}: a non-empty reason is required")
    if errors or range_lines is None:
        return None, errors
    return GapRange(raw_path, range_lines[0], range_lines[1], reason), errors


def parse_gaps(path: Path, root: Path) -> tuple[list[GapRange], list[str]]:
    """Parse and validate the checked-in ``path:start-end:reason`` gap set."""
    gaps: list[GapRange] = []
    errors: list[str] = []
    for number, raw in enumerate(path.read_text(encoding="utf-8").splitlines(), 1):
        text = raw.strip()
        if not text or text.startswith("#"):
            continue
        gap, record_errors = _parse_gap_record(text, path, number, root)
        errors.extend(record_errors)
        if gap is None:
            continue
        overlap = next(
            (
                other
                for other in gaps
                if other.path == gap.path
                and gap.start <= other.end
                and other.start <= gap.end
            ),
            None,
        )
        if overlap is not None:
            errors.append(
                f"{path}:{number}: range overlaps {overlap.path}:"
                f"{overlap.start}-{overlap.end}",
            )
            continue
        gaps.append(gap)
    return sorted(gaps, key=lambda gap: (gap.path, gap.start, gap.end)), errors


def find_misses(
    records: dict[str, coverage_summary.FileCoverage],
    gaps: Sequence[GapRange],
) -> tuple[list[Miss], list[str]]:
    """Return every declared-range miss and any declared path without data."""
    misses: set[Miss] = set()
    errors: list[str] = []
    for gap in gaps:
        coverage = records.get(gap.path)
        if coverage is None:
            errors.append(
                f"{gap.path}: no coverage data for declared in-scope range "
                f"{gap.start}-{gap.end}",
            )
            continue
        for line, hits in coverage.lines.items():
            if gap.start <= line <= gap.end and hits <= 0:
                misses.add(Miss(gap.path, line, "line"))
        for (line, block, branch), taken in coverage.branches.items():
            if gap.start <= line <= gap.end and taken <= 0:
                misses.add(Miss(gap.path, line, "branch", block, branch))
    return sorted(misses), errors


def _report(misses: Sequence[Miss], errors: Sequence[str]) -> int:
    for error in errors:
        sys.stderr.write(f"coverage: c-gaps: {error}\n")
    for miss in misses:
        detail = (
            f" (block {miss.block} branch {miss.branch})"
            if miss.kind == "branch"
            else ""
        )
        sys.stderr.write(
            f"coverage: c-gaps: {miss.path}:{miss.line}:{miss.kind}{detail} "
            "is an unsuppressed missed item in a declared in-scope range\n",
        )
        sys.stderr.write(
            "coverage: c-gaps: fix: cover it, or add one exact reviewed "
            "path:line:kind:reason record to tools/coverage/suppressions.txt\n",
        )
    return 1 if misses or errors else 0


def _parse_arguments(argv: Sequence[str]) -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--selftest", action="store_true")
    parser.add_argument("--root", default=".")
    parser.add_argument("--lcov", action="extend", nargs="+", default=[])
    parser.add_argument("--suppressions")
    parser.add_argument("--gap-set")
    return parser.parse_args(argv)


def _require(*, condition: bool, message: str) -> None:
    if not condition:
        formatted = f"coverage_missed_gate selftest: {message}"
        raise SystemExit(formatted)


def _write_fixture(root: Path) -> Path:
    source = root / "bindings/c/src/widget.c"
    source.parent.mkdir(parents=True, exist_ok=True)
    source.write_text("", encoding="utf-8")
    return source


def _fixture_records(root: Path) -> dict[str, coverage_summary.FileCoverage]:
    first = root / "first.info"
    first.write_text(
        f"SF:{root}/bindings/c/src/widget.c\n"
        "DA:2,0\n"
        "DA:3,1\n"
        "DA:4,0\n"
        "BRDA:2,0,0,-\n"
        "BRDA:3,0,1,1\n"
        "end_of_record\n",
        encoding="utf-8",
    )
    second = root / "second.info"
    second.write_text(
        f"SF:{root}/bindings/c/src/widget.c\nDA:2,7\nBRDA:2,0,0,3\nend_of_record\n",
        encoding="utf-8",
    )
    records: dict[str, coverage_summary.FileCoverage] = {}
    for report in (first, second):
        coverage_summary.merge_reports(
            records,
            coverage_summary.parse_lcov(report, root),
        )
    return records


def _assert_gap_parser(root: Path) -> None:
    _write_fixture(root)
    policy = root / "gaps.txt"
    policy.write_text(
        "bindings/c/src/widget.c:2-3:measured range\n"
        "bindings/c/src/widget.c:4-4:one line\n",
        encoding="utf-8",
    )
    gaps, errors = parse_gaps(policy, root)
    _require(condition=not errors, message=f"valid gap set rejected: {errors}")
    _require(
        condition=[(gap.start, gap.end) for gap in gaps] == [(2, 3), (4, 4)],
        message="valid gap set did not parse both ranges",
    )
    cases = (
        ("bindings/c/src/*.c:1-1:glob\n", "exact first-party C"),
        ("bindings/c/src/widget.c:3-2:reversed\n", "start-end range"),
        ("bindings/c/src/widget.c:0-1:zero\n", "start-end range"),
        ("bindings/c/src/widget.c:1-1:\n", "non-empty reason"),
        ("bindings/c/src/widget.c:1-1\n", "expected path:start-end:reason"),
        (
            "bindings/c/src/widget.c:1-5:a\nbindings/c/src/widget.c:5-6:b\n",
            "overlaps",
        ),
    )
    for text, expected in cases:
        policy.write_text(text, encoding="utf-8")
        _, errors = parse_gaps(policy, root)
        _require(
            condition=any(expected in error for error in errors),
            message=f"invalid gap set was accepted: {text!r}",
        )


def _assert_find_misses(root: Path) -> None:
    _write_fixture(root)
    records = _fixture_records(root)
    gaps = [GapRange("bindings/c/src/widget.c", 2, 3, "fixture")]
    misses, errors = find_misses(records, gaps)
    _require(condition=not errors, message=f"fixture produced data errors: {errors}")
    _require(
        condition=misses == [],
        message=f"maximum hits over reports was not applied: {misses}",
    )
    gaps = [GapRange("bindings/c/src/widget.c", 4, 4, "fixture")]
    misses, _ = find_misses(records, gaps)
    _require(
        condition=misses == [Miss("bindings/c/src/widget.c", 4, "line")],
        message=f"covered range did not isolate the missed line: {misses}",
    )
    gaps = [GapRange("bindings/c/src/absent.c", 1, 1, "fixture")]
    misses, errors = find_misses(records, gaps)
    _require(condition=not misses, message="absent declared path produced a miss")
    _require(
        condition=any("no coverage data" in error for error in errors),
        message="absent declared path was accepted without data",
    )


def _assert_suppression_failure(root: Path) -> None:
    _write_fixture(root)
    gap = root / "gaps.txt"
    gap.write_text("bindings/c/src/widget.c:2-2:fixture\n", encoding="utf-8")
    first = root / "miss.info"
    first.write_text(
        f"SF:{root}/bindings/c/src/widget.c\nDA:2,0\nBRDA:2,0,0,-\nend_of_record\n",
        encoding="utf-8",
    )
    suppressions = root / "suppressions.txt"
    suppressions.write_text(
        "bindings/c/src/widget.c:2:line:unreachable\n"
        "bindings/c/src/widget.c:2:branch:unobservable\n",
        encoding="utf-8",
    )
    gaps, errors = parse_gaps(gap, root)
    _require(condition=not errors, message=f"fixture gap set rejected: {errors}")
    records: dict[str, coverage_summary.FileCoverage] = {}
    coverage_summary.merge_reports(
        records,
        coverage_summary.parse_lcov(first, root),
    )
    parsed, errors = coverage_summary._parse_suppressions(  # noqa: SLF001 - exact parser
        suppressions,
        root,
    )
    _require(condition=not errors, message=f"fixture suppressions rejected: {errors}")
    _require(
        condition=not coverage_summary._apply_suppressions(  # noqa: SLF001 - exact policy
            records,
            parsed,
        ),
        message="fixture suppression application failed",
    )
    misses, _ = find_misses(records, gaps)
    _require(
        condition=misses == [],
        message=f"suppressed fixture still reported misses: {misses}",
    )
    records = {}
    coverage_summary.merge_reports(
        records,
        coverage_summary.parse_lcov(first, root),
    )
    misses, _ = find_misses(records, gaps)
    _require(
        condition=misses
        == [
            Miss("bindings/c/src/widget.c", 2, "branch", 0, 0),
            Miss("bindings/c/src/widget.c", 2, "line"),
        ],
        message=f"deleted suppression was not detected: {misses}",
    )


def _selftest() -> int:
    with tempfile.TemporaryDirectory() as directory:
        root = Path(directory)
        _assert_gap_parser(root)
        _assert_find_misses(root)
        _assert_suppression_failure(root)
    sys.stdout.write("coverage_missed_gate selftest: ok\n")
    return 0


def main(argv: Sequence[str]) -> int:
    """Run the gate or its selftest."""
    arguments = _parse_arguments(argv)
    if arguments.selftest:
        return _selftest()
    if not arguments.lcov or not arguments.suppressions or not arguments.gap_set:
        sys.stderr.write(
            "coverage: c-gaps: --lcov, --suppressions, and --gap-set are required\n",
        )
        return 1
    root = Path(arguments.root).resolve()
    records: dict[str, coverage_summary.FileCoverage] = {}
    for path in arguments.lcov:
        coverage_summary.merge_reports(
            records,
            coverage_summary.parse_lcov(Path(path), root),
        )
    suppressions, errors = coverage_summary._parse_suppressions(  # noqa: SLF001 - exact parser
        Path(arguments.suppressions),
        root,
    )
    if errors:
        return _report([], errors)
    policy_errors = coverage_summary._apply_suppressions(  # noqa: SLF001 - exact policy
        records,
        suppressions,
    )
    if policy_errors:
        return _report([], policy_errors)
    gaps, gap_errors = parse_gaps(Path(arguments.gap_set), root)
    if gap_errors:
        return _report([], gap_errors)
    misses, data_errors = find_misses(records, gaps)
    return _report(misses, data_errors)


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))
