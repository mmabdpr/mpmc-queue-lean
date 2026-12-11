#!/usr/bin/env python3
# Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
# SPDX-License-Identifier: CPAL-1.0
"""Summarize lcov and Cobertura coverage for first-party source paths.

The coverage runner feeds this tool per-language reports.  It unions repeated
source records, applies exact reviewed suppressions and generated-file
exclusions from the checked-in policy files, filters paths with explicit regular
expressions, prints a deterministic per-file table, and optionally fails when a
threshold is not met.  The same tool is the threshold gate used by the runner
selftest.
"""

from __future__ import annotations

import argparse
import contextlib
import io
import json
import re
import runpy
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
_FIRST_PARTY_C_PREFIXES = ("bindings/c/include/", "bindings/c/src/")
_SUPPRESSION_KINDS = frozenset({"line", "branch"})
_SUPPRESSION_FIELDS = 4
_PATH_GLOB_CHARS = frozenset("*?[]{}")
_DECIMAL_LINE = re.compile(r"[1-9][0-9]*")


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


@dataclass(frozen=True)
class SuppressionRecord:
    """One exact reviewed coverage suppression."""

    path: str
    line: int
    kind: str
    reason: str


@dataclass(frozen=True)
class GeneratedExclusion:
    """One exact generated source path excluded from coverage."""

    path: str
    reason: str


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


def _is_exact_first_party_c_path(raw: str) -> bool:
    """Return whether the path is an exact first-party C source path."""
    if (
        not raw
        or raw.startswith("-")
        or "\\" in raw
        or any(character in _PATH_GLOB_CHARS for character in raw)
    ):
        return False
    candidate = Path(raw)
    if candidate.is_absolute() or ".." in candidate.parts:
        return False
    return candidate.as_posix() == raw and raw.startswith(_FIRST_PARTY_C_PREFIXES)


def _first_party_c_path(raw: str, root: Path) -> str | None:
    """Return the exact repository-relative path, or None when invalid."""
    if not _is_exact_first_party_c_path(raw):
        return None
    resolved = (root / Path(raw)).resolve()
    if not resolved.is_file():
        return None
    try:
        resolved.relative_to(root.resolve())
    except ValueError:
        return None
    return raw


def _parse_suppressions(
    path: Path,
    root: Path,
) -> tuple[list[SuppressionRecord], list[str]]:
    """Parse and validate the exact suppression policy file."""
    records: list[SuppressionRecord] = []
    errors: list[str] = []
    seen: set[tuple[str, int, str]] = set()
    for number, raw in enumerate(path.read_text(encoding="utf-8").splitlines(), 1):
        text = raw.strip()
        if not text or text.startswith("#"):
            continue
        fields = text.split(":", maxsplit=_SUPPRESSION_FIELDS - 1)
        if len(fields) != _SUPPRESSION_FIELDS:
            errors.append(f"{path}:{number}: expected path:line:kind:reason")
            continue
        raw_path, raw_line, kind, raw_reason = fields
        reason = raw_reason.strip()
        valid = True
        if _first_party_c_path(raw_path, root) is None:
            errors.append(
                f"{path}:{number}: {raw_path!r} is not an existing exact "
                "first-party C source or header path",
            )
            valid = False
        line = _as_int(raw_line)
        if _DECIMAL_LINE.fullmatch(raw_line) is None or line <= 0:
            errors.append(
                f"{path}:{number}: {raw_line!r} is not one positive decimal line",
            )
            valid = False
        if kind not in _SUPPRESSION_KINDS:
            errors.append(
                f"{path}:{number}: unknown kind {kind!r}; expected line or branch",
            )
            valid = False
        if not reason:
            errors.append(f"{path}:{number}: a non-empty reason is required")
            valid = False
        if not valid:
            continue
        key = (raw_path, line, kind)
        if key in seen:
            errors.append(f"{path}:{number}: duplicate suppression record")
            continue
        seen.add(key)
        records.append(SuppressionRecord(raw_path, line, kind, reason))
    return records, errors


def _parse_generated(
    path: Path,
    root: Path,
) -> tuple[list[GeneratedExclusion], list[str]]:
    """Parse and validate the exact generated-file exclusion policy."""
    exclusions: list[GeneratedExclusion] = []
    errors: list[str] = []
    seen: set[str] = set()
    for number, raw in enumerate(path.read_text(encoding="utf-8").splitlines(), 1):
        text = raw.strip()
        if not text or text.startswith("#"):
            continue
        raw_path, separator, raw_reason = text.partition(":")
        reason = raw_reason.strip()
        valid = True
        if not separator or not reason:
            errors.append(f"{path}:{number}: expected path:reason")
            valid = False
        if _first_party_c_path(raw_path, root) is None:
            errors.append(
                f"{path}:{number}: {raw_path!r} is not an existing exact "
                "first-party C source or header path",
            )
            valid = False
        if not valid:
            continue
        if raw_path in seen:
            errors.append(f"{path}:{number}: duplicate generated exclusion")
            continue
        seen.add(raw_path)
        exclusions.append(GeneratedExclusion(raw_path, reason))
    return exclusions, errors


