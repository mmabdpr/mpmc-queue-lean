#!/usr/bin/env python3
# Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
# SPDX-License-Identifier: CPAL-1.0
"""Fail when a declared in-scope range has a missed item.

The C and C++ coverage lanes measure first-party trees, but only an explicit
checked-in subset is claimed complete.  This gate reads that gap set, reuses
the exact lcov accounting in ``coverage_summary.py`` (branch key
``(line, block, branch)``, maximum hits over every report, and ``BRDA:...,-``
is a miss), and fails when a declared line or branch is missed.  It names the
exact ``file:line:kind`` instead of relying on a reviewer.  There is no
suppression mechanism: the missed item must be covered.  The gate never
widens the check to the whole tree.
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
_DEFAULT_LABEL = "c-gaps"
_DEFAULT_FIRST_PARTY_PREFIXES = ("bindings/c/include/", "bindings/c/src/")


@dataclass(frozen=True)
class GapRange:
    """One explicitly declared in-scope range of a first-party source."""

    path: str
    start: int
    end: int
    reason: str


@dataclass(frozen=True)
class GapPolicy:
    """Declared gap-set file and the path policy it is validated against."""

    path: Path
    prefixes: tuple[str, ...]
    language: str


@dataclass(frozen=True, order=True)
class Miss:
    """One missed line or branch inside a declared range."""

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
    number: int,
    root: Path,
    policy: GapPolicy,
) -> tuple[GapRange | None, list[str]]:
    errors: list[str] = []
    fields = text.split(":", maxsplit=_GAP_FIELDS - 1)
    if len(fields) != _GAP_FIELDS:
        return None, [f"{policy.path}:{number}: expected path:start-end:reason"]
    raw_path, raw_range, raw_reason = fields
    reason = raw_reason.strip()
    range_lines = _parse_range(raw_range)
    if (
        coverage_summary._first_party_path(  # noqa: SLF001 - reuse the exact path policy
            raw_path,
            root,
            policy.prefixes,
        )
        is None
    ):
        errors.append(
            f"{policy.path}:{number}: {raw_path!r} is not an existing exact "
            f"first-party {policy.language} source or header path",
        )
    if range_lines is None:
        errors.append(
            f"{policy.path}:{number}: {raw_range!r} is not one start-end range "
            "of positive decimal lines",
        )
    if not reason:
        errors.append(f"{policy.path}:{number}: a non-empty reason is required")
    if errors or range_lines is None:
        return None, errors
    return GapRange(raw_path, range_lines[0], range_lines[1], reason), errors


def parse_gaps(
    path: Path,
    root: Path,
    prefixes: tuple[str, ...] = _DEFAULT_FIRST_PARTY_PREFIXES,
    language: str = "C",
) -> tuple[list[GapRange], list[str]]:
    """Parse and validate the checked-in ``path:start-end:reason`` gap set."""
    gaps: list[GapRange] = []
    errors: list[str] = []
    policy = GapPolicy(path, prefixes, language)
    for number, raw in enumerate(path.read_text(encoding="utf-8").splitlines(), 1):
        text = raw.strip()
        if not text or text.startswith("#"):
            continue
        gap, record_errors = _parse_gap_record(text, number, root, policy)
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


def _report(
    misses: Sequence[Miss],
    errors: Sequence[str],
    label: str = _DEFAULT_LABEL,
) -> int:
    for error in errors:
        sys.stderr.write(f"coverage: {label}: {error}\n")
    for miss in misses:
        detail = (
            f" (block {miss.block} branch {miss.branch})"
            if miss.kind == "branch"
            else ""
        )
        sys.stderr.write(
            f"coverage: {label}: {miss.path}:{miss.line}:{miss.kind}{detail} "
            "is a missed item in a declared in-scope range\n",
        )
        sys.stderr.write(
            f"coverage: {label}: fix: cover it; coverage suppressions are "
            "not permitted\n",
        )
    return 1 if misses or errors else 0


def _parse_arguments(argv: Sequence[str]) -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--selftest", action="store_true")
    parser.add_argument("--root", default=".")
    parser.add_argument("--lcov", action="extend", nargs="+", default=[])
    parser.add_argument("--gap-set")
    parser.add_argument("--label", default=_DEFAULT_LABEL)
    parser.add_argument(
        "--first-party-prefix",
        action="append",
        dest="first_party_prefixes",
        help=(
            "exact repository-relative prefix a declared path must start with; "
            "repeat for multiple prefixes (default: the first-party C prefixes)"
        ),
    )
    parser.add_argument(
        "--language",
        default="C",
        choices=("C", "C++"),
        help="language named in a rejected declared path diagnostic",
    )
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
        ("bindings/cpp/include/mpmc/widget.hpp:1-1:cpp\n", "exact first-party C"),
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


def _assert_cpp_gap_parser(root: Path) -> None:
    header = root / "bindings/cpp/include/mpmc/widget.hpp"
    header.parent.mkdir(parents=True, exist_ok=True)
    header.write_text("", encoding="utf-8")
    policy = root / "cpp-gaps.txt"
    policy.write_text(
        "bindings/cpp/include/mpmc/widget.hpp:1-3:measured range\n"
        "bindings/cpp/include/mpmc/widget.hpp:4-4:one line\n",
        encoding="utf-8",
    )
    gaps, errors = parse_gaps(
        policy,
        root,
        prefixes=("bindings/cpp/include/",),
        language="C++",
    )
    _require(condition=not errors, message=f"valid C++ gap set rejected: {errors}")
    _require(
        condition=[(gap.start, gap.end) for gap in gaps] == [(1, 3), (4, 4)],
        message="valid C++ gap set did not parse both ranges",
    )
    cases = (
        ("bindings/c/src/widget.c:1-1:c\n", "first-party C++"),
        ("bindings/cpp/include/*.hpp:1-1:glob\n", "exact first-party C++"),
    )
    for text, expected in cases:
        policy.write_text(text, encoding="utf-8")
        _, errors = parse_gaps(
            policy,
            root,
            prefixes=("bindings/cpp/include/",),
            language="C++",
        )
        _require(
            condition=any(expected in error for error in errors),
            message=f"invalid C++ gap set was accepted: {text!r}",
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


def _selftest() -> int:
    with tempfile.TemporaryDirectory() as directory:
        root = Path(directory)
        _assert_gap_parser(root)
        _assert_cpp_gap_parser(root)
        _assert_find_misses(root)
    sys.stdout.write("coverage_missed_gate selftest: ok\n")
    return 0


def main(argv: Sequence[str]) -> int:
    """Run the gate or its selftest."""
    arguments = _parse_arguments(argv)
    if arguments.selftest:
        return _selftest()
    if not arguments.lcov or not arguments.gap_set:
        sys.stderr.write(
            "coverage: c-gaps: --lcov and --gap-set are required\n",
        )
        return 1
    root = Path(arguments.root).resolve()
    records: dict[str, coverage_summary.FileCoverage] = {}
    for path in arguments.lcov:
        coverage_summary.merge_reports(
            records,
            coverage_summary.parse_lcov(Path(path), root),
        )
    prefixes = tuple(
        arguments.first_party_prefixes or _DEFAULT_FIRST_PARTY_PREFIXES,
    )
    gaps, gap_errors = parse_gaps(
        Path(arguments.gap_set),
        root,
        prefixes=prefixes,
        language=arguments.language,
    )
    if gap_errors:
        return _report([], gap_errors, arguments.label)
    misses, data_errors = find_misses(records, gaps)
    return _report(misses, data_errors, arguments.label)


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))
