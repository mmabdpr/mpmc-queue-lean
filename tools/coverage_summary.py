#!/usr/bin/env python3
# Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
# SPDX-License-Identifier: CPAL-1.0
"""Summarize lcov and Cobertura coverage for first-party source paths.

The coverage runner feeds this tool per-language reports.  It unions repeated
source records, filters paths with explicit regular expressions, prints a
deterministic per-file table, and optionally fails when a threshold is not met.
The same tool is the threshold gate used by the runner selftest.
"""

from __future__ import annotations

import argparse
import json
import re
import sys
import tempfile
from dataclasses import dataclass, field
from pathlib import Path
from typing import TYPE_CHECKING
from xml.etree import ElementTree as ET

if TYPE_CHECKING:
    from collections.abc import Sequence

_NO_BRANCH = "(none)"
_COBERTURA_MATCH = re.compile(r"\((?P<covered>\d+)/(?P<total>\d+)\)")
_DA_FIELDS = 2
_BRDA_FIELDS = 4


@dataclass
class FileCoverage:
    """Line and branch hits for one source file."""

    lines: dict[int, int] = field(default_factory=dict)
    branches: dict[tuple[int, int, int], int] = field(default_factory=dict)
    cobertura_branches_covered: int = 0
    cobertura_branches_total: int = 0

    def add_line(self, line: int, hits: int) -> None:
        """Record the maximum hit count seen for one line."""
        self.lines[line] = max(self.lines.get(line, 0), hits)

    def add_branch(self, key: tuple[int, int, int], taken: int) -> None:
        """Record the maximum hit count seen for one branch."""
        self.branches[key] = max(self.branches.get(key, -1), taken)

    def branch_counts(self) -> tuple[int, int]:
        """Return covered and total branches."""
        if self.branches:
            covered = sum(1 for taken in self.branches.values() if taken > 0)
            return covered, len(self.branches)
        return self.cobertura_branches_covered, self.cobertura_branches_total

    def merge(self, other: FileCoverage) -> None:
        """Union another record for the same file into this one."""
        for line, hits in other.lines.items():
            self.add_line(line, hits)
        for key, taken in other.branches.items():
            self.add_branch(key, taken)
        self.cobertura_branches_covered = max(
            self.cobertura_branches_covered,
            other.cobertura_branches_covered,
        )
        self.cobertura_branches_total = max(
            self.cobertura_branches_total,
            other.cobertura_branches_total,
        )


@dataclass(frozen=True)
class Summary:
    """Aggregated line and branch totals for one report."""

    lines_covered: int
    lines_total: int
    branches_covered: int
    branches_total: int

    def line_percent(self) -> float:
        """Return line coverage as a percentage."""
        return _percent(self.lines_covered, self.lines_total)

    def branch_percent(self) -> float:
        """Return branch coverage as a percentage."""
        return _percent(self.branches_covered, self.branches_total)


def _percent(covered: int, total: int) -> float:
    return 100.0 if total == 0 else 100.0 * covered / total


def _as_int(value: str) -> int:
    try:
        return int(value, 10)
    except ValueError:
        return -1


def _trim_absolute_path(raw: str, root: Path) -> str | None:
    path = Path(raw)
    candidate = path if path.is_absolute() else root / path
    try:
        return candidate.resolve().relative_to(root.resolve()).as_posix()
    except (OSError, ValueError):
        return None


def _record_for(
    records: dict[str, FileCoverage],
    raw: str,
    root: Path,
) -> FileCoverage | None:
    relative = _trim_absolute_path(raw, root)
    if relative is None:
        return None
    return records.setdefault(relative, FileCoverage())


def _record_for_cobertura(
    records: dict[str, FileCoverage],
    filename: str,
    sources: Sequence[str],
    root: Path,
) -> FileCoverage | None:
    path = Path(filename)
    candidates = (
        [path] if path.is_absolute() else [Path(source) / path for source in sources]
    )
    if not path.is_absolute():
        candidates.append(root / path)
    for candidate in candidates:
        relative = _trim_absolute_path(str(candidate), root)
        if relative is None:
            continue
        if candidate.exists() or len(candidates) == 1:
            return records.setdefault(relative, FileCoverage())
    for candidate in candidates:
        relative = _trim_absolute_path(str(candidate), root)
        if relative is not None:
            return records.setdefault(relative, FileCoverage())
    return None