def _apply_line_suppression(
    coverage: FileCoverage,
    suppression: SuppressionRecord,
) -> str | None:
    label = f"{suppression.path}:{suppression.line}"
    hits = coverage.lines.get(suppression.line)
    if hits is None:
        return f"{label}: stale line suppression; line is not in the report"
    if hits > 0:
        return f"{label}: line is already covered; suppressions must target a miss"
    del coverage.lines[suppression.line]
    return None


def _apply_branch_suppression(
    coverage: FileCoverage,
    suppression: SuppressionRecord,
) -> str | None:
    label = f"{suppression.path}:{suppression.line}"
    uncovered = [
        key
        for key, taken in coverage.branches.items()
        if key[0] == suppression.line and taken <= 0
    ]
    if not uncovered:
        return f"{label}: stale branch suppression; no uncovered branch on this line"
    if len(uncovered) > 1:
        return (
            f"{label}: branch suppression matches {len(uncovered)} uncovered "
            "branches; one record must name exactly one"
        )
    del coverage.branches[uncovered[0]]
    return None


def _apply_suppressions(
    records: dict[str, FileCoverage],
    suppressions: Sequence[SuppressionRecord],
) -> list[str]:
    errors: list[str] = []
    for suppression in suppressions:
        coverage = records.get(suppression.path)
        if coverage is None:
            label = f"{suppression.path}:{suppression.line}"
            errors.append(
                f"{label}: stale {suppression.kind} suppression; "
                "file is not in the report",
            )
            continue
        if suppression.kind == "line":
            error = _apply_line_suppression(coverage, suppression)
        else:
            error = _apply_branch_suppression(coverage, suppression)
        if error is not None:
            errors.append(error)
    return errors


def _exclude_generated(
    records: dict[str, FileCoverage],
    exclusions: Sequence[GeneratedExclusion],
) -> list[str]:
    errors: list[str] = []
    for exclusion in exclusions:
        if exclusion.path not in records:
            errors.append(
                f"{exclusion.path}: stale generated exclusion; "
                "file is not in the report",
            )
            continue
        del records[exclusion.path]
    return errors


def _apply_policy(
    arguments: argparse.Namespace,
    records: dict[str, FileCoverage],
    root: Path,
) -> list[str]:
    errors: list[str] = []
    if arguments.generated_policy:
        try:
            exclusions, parse_errors = _parse_generated(
                Path(arguments.generated_policy),
                root,
            )
        except OSError as error:
            return [f"cannot read generated policy: {error}"]
        errors.extend(parse_errors)
        if not parse_errors:
            errors.extend(_exclude_generated(records, exclusions))
    if arguments.suppressions:
        try:
            suppressions, parse_errors = _parse_suppressions(
                Path(arguments.suppressions),
                root,
            )
        except OSError as error:
            return [f"cannot read suppressions: {error}"]
        errors.extend(parse_errors)
        if not parse_errors:
            errors.extend(_apply_suppressions(records, suppressions))
    return errors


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
    policy_errors = _apply_policy(arguments, records, root)
    if policy_errors:
        for error in policy_errors:
            sys.stderr.write(f"coverage_summary: {error}\n")
        return 1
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


def _require(*, condition: bool, message: str) -> None:
    """Raise a deterministic selftest failure when a check does not hold."""
    if not condition:
        formatted = f"coverage_summary suppressions selftest: {message}"
        raise SystemExit(formatted)


def _write_policy(root: Path, text: str) -> Path:
    path = root / "policy.txt"
    path.write_text(text, encoding="utf-8")
    return path


def _parse_fixture_policy(
    root: Path,
    text: str,
) -> tuple[list[SuppressionRecord], list[str]]:
    return _parse_suppressions(_write_policy(root, text), root)


def _write_fixture_files(root: Path) -> None:
    for relative in (
        "bindings/c/src/widget.c",
        "bindings/c/tests/widget.c",
        "bindings/c/include/mpmc/detail/kernel.inc",
        "bindings/c/include/mpmc/detail/kernel.inc.bak",
        "bindings/c/include/mpmc/detail/other.inc",
        "bindings/c/include/mpmc/detail/missing.inc",
        "bindings/cpp/include/widget.hpp",
        "Mpmc/Kernel.lean",
    ):
        path = root / relative
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text("", encoding="utf-8")


def _fixture_records(root: Path) -> dict[str, FileCoverage]:
    report = root / "widget.info"
    report.write_text(
        f"SF:{root}/bindings/c/src/widget.c\n"
        "DA:1,1\n"
        "DA:2,0\n"
        "DA:3,0\n"
        "DA:4,1\n"
        "BRDA:3,0,0,0\n"
        "BRDA:3,0,1,4\n"
        "end_of_record\n",
        encoding="utf-8",
    )
    return parse_lcov(report, root)


def _multiple_branch_records(root: Path) -> dict[str, FileCoverage]:
    report = root / "multiple.info"
    report.write_text(
        f"SF:{root}/bindings/c/src/widget.c\n"
        "DA:5,0\n"
        "BRDA:5,0,0,0\n"
        "BRDA:5,1,0,0\n"
        "end_of_record\n",
        encoding="utf-8",
    )
    return parse_lcov(report, root)


def _generated_fixture_records(root: Path) -> dict[str, FileCoverage]:
    report = root / "generated.info"
    paths = (
        root / "bindings/c/include/mpmc/detail/kernel.inc",
        root / "bindings/c/include/mpmc/detail/kernel.inc.bak",
        root / "bindings/c/include/mpmc/detail/other.inc",
    )
    report.write_text(
        "".join(f"SF:{path}\nDA:1,0\nend_of_record\n" for path in paths),
        encoding="utf-8",
    )
    return parse_lcov(report, root)


def _assert_single_item_removal(root: Path) -> None:
    records = _fixture_records(root)
    suppressions, errors = _parse_fixture_policy(
        root,
        "bindings/c/src/widget.c:2:line:line 2 is unreachable\n",
    )
    _require(condition=not errors, message=f"valid line policy rejected: {errors}")
    apply_errors = _apply_suppressions(records, suppressions)
    _require(
        condition=not apply_errors,
        message=f"valid line suppression failed: {apply_errors}",
    )
    coverage = records["bindings/c/src/widget.c"]
    _require(
        condition=sorted(coverage.lines) == [1, 3, 4],
        message="line suppression did not remove exactly line 2",
    )
    _require(
        condition=coverage.branches == {(3, 0, 0): 0, (3, 0, 1): 4},
        message="line suppression changed branch records",
    )

    records = _fixture_records(root)
    suppressions, errors = _parse_fixture_policy(
        root,
        "bindings/c/src/widget.c:3:branch:the crash edge is unobservable\n",
    )
    _require(condition=not errors, message=f"valid branch policy rejected: {errors}")
    apply_errors = _apply_suppressions(records, suppressions)
    _require(
        condition=not apply_errors,
        message=f"valid branch suppression failed: {apply_errors}",
    )
    coverage = records["bindings/c/src/widget.c"]
    _require(
        condition=sorted(coverage.lines) == [1, 2, 3, 4],
        message="branch suppression changed line records",
    )
    _require(
        condition=coverage.branches == {(3, 0, 1): 4},
        message="branch suppression did not remove exactly the uncovered branch",
    )


def _assert_threshold_after_policy(root: Path) -> None:
    records = _fixture_records(root)
    before = threshold_errors(
        summarize(records),
        100.0,
        100.0,
        require_data=True,
    )
    _require(condition=bool(before), message="fixture passed 100% before suppressions")
    suppressions, errors = _parse_fixture_policy(
        root,
        "bindings/c/src/widget.c:2:line:unreachable\n"
        "bindings/c/src/widget.c:3:line:unreachable\n"
        "bindings/c/src/widget.c:3:branch:unreachable\n",
    )
    _require(condition=not errors, message=f"valid threshold policy rejected: {errors}")
    apply_errors = _apply_suppressions(records, suppressions)
    _require(
        condition=not apply_errors,
        message=f"valid threshold suppression failed: {apply_errors}",
    )
    after = threshold_errors(
        summarize(records),
        100.0,
        100.0,
        require_data=True,
    )
    _require(
        condition=not after,
        message=f"100% gate failed after valid suppressions: {after}",
    )