def parse_lcov(path: Path, root: Path) -> dict[str, FileCoverage]:
    """Parse one lcov trace file and normalize its source paths."""
    records: dict[str, FileCoverage] = {}
    current: FileCoverage | None = None
    for raw_line in path.read_text(encoding="utf-8").splitlines():
        if raw_line.startswith("SF:"):
            current = _record_for(records, raw_line[3:], root)
        elif current is None:
            continue
        elif raw_line.startswith("DA:"):
            fields = raw_line[3:].split(",")
            if len(fields) >= _DA_FIELDS:
                current.add_line(_as_int(fields[0]), _as_int(fields[1]))
        elif raw_line.startswith("BRDA:"):
            fields = raw_line[5:].split(",")
            if len(fields) >= _BRDA_FIELDS:
                taken = -1 if fields[3] == "-" else _as_int(fields[3])
                current.add_branch(
                    (_as_int(fields[0]), _as_int(fields[1]), _as_int(fields[2])),
                    taken,
                )
        elif raw_line == "end_of_record":
            current = None
    return records


def _local_name(tag: str) -> str:
    return tag.rsplit("}", maxsplit=1)[-1]


def _class_filename(element: ET.Element) -> str | None:
    for key, value in element.attrib.items():
        if _local_name(key) == "filename":
            return value
    return None


def _class_branches(line: ET.Element) -> tuple[int, int]:
    for key, value in line.attrib.items():
        if _local_name(key) == "condition-coverage":
            match = _COBERTURA_MATCH.search(value)
            if match is not None:
                return int(match.group("covered")), int(match.group("total"))
    return 0, 0


def parse_cobertura(path: Path, root: Path) -> dict[str, FileCoverage]:
    """Parse one Cobertura XML report and normalize its source paths."""
    records: dict[str, FileCoverage] = {}
    tree = ET.parse(path)  # noqa: S314 - trusted local report
    sources = [
        element.text
        for element in tree.iter()
        if _local_name(element.tag) == "source" and element.text
    ]
    for element in tree.iter():
        if _local_name(element.tag) != "class":
            continue
        filename = _class_filename(element)
        if filename is None:
            continue
        current = _record_for_cobertura(records, filename, sources, root)
        if current is None:
            continue
        lines_element = next(
            (child for child in element if _local_name(child.tag) == "lines"),
            None,
        )
        if lines_element is None:
            continue
        seen_lines: set[int] = set()
        for child in lines_element:
            if _local_name(child.tag) != "line":
                continue
            number = next(
                (
                    value
                    for key, value in child.attrib.items()
                    if _local_name(key) == "number"
                ),
                None,
            )
            hits = next(
                (
                    value
                    for key, value in child.attrib.items()
                    if _local_name(key) == "hits"
                ),
                None,
            )
            if number is None or hits is None:
                continue
            line_number = _as_int(number)
            if line_number in seen_lines:
                continue
            seen_lines.add(line_number)
            current.add_line(line_number, _as_int(hits))
            covered, total = _class_branches(child)
            current.cobertura_branches_covered += covered
            current.cobertura_branches_total += total
    return records


def merge_reports(
    records: dict[str, FileCoverage],
    incoming: dict[str, FileCoverage],
) -> None:
    """Union one report into the accumulated records."""
    for path, coverage in incoming.items():
        records.setdefault(path, FileCoverage()).merge(coverage)


def selected_paths(
    records: dict[str, FileCoverage],
    includes: Sequence[str],
    excludes: Sequence[str],
) -> dict[str, FileCoverage]:
    """Filter records with search-style regular expressions."""
    include_patterns = [re.compile(pattern) for pattern in includes]
    exclude_patterns = [re.compile(pattern) for pattern in excludes]
    selected: dict[str, FileCoverage] = {}
    for path in sorted(records):
        if include_patterns and not any(
            pattern.search(path) for pattern in include_patterns
        ):
            continue
        if any(pattern.search(path) for pattern in exclude_patterns):
            continue
        selected[path] = records[path]
    return selected