def _assert_suppression_rejections(root: Path) -> None:
    cases = (
        ("bindings/c/src/widget.c:2:line:\n", "non-empty reason"),
        ("bindings/c/src/widget.c:2:function:reason\n", "unknown kind"),
        ("bindings/c/src/*.c:2:line:reason\n", "exact first-party C"),
        ("bindings/c/tests/widget.c:2:line:reason\n", "exact first-party C"),
        (
            "bindings/cpp/include/widget.hpp:2:line:reason\n",
            "exact first-party C",
        ),
        ("bindings/c/src/widget.c:1-3:line:reason\n", "positive decimal line"),
        (
            "bindings/c/src/widget.c:line:file-level\n",
            "expected path:line:kind:reason",
        ),
        (
            (
                "bindings/c/src/widget.c:2:line:first\n"
                "bindings/c/src/widget.c:2:line:second\n"
            ),
            "duplicate suppression",
        ),
    )
    for text, expected in cases:
        _, errors = _parse_fixture_policy(root, text)
        _require(
            condition=any(expected in error for error in errors),
            message=f"invalid suppression was accepted: {text!r}",
        )

    stale_line, errors = _parse_fixture_policy(
        root,
        "bindings/c/src/widget.c:99:line:stale\n",
    )
    _require(
        condition=not errors, message=f"stale line policy rejected at parse: {errors}"
    )
    apply_errors = _apply_suppressions(_fixture_records(root), stale_line)
    _require(
        condition=any("stale line" in error for error in apply_errors),
        message="stale line suppression was accepted",
    )

    stale_branch, errors = _parse_fixture_policy(
        root,
        "bindings/c/src/widget.c:1:branch:no edge here\n",
    )
    _require(
        condition=not errors, message=f"stale branch policy rejected at parse: {errors}"
    )
    apply_errors = _apply_suppressions(_fixture_records(root), stale_branch)
    _require(
        condition=any("no uncovered branch" in error for error in apply_errors),
        message="stale branch suppression was accepted",
    )

    covered_line, errors = _parse_fixture_policy(
        root,
        "bindings/c/src/widget.c:1:line:already covered\n",
    )
    _require(
        condition=not errors, message=f"covered line policy rejected at parse: {errors}"
    )
    apply_errors = _apply_suppressions(_fixture_records(root), covered_line)
    _require(
        condition=any("already covered" in error for error in apply_errors),
        message="covered line suppression was accepted",
    )

    stale_file, errors = _parse_fixture_policy(
        root,
        "bindings/c/include/mpmc/detail/other.inc:1:line:not in report\n",
    )
    _require(
        condition=not errors, message=f"stale file policy rejected at parse: {errors}"
    )
    apply_errors = _apply_suppressions(_fixture_records(root), stale_file)
    _require(
        condition=any("file is not in the report" in error for error in apply_errors),
        message="suppression for an absent file was accepted",
    )

    multiple, errors = _parse_fixture_policy(
        root,
        "bindings/c/src/widget.c:5:branch:two edges\n",
    )
    _require(
        condition=not errors,
        message=f"multiple branch policy rejected at parse: {errors}",
    )
    apply_errors = _apply_suppressions(_multiple_branch_records(root), multiple)
    _require(
        condition=any("2 uncovered" in error for error in apply_errors),
        message="branch suppression hiding two branches was accepted",
    )


def _assert_generated_policy(root: Path) -> None:
    records = _generated_fixture_records(root)
    policy = _write_policy(
        root,
        "bindings/c/include/mpmc/detail/kernel.inc:"
        "generated by the kernel code generator\n",
    )
    exclusions, errors = _parse_generated(policy, root)
    _require(condition=not errors, message=f"valid generated policy rejected: {errors}")
    apply_errors = _exclude_generated(records, exclusions)
    _require(
        condition=not apply_errors,
        message=f"valid generated exclusion failed: {apply_errors}",
    )
    _require(
        condition=sorted(records)
        == [
            "bindings/c/include/mpmc/detail/kernel.inc.bak",
            "bindings/c/include/mpmc/detail/other.inc",
        ],
        message="generated exclusion removed more than the exact kernel.inc path",
    )

    stale_policy = _write_policy(
        root,
        "bindings/c/include/mpmc/detail/missing.inc:generated\n",
    )
    stale_exclusions, errors = _parse_generated(stale_policy, root)
    _require(
        condition=not errors,
        message=f"stale generated policy rejected at parse: {errors}",
    )
    apply_errors = _exclude_generated(
        _generated_fixture_records(root),
        stale_exclusions,
    )
    _require(
        condition=any("stale generated exclusion" in error for error in apply_errors),
        message="generated exclusion for an absent file was accepted",
    )

    cases = (
        (
            "bindings/c/include/mpmc/detail/*.inc:generated\n",
            "exact first-party C",
        ),
        (
            "bindings/c/include/mpmc/detail/kernel.inc:\n",
            "expected path:reason",
        ),
        (
            "bindings/cpp/include/widget.hpp:generated\n",
            "exact first-party C",
        ),
        (
            (
                "bindings/c/include/mpmc/detail/kernel.inc:first\n"
                "bindings/c/include/mpmc/detail/kernel.inc:second\n"
            ),
            "duplicate generated exclusion",
        ),
    )
    for text, expected in cases:
        _, errors = _parse_generated(_write_policy(root, text), root)
        _require(
            condition=any(expected in error for error in errors),
            message=f"invalid generated policy was accepted: {text!r}",
        )


def _assert_repository_policy() -> None:
    root = Path(__file__).resolve().parents[1]
    _, errors = _parse_suppressions(
        root / "tools/coverage/suppressions.txt",
        root,
    )
    _require(
        condition=not errors, message=f"checked-in suppressions are invalid: {errors}"
    )
    _, errors = _parse_generated(root / "tools/coverage/generated.txt", root)
    _require(
        condition=not errors,
        message=f"checked-in generated policy is invalid: {errors}",
    )


def _assert_record_merge() -> None:
    left = FileCoverage(lines={1: 1, 2: 0}, branches={(1, 0, 0): 0})
    left.cobertura_branches_covered = 1
    left.cobertura_branches_total = 2
    right = FileCoverage(lines={2: 3, 3: 0}, branches={(1, 0, 0): 5})
    right.cobertura_branches_covered = 3
    right.cobertura_branches_total = 4
    left.merge(right)
    _require(
        condition=left.lines == {1: 1, 2: 3, 3: 0},
        message=f"merge changed line hits: {left.lines}",
    )
    _require(
        condition=left.branches == {(1, 0, 0): 5},
        message=f"merge changed branch hits: {left.branches}",
    )
    _require(
        condition=(
            left.cobertura_branches_covered,
            left.cobertura_branches_total,
        )
        == (3, 4),
        message="merge did not keep the maximum Cobertura branch totals",
    )


def _assert_path_edges(root: Path) -> None:
    _require(
        condition=_trim_absolute_path("/etc/hosts", root) is None,
        message="absolute path outside the root was accepted",
    )
    _require(
        condition=not _is_exact_first_party_c_path("/abs/bindings/c/src/widget.c"),
        message="absolute first-party path was accepted",
    )
    _require(
        condition=not _is_exact_first_party_c_path(
            "bindings/c/src/../src/widget.c",
        ),
        message="parent traversal first-party path was accepted",
    )
    _require(
        condition=_first_party_c_path("bindings/c/src/absent.c", root) is None,
        message="missing first-party path was accepted",
    )
    escape = root / "bindings/c/src/escape.c"
    escape.symlink_to("/etc/hosts")
    _require(
        condition=_first_party_c_path("bindings/c/src/escape.c", root) is None,
        message="symlink escape was accepted as a first-party path",
    )


def _assert_lcov_edges(root: Path) -> None:
    report = root / "edges.info"
    report.write_text(
        "TN:no-record\n"
        "DA:1,1\n"
        "SF:/etc/hosts\n"
        "DA:1,1\n"
        f"SF:{root}/bindings/c/src/widget.c\n"
        "DA:1\n"
        "BRDA:2,0,0\n"
        "DA:2,0\n"
        "BRDA:2,0,0,-\n"
        "TN:other\n"
        "end_of_record\n"
        "DA:3,1\n",
        encoding="utf-8",
    )
    records = parse_lcov(report, root)
    _require(
        condition=sorted(records) == ["bindings/c/src/widget.c"],
        message=f"edge lcov paths: {sorted(records)}",
    )
    coverage = records["bindings/c/src/widget.c"]
    _require(
        condition=coverage.lines == {2: 0},
        message=f"edge lcov lines: {coverage.lines}",
    )
    _require(
        condition=coverage.branches == {(2, 0, 0): -1},
        message=f"edge lcov branch misses: {coverage.branches}",
    )


def _assert_cobertura_edges(root: Path) -> None:
    widget = f"{root}/bindings/c/src/widget.c"
    report = root / "edges.xml"
    report.write_text(
        "<coverage><sources>"
        "<source>/outside</source>"
        f"<source>{root}</source>"
        "</sources><packages><package><classes>"
        f'<class name="Attrs" filename="{widget}"><lines>'
        "<unexpected/>"
        '<line number="1" hits="1" branch="true" extra="x" '
        'condition-coverage="50% (1/2)" />'
        '<line number="1" hits="1" />'
        "</lines></class>"
        f'<class filename="{widget}"><methods/></class>'
        f'<class filename="{widget}"><lines>'
        "<unexpected/>"
        '<line hits="0" />'
        '<line number="2" hits="0" />'
        '<line number="3" extra="x" />'
        '<line number="4" hits="0" condition-coverage="bogus" extra="y" />'
        "</lines></class>"
        '<class filename="relative-missing.c"><lines>'
        '<line number="7" hits="0" />'
        "</lines></class>"
        '<class filename="/etc/hosts"><lines>'
        '<line number="1" hits="1" />'
        "</lines></class>"
        '<class name="NoFilename"><lines>'
        '<line number="1" hits="1" />'
        "</lines></class>"
        '<class filename="../outside.c"><lines>'
        '<line number="1" hits="1" />'
        "</lines></class>"
        "</classes></package></packages></coverage>",
        encoding="utf-8",
    )
    records = parse_cobertura(report, root)
    _require(
        condition=sorted(records)
        == [
            "bindings/c/src/widget.c",
            "relative-missing.c",
        ],
        message=f"edge cobertura paths: {sorted(records)}",
    )
    coverage = records["bindings/c/src/widget.c"]
    _require(
        condition=coverage.lines == {1: 1, 2: 0, 4: 0},
        message=f"edge cobertura lines: {coverage.lines}",
    )
    _require(
        condition=(
            coverage.cobertura_branches_covered,
            coverage.cobertura_branches_total,
        )
        == (1, 2),
        message="edge cobertura branches",
    )