def summarize(records: dict[str, FileCoverage]) -> Summary:
    """Aggregate line and branch counts over the selected records."""
    lines_covered = 0
    lines_total = 0
    branches_covered = 0
    branches_total = 0
    for coverage in records.values():
        lines_total += len(coverage.lines)
        lines_covered += sum(1 for hits in coverage.lines.values() if hits > 0)
        covered, total = coverage.branch_counts()
        branches_covered += covered
        branches_total += total
    return Summary(lines_covered, lines_total, branches_covered, branches_total)


def render_table(
    label: str,
    records: dict[str, FileCoverage],
    overall: Summary,
) -> str:
    """Render the deterministic text report."""
    width = max((len(path) for path in records), default=4)
    lines = [f"coverage: {label}"]
    header = f"{'file'.ljust(width)}  {'lines'.rjust(20)}  {'branches'.rjust(20)}"
    lines.extend([header, "-" * len(header)])
    for path, coverage in records.items():
        covered = sum(1 for hits in coverage.lines.values() if hits > 0)
        covered_branches, total_branches = coverage.branch_counts()
        lines_line = (
            f"{format(_percent(covered, len(coverage.lines)), '.2f')}% "
            f"({covered}/{len(coverage.lines)})"
        )
        if total_branches:
            branch_line = (
                f"{format(_percent(covered_branches, total_branches), '.2f')}% "
                f"({covered_branches}/{total_branches})"
            )
        else:
            branch_line = _NO_BRANCH
        lines.append(
            f"{path.ljust(width)}  {lines_line.rjust(20)}  {branch_line.rjust(20)}"
        )
    lines.append("-" * len(header))
    if overall.branches_total:
        branch_total = (
            f"{overall.branch_percent():.2f}% "
            f"({overall.branches_covered}/{overall.branches_total})"
        )
    else:
        branch_total = _NO_BRANCH
    total_line = (
        f"TOTAL lines {overall.line_percent():.2f}% "
        f"({overall.lines_covered}/{overall.lines_total})  "
        f"branches {branch_total}"
    )
    lines.append(total_line)
    return "\n".join(lines) + "\n"


def _json_report(
    label: str,
    records: dict[str, FileCoverage],
    overall: Summary,
) -> dict[str, object]:
    files = []
    for path, coverage in records.items():
        covered = sum(1 for hits in coverage.lines.values() if hits > 0)
        covered_branches, total_branches = coverage.branch_counts()
        files.append(
            {
                "path": path,
                "lines_covered": covered,
                "lines_total": len(coverage.lines),
                "branches_covered": covered_branches,
                "branches_total": total_branches,
            },
        )
    return {
        "label": label,
        "files": files,
        "totals": {
            "lines_covered": overall.lines_covered,
            "lines_total": overall.lines_total,
            "branches_covered": overall.branches_covered,
            "branches_total": overall.branches_total,
        },
    }


def threshold_errors(
    overall: Summary,
    min_lines: float,
    min_branches: float,
    *,
    require_data: bool,
) -> list[str]:
    """Return every threshold or data-presence violation."""
    errors = []
    if require_data and overall.lines_total == 0:
        errors.append("no measured lines")
    if overall.lines_total and overall.line_percent() < min_lines:
        errors.append(
            f"line coverage {overall.line_percent():.2f}% < {min_lines:.2f}%",
        )
    if (
        overall.branches_total
        and min_branches > 0
        and overall.branch_percent() < min_branches
    ):
        errors.append(
            f"branch coverage {overall.branch_percent():.2f}% < {min_branches:.2f}%",
        )
    return errors


def _collect(
    lcov_paths: Sequence[Path],
    cobertura_paths: Sequence[Path],
    root: Path,
) -> dict[str, FileCoverage]:
    records: dict[str, FileCoverage] = {}
    for path in lcov_paths:
        merge_reports(records, parse_lcov(path, root))
    for path in cobertura_paths:
        merge_reports(records, parse_cobertura(path, root))
    return records


def _write_outputs(
    label: str,
    records: dict[str, FileCoverage],
    overall: Summary,
    json_path: Path | None,
    text_path: Path | None,
) -> None:
    text = render_table(label, records, overall)
    if text_path is not None:
        text_path.write_text(text, encoding="utf-8")
    if json_path is not None:
        payload = _json_report(label, records, overall)
        json_path.write_text(
            json.dumps(payload, indent=2, sort_keys=True) + "\n",
            encoding="utf-8",
        )
    sys.stdout.write(text)