def _assert_selection_and_rendering() -> None:
    records = {
        "bindings/c/src/widget.c": FileCoverage(lines={1: 1}),
        "Mpmc/Kernel.lean": FileCoverage(lines={1: 0}),
    }
    _require(
        condition=sorted(selected_paths(records, [], [])) == sorted(records),
        message="empty filters dropped records",
    )
    _require(
        condition=sorted(selected_paths(records, [r"widget\.c$"], []))
        == ["bindings/c/src/widget.c"],
        message="include filter did not select the widget record",
    )
    _require(
        condition=sorted(selected_paths(records, [], [r"widget\.c$"]))
        == ["Mpmc/Kernel.lean"],
        message="exclude filter did not drop the widget record",
    )

    widget = FileCoverage(
        lines={1: 1, 2: 0},
        branches={(1, 0, 0): 1, (1, 1, 0): 0},
    )
    plain = FileCoverage(lines={3: 0})
    full = {
        "bindings/c/src/widget.c": widget,
        "plain.c": plain,
    }
    overall = summarize(full)
    text = render_table("render", full, overall)
    _require(
        condition="TOTAL lines 33.33% (1/3)  branches 50.00% (1/2)" in text,
        message="render table totals are wrong",
    )
    _require(condition="(none)" in text, message="missing branch row")
    plain_text = render_table(
        "plain", {"plain.c": plain}, summarize({"plain.c": plain})
    )
    _require(
        condition="TOTAL lines 0.00% (0/1)  branches (none)" in plain_text,
        message="plain render totals are wrong",
    )
    empty_text = render_table("empty", {}, summarize({}))
    _require(
        condition="TOTAL lines 100.00% (0/0)  branches (none)" in empty_text,
        message="empty render totals are wrong",
    )

    payload = _json_report("render", full, overall)
    _require(condition=payload["label"] == "render", message="json label is wrong")
    _require(
        condition=payload["totals"]
        == {
            "lines_covered": 1,
            "lines_total": 3,
            "branches_covered": 1,
            "branches_total": 2,
        },
        message="json totals are wrong",
    )
    _require(
        condition=payload["files"]
        == [
            {
                "path": "bindings/c/src/widget.c",
                "lines_covered": 1,
                "lines_total": 2,
                "branches_covered": 1,
                "branches_total": 2,
            },
            {
                "path": "plain.c",
                "lines_covered": 0,
                "lines_total": 1,
                "branches_covered": 0,
                "branches_total": 0,
            },
        ],
        message="json files are wrong",
    )


def _assert_collect_and_outputs(root: Path) -> None:
    lcov_report = root / "collect.info"
    lcov_report.write_text(
        f"SF:{root}/bindings/c/src/widget.c\nDA:1,1\nend_of_record\n",
        encoding="utf-8",
    )
    cobertura_report = root / "collect.xml"
    cobertura_report.write_text(
        f"<coverage><sources><source>{root}</source></sources>"
        "<packages><package><classes>"
        '<class filename="bindings/c/src/widget.c"><lines>'
        '<line number="1" hits="1" />'
        '<line number="2" hits="0" />'
        "</lines></class></classes></package></packages></coverage>",
        encoding="utf-8",
    )
    records = _collect([lcov_report], [cobertura_report], root)
    _require(
        condition=sorted(records) == ["bindings/c/src/widget.c"],
        message="collect did not merge both report kinds",
    )
    coverage = records["bindings/c/src/widget.c"]
    _require(
        condition=coverage.lines == {1: 1, 2: 0},
        message=f"collect lines: {coverage.lines}",
    )
    text_path = root / "output.txt"
    json_path = root / "output.json"
    output = io.StringIO()
    with contextlib.redirect_stdout(output):
        _write_outputs("collect", records, summarize(records), json_path, text_path)
    _require(
        condition=output.getvalue().startswith("coverage: collect"),
        message="write_outputs did not print the table",
    )
    _require(
        condition=text_path.read_text(encoding="utf-8") == output.getvalue(),
        message="text output differs from stdout",
    )
    _require(condition=json_path.exists(), message="json output was not written")
    silent = io.StringIO()
    with contextlib.redirect_stdout(silent):
        _write_outputs("collect-plain", records, summarize(records), None, None)
    _require(
        condition=silent.getvalue().startswith("coverage: collect-plain"),
        message="write_outputs without files did not print",
    )


def _write_cli_report(root: Path) -> tuple[Path, str]:
    report = root / "cli.info"
    report.write_text(
        f"SF:{root}/bindings/c/src/widget.c\n"
        "DA:1,1\n"
        "DA:2,0\n"
        "BRDA:2,0,0,0\n"
        "BRDA:2,0,1,0\n"
        "end_of_record\n",
        encoding="utf-8",
    )
    return report, str(root / "bindings/c/src/widget.c")


def _run_main(arguments: list[str]) -> tuple[int, str, str]:
    stdout = io.StringIO()
    stderr = io.StringIO()
    with (
        contextlib.redirect_stdout(stdout),
        contextlib.redirect_stderr(stderr),
    ):
        code = main(arguments)
    return code, stdout.getvalue(), stderr.getvalue()