def _threshold_from_args(arguments: argparse.Namespace) -> int:
    root = Path(arguments.root).resolve()
    records = _collect(
        [Path(path) for path in arguments.lcov],
        [Path(path) for path in arguments.cobertura],
        root,
    )
    selected = selected_paths(records, arguments.include, arguments.exclude)
    overall = summarize(selected)
    _write_outputs(
        arguments.label,
        selected,
        overall,
        Path(arguments.json) if arguments.json else None,
        Path(arguments.text) if arguments.text else None,
    )
    errors = threshold_errors(
        overall,
        arguments.min_lines,
        arguments.min_branches,
        require_data=arguments.require_data,
    )
    for error in errors:
        sys.stderr.write(f"coverage_summary: {error}\n")
    return 1 if errors else 0


def _selftest() -> int:
    fixture = (
        "SF:{root}/selftest.c\n"
        "DA:1,1\n"
        "DA:2,0\n"
        "BRDA:1,0,0,1\n"
        "BRDA:1,0,1,0\n"
        "end_of_record\n"
    )
    with tempfile.TemporaryDirectory() as directory:
        root = Path(directory)
        report = root / "selftest.info"
        report.write_text(fixture.format(root=root), encoding="utf-8")
        records = parse_lcov(report, root)
        overall = summarize(records)
        if (overall.lines_covered, overall.lines_total) != (1, 2):
            message = "coverage_summary selftest: wrong line totals"
            raise SystemExit(message)
        if (overall.branches_covered, overall.branches_total) != (1, 2):
            message = "coverage_summary selftest: wrong branch totals"
            raise SystemExit(message)
        if not threshold_errors(overall, 100.0, 100.0, require_data=True):
            message = "coverage_summary selftest: threshold did not fail"
            raise SystemExit(message)
        if threshold_errors(overall, 50.0, 50.0, require_data=True):
            message = "coverage_summary selftest: threshold rejected ok data"
            raise SystemExit(message)
        cobertura = root / "selftest.xml"
        cobertura.write_text(
            (
                "<coverage><sources><source>"
                f"{root}"
                "</source></sources><packages><package><classes>"
                '<class filename="selftest.c"><methods><method name="m">'
                '<lines><line number="1" hits="1" branch="true" '
                'condition-coverage="50% (1/2)" /></lines></method>'
                "</methods><lines>"
                '<line number="1" hits="1" branch="true" '
                'condition-coverage="50% (1/2)" />'
                '<line number="2" hits="0" branch="true" '
                'condition-coverage="0% (0/2)" />'
                '<line number="2" hits="0" branch="true" '
                'condition-coverage="0% (0/2)" />'
                "</lines></class></classes></package></packages></coverage>"
            ),
            encoding="utf-8",
        )
        cobertura_records = parse_cobertura(cobertura, root)
        cobertura_overall = summarize(cobertura_records)
        if (cobertura_overall.lines_covered, cobertura_overall.lines_total) != (
            1,
            2,
        ):
            message = "coverage_summary selftest: wrong Cobertura line totals"
            raise SystemExit(message)
        if (
            cobertura_overall.branches_covered,
            cobertura_overall.branches_total,
        ) != (1, 4):
            message = "coverage_summary selftest: wrong Cobertura branch totals"
            raise SystemExit(message)
    sys.stdout.write("coverage_summary selftest: ok\n")
    return 0


def build_parser() -> argparse.ArgumentParser:
    """Build the command-line parser."""
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--selftest", action="store_true")
    parser.add_argument("--label", default="coverage")
    parser.add_argument("--root", default=".")
    parser.add_argument("--lcov", action="extend", nargs="+", default=[])
    parser.add_argument("--cobertura", action="extend", nargs="+", default=[])
    parser.add_argument("--include", action="append", default=[])
    parser.add_argument("--exclude", action="append", default=[])
    parser.add_argument("--min-lines", type=float, default=0.0)
    parser.add_argument("--min-branches", type=float, default=0.0)
    parser.add_argument("--require-data", action="store_true")
    parser.add_argument("--json")
    parser.add_argument("--text")
    return parser


def main(argv: Sequence[str]) -> int:
    """Run the summarizer or its selftest."""
    arguments = build_parser().parse_args(argv)
    if arguments.selftest:
        return _selftest()
    return _threshold_from_args(arguments)


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))