def _assert_cli_paths(root: Path) -> None:
    report, _ = _write_cli_report(root)
    json_path = root / "cli.json"
    text_path = root / "cli.txt"
    code, stdout, stderr = _run_main(
        [
            "--root",
            str(root),
            "--lcov",
            str(report),
            "--label",
            "cli",
            "--json",
            str(json_path),
            "--text",
            str(text_path),
        ],
    )
    _require(condition=code == 0, message=f"cli success failed: {stderr}")
    _require(
        condition=json.loads(json_path.read_text(encoding="utf-8"))["totals"]
        == {
            "lines_covered": 1,
            "lines_total": 2,
            "branches_covered": 0,
            "branches_total": 2,
        },
        message="cli json totals are wrong",
    )
    _require(
        condition=text_path.read_text(encoding="utf-8") == stdout,
        message="cli text file differs from stdout",
    )
    _require(condition=stderr == "", message="cli wrote stderr on success")

    code, _, _ = _run_main(
        ["--root", str(root), "--lcov", str(report), "--label", "cli-plain"],
    )
    _require(condition=code == 0, message="cli plain success failed")

    code, _, stderr = _run_main(
        ["--root", str(root), "--lcov", str(report), "--min-lines", "100"],
    )
    _require(
        condition=code == 1 and "line coverage" in stderr,
        message="cli line threshold did not fail",
    )
    code, _, stderr = _run_main(
        ["--root", str(root), "--lcov", str(report), "--min-branches", "100"],
    )
    _require(
        condition=code == 1 and "branch coverage" in stderr,
        message="cli branch threshold did not fail",
    )

    empty_report = root / "empty.info"
    empty_report.write_text("TN:empty\n", encoding="utf-8")
    code, _, stderr = _run_main(
        ["--root", str(root), "--lcov", str(empty_report), "--require-data"],
    )
    _require(
        condition=code == 1 and "no measured lines" in stderr,
        message="cli require-data did not fail",
    )

    bad_generated = root / "bad-generated.txt"
    bad_generated.write_text(
        "bindings/c/include/mpmc/detail/*.inc:generated\n",
        encoding="utf-8",
    )
    code, _, stderr = _run_main(
        [
            "--root",
            str(root),
            "--lcov",
            str(empty_report),
            "--generated-policy",
            str(bad_generated),
        ],
    )
    _require(
        condition=code == 1 and "exact first-party C" in stderr,
        message="cli invalid generated policy did not fail",
    )

    bad_suppressions = root / "bad-suppressions.txt"
    bad_suppressions.write_text(
        "bindings/c/src/widget.c:2:function:reason\n",
        encoding="utf-8",
    )
    code, _, stderr = _run_main(
        [
            "--root",
            str(root),
            "--lcov",
            str(report),
            "--suppressions",
            str(bad_suppressions),
        ],
    )
    _require(
        condition=code == 1 and "unknown kind" in stderr,
        message="cli invalid suppression policy did not fail",
    )

    missing = root / "absent-policy.txt"
    code, _, stderr = _run_main(
        [
            "--root",
            str(root),
            "--lcov",
            str(report),
            "--generated-policy",
            str(missing),
        ],
    )
    _require(
        condition=code == 1 and "cannot read generated policy" in stderr,
        message="cli missing generated policy did not fail",
    )
    code, _, stderr = _run_main(
        [
            "--root",
            str(root),
            "--lcov",
            str(report),
            "--suppressions",
            str(missing),
        ],
    )
    _require(
        condition=code == 1 and "cannot read suppressions" in stderr,
        message="cli missing suppression policy did not fail",
    )

    combined = root / "combined.info"
    combined.write_text(
        f"SF:{root}/bindings/c/src/widget.c\n"
        "DA:1,1\n"
        "DA:2,0\n"
        "BRDA:2,0,0,0\n"
        "end_of_record\n"
        f"SF:{root}/bindings/c/include/mpmc/detail/kernel.inc\n"
        "DA:1,0\n"
        "end_of_record\n"
        f"SF:{root}/bindings/c/include/mpmc/detail/other.inc\n"
        "DA:1,1\n"
        "end_of_record\n",
        encoding="utf-8",
    )
    good_generated = root / "good-generated.txt"
    good_generated.write_text(
        "bindings/c/include/mpmc/detail/kernel.inc:generated\n",
        encoding="utf-8",
    )
    good_suppressions = root / "good-suppressions.txt"
    good_suppressions.write_text(
        "bindings/c/src/widget.c:2:line:unreachable\n"
        "bindings/c/src/widget.c:2:branch:unreachable\n",
        encoding="utf-8",
    )
    code, stdout, stderr = _run_main(
        [
            "--root",
            str(root),
            "--lcov",
            str(combined),
            "--generated-policy",
            str(good_generated),
            "--suppressions",
            str(good_suppressions),
            "--min-lines",
            "100",
            "--min-branches",
            "100",
        ],
    )
    _require(
        condition=code == 0,
        message=f"cli policy run failed: {stderr}",
    )
    _require(
        condition="other.inc" in stdout and "kernel.inc" not in stdout,
        message="cli policy filtering is wrong",
    )
    _require(
        condition="TOTAL lines 100.00% (2/2)  branches (none)" in stdout,
        message="cli policy totals are wrong",
    )


def _assert_require_failure() -> None:
    failures: list[str] = []
    try:
        _require(condition=False, message="expected selftest failure")
    except SystemExit as error:
        failures.append(str(error))
    _require(
        condition=failures
        == ["coverage_summary suppressions selftest: expected selftest failure"],
        message=f"_require failure text mismatch: {failures}",
    )


def _fake_lcov_wrong_lines(path: Path, root: Path) -> dict[str, FileCoverage]:
    _ = path, root
    return {"selftest.c": FileCoverage(lines={1: 1, 2: 1})}


def _fake_lcov_wrong_branches(path: Path, root: Path) -> dict[str, FileCoverage]:
    _ = path, root
    return {
        "selftest.c": FileCoverage(
            lines={1: 1, 2: 0},
            branches={(1, 0, 0): 1},
        ),
    }


def _fake_cobertura_wrong_lines(path: Path, root: Path) -> dict[str, FileCoverage]:
    _ = path, root
    return {"selftest.c": FileCoverage(lines={1: 1, 2: 1})}


def _fake_cobertura_wrong_branches(path: Path, root: Path) -> dict[str, FileCoverage]:
    _ = path, root
    coverage = FileCoverage(lines={1: 1, 2: 0})
    coverage.cobertura_branches_covered = 1
    coverage.cobertura_branches_total = 2
    return {"selftest.c": coverage}


def _fake_threshold_empty(*args: object, **kwargs: object) -> list[str]:
    _ = args, kwargs
    return []


def _fake_threshold_error(*args: object, **kwargs: object) -> list[str]:
    _ = args, kwargs
    return ["forced threshold failure"]


def _expect_selftest_failure(message: str) -> None:
    failures: list[str] = []
    try:
        _selftest()
    except SystemExit as error:
        failures.append(str(error))
    _require(
        condition=failures == [f"coverage_summary selftest: {message}"],
        message=f"selftest failure mismatch: {failures}",
    )


def _assert_selftest_failure_paths() -> None:
    original_parse_lcov = globals()["parse_lcov"]
    original_parse_cobertura = globals()["parse_cobertura"]
    original_threshold_errors = globals()["threshold_errors"]
    try:
        globals()["parse_lcov"] = _fake_lcov_wrong_lines
        _expect_selftest_failure("wrong line totals")
        globals()["parse_lcov"] = _fake_lcov_wrong_branches
        _expect_selftest_failure("wrong branch totals")
        globals()["parse_lcov"] = original_parse_lcov
        globals()["threshold_errors"] = _fake_threshold_empty
        _expect_selftest_failure("threshold did not fail")
        globals()["threshold_errors"] = _fake_threshold_error
        _expect_selftest_failure("threshold rejected ok data")
        globals()["threshold_errors"] = original_threshold_errors
        globals()["parse_cobertura"] = _fake_cobertura_wrong_lines
        _expect_selftest_failure("wrong Cobertura line totals")
        globals()["parse_cobertura"] = _fake_cobertura_wrong_branches
        _expect_selftest_failure("wrong Cobertura branch totals")
    finally:
        globals()["parse_lcov"] = original_parse_lcov
        globals()["parse_cobertura"] = original_parse_cobertura
        globals()["threshold_errors"] = original_threshold_errors


def _assert_module_import() -> None:
    namespace = runpy.run_path(
        __file__,
        run_name="coverage_summary_import_selftest",
    )
    _require(
        condition=namespace.get("_NO_BRANCH") == "(none)",
        message="imported module did not execute",
    )


def _suppressions_selftest() -> int:
    _assert_require_failure()
    with tempfile.TemporaryDirectory() as directory:
        root = Path(directory)
        _write_fixture_files(root)
        _assert_single_item_removal(root)
        _assert_threshold_after_policy(root)
        _assert_suppression_rejections(root)
        _assert_generated_policy(root)
        _assert_record_merge()
        _assert_path_edges(root)
        _assert_lcov_edges(root)
        _assert_cobertura_edges(root)
        _assert_selection_and_rendering()
        _assert_collect_and_outputs(root)
        _assert_cli_paths(root)
        _assert_selftest_failure_paths()
    _assert_module_import()
    _assert_repository_policy()
    sys.stdout.write("coverage_summary suppressions selftest: ok\n")
    return 0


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
    parser.add_argument("--suppressions-selftest", action="store_true")
    parser.add_argument("--label", default="coverage")
    parser.add_argument("--root", default=".")
    parser.add_argument("--lcov", action="extend", nargs="+", default=[])
    parser.add_argument("--cobertura", action="extend", nargs="+", default=[])
    parser.add_argument("--include", action="append", default=[])
    parser.add_argument("--exclude", action="append", default=[])
    parser.add_argument(
        "--suppressions",
        help="exact path:line:kind:reason suppression policy",
    )
    parser.add_argument(
        "--generated-policy",
        help="exact path:reason generated-file exclusion policy",
    )
    parser.add_argument("--min-lines", type=float, default=0.0)
    parser.add_argument("--min-branches", type=float, default=0.0)
    parser.add_argument("--require-data", action="store_true")
    parser.add_argument("--json")
    parser.add_argument("--text")
    return parser


def main(argv: Sequence[str]) -> int:
    """Run the summarizer or one of its selftests."""
    arguments = build_parser().parse_args(argv)
    if arguments.selftest:
        return _selftest()
    if arguments.suppressions_selftest:
        return _suppressions_selftest()
    return _threshold_from_args(arguments)


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))
