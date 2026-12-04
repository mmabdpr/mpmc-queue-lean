#!/usr/bin/env python3
# Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
# SPDX-License-Identifier: CPAL-1.0
"""Gate CodeQL evidence: exact-run analyses, open alerts, and source inventory.

The CodeQL workflow and the release workflow must gate on the analysis of the
commit they just built, not on alerts inherited from an older commit on the
same branch.  The gate first queries the code-scanning analyses API for the
exact ref and requires the newest successful analysis for every expected
language category to be the exact commit.  It validates the analysis upload
identity and category, rejects an analysis with an error, a non-zero result
count, or a different reviewed CodeQL version, and only then queries open
alerts at the same ref.  Every open alert at the ref fails the gate, including
one whose most recent instance has moved to a later commit, so a missing,
failed, or displaced analysis or alert instance can never turn into a clean
result.  A failed ``gh`` call, empty output, or JSON that does not match the
API schema is a failure rather than an empty result.

``--inventory`` checks the other direction: every tracked first-party C/C++
file must be referenced by a target in the C/C++ extraction build or listed in
a reasoned exclusion.
"""

from __future__ import annotations

import argparse
import contextlib
import io
import json
import platform
import re
import subprocess
import sys
from dataclasses import dataclass
from pathlib import Path
from typing import TYPE_CHECKING, Any

if TYPE_CHECKING:
    from collections.abc import Callable

DEFAULT_TOOL = "CodeQL"
CODEQL_CLI_VERSION = "2.27.4"
GH_TIMEOUT_SECONDS = 120
BAZEL_TIMEOUT_SECONDS = 300
SHA_PATTERN = re.compile(r"[0-9a-f]{40}")
EXPECTED_CATEGORIES = ("c-cpp", "csharp", "python", "actions", "rust")
ROOT = Path(__file__).resolve().parents[1]
INVENTORY_GLOBS = (
    "*.c",
    "*.cc",
    "*.cpp",
    "*.cxx",
    "*.h",
    "*.hh",
    "*.hpp",
    "*.hxx",
    "*.inc",
)
CODEQL_COMPILE_QUERY = (
    'mnemonic("CppCompile", deps('
    "//bindings/c/... union //bindings/cpp/... union "
    "//examples/c/... union //examples/cpp/... union "
    "//bench/... union //bench:compare union //bench:shm_fluent_bench union "
    "//tests/consumer/...))"
)
AQUERY_INPUTS = re.compile(r"^  Inputs: \[(?P<inputs>.*)\]$")
# A CBMC harness is consumed by the bounded model checker and the explicit
# clang-tidy profile, not by a Bazel compile action.  Each exclusion needs a
# reason; an exclusion that becomes covered fails the inventory check.
INVENTORY_EXCLUSIONS: dict[str, str] = {
    "verification/cbmc/kernel_fifo.c": (
        "CBMC proof harness, not a linked target; tools/verify_cbmc.sh is its "
        "semantic gate and tools/clang_tidy.py parses it explicitly."
    ),
    "verification/cbmc/queue_bytes.c": (
        "CBMC proof harness, not a linked target; tools/verify_cbmc.sh is its "
        "semantic gate and tools/clang_tidy.py parses it explicitly."
    ),
    "verification/cbmc/queue_init.c": (
        "CBMC proof harness, not a linked target; tools/verify_cbmc.sh is its "
        "semantic gate and tools/clang_tidy.py parses it explicitly."
    ),
    "verification/cbmc/shm_layout.c": (
        "CBMC proof harness, not a linked target; tools/verify_cbmc.sh is its "
        "semantic gate and tools/clang_tidy.py parses it explicitly."
    ),
    "verification/cbmc/shm_name.c": (
        "CBMC proof harness, not a linked target; tools/verify_cbmc.sh is its "
        "semantic gate and tools/clang_tidy.py parses it explicitly."
    ),
}
# Sources whose only Bazel target is restricted to a platform that the CodeQL
# extraction cell does not run on.  The target is still queried below and must
# remain platform-restricted, and on its native platform the source must appear
# in an actual compile action.
INVENTORY_ARCH_EXCLUSIONS: dict[str, tuple[str, str, str]] = {
    "bindings/c/tests/test_lse_gate.c": (
        "//bindings/c/tests:lse_gate",
        "@platforms//cpu:arm64",
        (
            "the lse_gate target is arm64-only and is built and run by the "
            "arm64 CI cells; the CodeQL C/C++ extraction runs on x86_64 and "
            "cannot compile it"
        ),
    ),
}
ARM64_MACHINES = frozenset({"arm64", "aarch64"})


class AlertQueryError(Exception):
    """The alert or analysis response is unavailable or cannot be trusted."""


@dataclass(frozen=True)
class Alert:
    """The fields of one code-scanning alert that the gate needs."""

    number: int
    rule: str
    path: str
    line: int
    commit_sha: str
    tool: str
    state: str
    url: str

    def report(self) -> str:
        """Return one operator-facing line with every required field."""
        return (
            f"#{self.number} {self.rule} {self.path}:{self.line}"
            f" (latest instance {self.commit_sha}) {self.url}"
        )


@dataclass(frozen=True)
class Analysis:
    """The fields of one code-scanning analysis that the gate needs."""

    id: int
    category: str
    ref: str
    commit_sha: str
    analysis_key: str
    results_count: int
    rules_count: int
    sarif_id: str
    created_at: str
    tool: str
    tool_version: str
    error: str


def _object(value: object, label: str) -> dict[str, Any]:
    """Return ``value`` as a JSON object or fail with the field label."""
    if not isinstance(value, dict):
        msg = f"{label} is not a JSON object"
        raise AlertQueryError(msg)
    return value


def _string(mapping: dict[str, Any], key: str, label: str) -> str:
    """Return a required non-empty string field."""
    value = mapping.get(key)
    if not isinstance(value, str) or not value:
        msg = f"{label}.{key} is missing or not a non-empty string"
        raise AlertQueryError(msg)
    return value


def _optional_string(mapping: dict[str, Any], key: str, label: str) -> str:
    """Return an optional string field, treating an absent value as empty."""
    value = mapping.get(key)
    if value is None:
        return ""
    if not isinstance(value, str):
        msg = f"{label}.{key} is present but not a string"
        raise AlertQueryError(msg)
    return value


def _integer(mapping: dict[str, Any], key: str, label: str) -> int:
    """Return a required non-negative integer field."""
    value = mapping.get(key)
    if not isinstance(value, int) or isinstance(value, bool) or value < 0:
        msg = f"{label}.{key} is missing or not a non-negative integer"
        raise AlertQueryError(msg)
    return value


def _optional_integer(mapping: dict[str, Any], key: str, label: str) -> int:
    """Return an optional non-negative integer field, defaulting to zero."""
    value = mapping.get(key)
    if value is None:
        return 0
    if not isinstance(value, int) or isinstance(value, bool) or value < 0:
        msg = f"{label}.{key} is present but not a non-negative integer"
        raise AlertQueryError(msg)
    return value


def parse_pages(text: str) -> list[object]:
    """Parse the concatenated JSON arrays emitted by ``gh api --paginate``.

    An empty response is treated as an error: a successful query with no
    results still returns one page containing ``[]``.
    """
    decoder = json.JSONDecoder()
    pages: list[object] = []
    position = 0
    while True:
        while position < len(text) and text[position].isspace():
            position += 1
        if position == len(text):
            break
        try:
            value, position = decoder.raw_decode(text, position)
        except json.JSONDecodeError as error:
            msg = f"malformed API JSON at byte {position}: {error}"
            raise AlertQueryError(msg) from error
        if not isinstance(value, list):
            msg = "API response page is not a JSON array"
            raise AlertQueryError(msg)
        pages.extend(value)
    if not pages and not text.strip():
        msg = "API response is empty"
        raise AlertQueryError(msg)
    return pages


def parse_alert(raw: object) -> Alert:
    """Validate one code-scanning alert object and return its gate fields."""
    alert = _object(raw, "alert")
    instance = _object(alert.get("most_recent_instance"), "alert.most_recent_instance")
    location = _object(instance.get("location"), "alert.most_recent_instance.location")
    rule = _object(alert.get("rule"), "alert.rule")
    tool = _object(alert.get("tool"), "alert.tool")
    return Alert(
        number=_integer(alert, "number", "alert"),
        rule=_string(rule, "id", "alert.rule"),
        path=_string(location, "path", "alert.most_recent_instance.location"),
        line=_integer(location, "start_line", "alert.most_recent_instance.location"),
        commit_sha=_string(instance, "commit_sha", "alert.most_recent_instance"),
        tool=_string(tool, "name", "alert.tool"),
        state=_string(alert, "state", "alert"),
        url=_string(alert, "html_url", "alert"),
    )


def parse_analysis(raw: object) -> Analysis:
    """Validate one code-scanning analysis object and return its gate fields."""
    analysis = _object(raw, "analysis")
    tool = _object(analysis.get("tool"), "analysis.tool")
    return Analysis(
        id=_integer(analysis, "id", "analysis"),
        category=_string(analysis, "category", "analysis"),
        ref=_string(analysis, "ref", "analysis"),
        commit_sha=_string(analysis, "commit_sha", "analysis"),
        analysis_key=_optional_string(analysis, "analysis_key", "analysis"),
        results_count=_integer(analysis, "results_count", "analysis"),
        rules_count=_optional_integer(analysis, "rules_count", "analysis"),
        sarif_id=_optional_string(analysis, "sarif_id", "analysis"),
        created_at=_string(analysis, "created_at", "analysis"),
        tool=_string(tool, "name", "analysis.tool"),
        tool_version=_optional_string(tool, "version", "analysis.tool"),
        error=_optional_string(analysis, "error", "analysis"),
    )


def parse_alerts(text: str) -> list[Alert]:
    """Parse and validate every alert in the paginated response text."""
    return [parse_alert(raw) for raw in parse_pages(text)]


def parse_analyses(text: str) -> list[Analysis]:
    """Parse and validate every analysis in the paginated response text."""
    return [parse_analysis(raw) for raw in parse_pages(text)]


def _run_gh(command: list[str]) -> str:
    """Run one fixed ``gh api`` command and return its stdout."""
    try:
        result = subprocess.run(  # noqa: S603 - fixed argument vector, no shell
            command,
            check=False,
            capture_output=True,
            text=True,
            timeout=GH_TIMEOUT_SECONDS,
        )
    except (OSError, subprocess.TimeoutExpired) as error:
        msg = f"could not run gh api: {error}"
        raise AlertQueryError(msg) from error
    if result.returncode != 0:
        detail = result.stderr.strip() or "no error output"
        msg = f"gh api failed with exit {result.returncode}: {detail}"
        raise AlertQueryError(msg)
    return result.stdout


def fetch_alert_json(repo: str, ref: str) -> str:
    """Return the concatenated open-alert pages for one exact ref."""
    return _run_gh(
        [
            "gh",
            "api",
            "--method",
            "GET",
            "--paginate",
            "-H",
            "Accept: application/vnd.github+json",
            "-f",
            "state=open",
            "-f",
            f"tool_name={DEFAULT_TOOL}",
            "-f",
            f"ref={ref}",
            "-f",
            "per_page=100",
            f"repos/{repo}/code-scanning/alerts",
        ]
    )


def fetch_analysis_json(repo: str, ref: str) -> str:
    """Return the concatenated CodeQL analysis pages for one exact ref.

    The analyses endpoint filters by ref, not commit SHA.  The exact commit is
    enforced by ``analysis_failures`` after parsing, so analyses for another
    commit on the same ref cannot satisfy the gate.
    """
    return _run_gh(
        [
            "gh",
            "api",
            "--method",
            "GET",
            "--paginate",
            "-H",
            "Accept: application/vnd.github+json",
            "-f",
            f"ref={ref}",
            "-f",
            f"tool_name={DEFAULT_TOOL}",
            "-f",
            "per_page=100",
            f"repos/{repo}/code-scanning/analyses",
        ]
    )


def open_alerts(alerts: list[Alert], *, tool: str) -> list[Alert]:
    """Return every open alert from ``tool`` at the queried ref."""
    return [alert for alert in alerts if alert.state == "open" and alert.tool == tool]


def category_name(category: str) -> str:
    """Return the language name from a CodeQL analysis category.

    CodeQL appends the analyze step's ``/language:<lang>`` category input to the
    upload's analysis key, so the language is the part after the last marker.
    """
    _prefix, marker, language = category.rpartition("/language:")
    if marker:
        return language
    return category.removeprefix("/").removeprefix("language:")


def latest_analyses(
    analyses: list[Analysis],
    *,
    ref: str,
    tool: str,
) -> dict[str, Analysis]:
    """Return the newest analysis for each category at ``ref``.

    The analyses endpoint can return several uploads for one category, for
    example a failed retry followed by a success.  The newest upload is the one
    that defines the ref's current code-scanning state, so an older same-commit
    upload must never satisfy the gate.
    """
    latest: dict[str, Analysis] = {}
    for analysis in analyses:
        if analysis.ref != ref or analysis.tool != tool:
            continue
        category = category_name(analysis.category)
        current = latest.get(category)
        if current is None or (analysis.created_at, analysis.id) > (
            current.created_at,
            current.id,
        ):
            latest[category] = analysis
    return latest


def analysis_failures(
    analyses: list[Analysis],
    *,
    ref: str,
    sha: str,
    tool: str,
    expected_categories: tuple[str, ...],
) -> list[str]:
    """Return missing, failed, displaced, or unprepared exact-commit analyses."""
    failures: list[str] = []
    latest = latest_analyses(analyses, ref=ref, tool=tool)
    for category in expected_categories:
        analysis = latest.get(category)
        if analysis is None:
            failures.append(
                f"no {tool} analysis for category /language:{category} at {ref}"
            )
            continue
        if not analysis.analysis_key or not analysis.sarif_id:
            failures.append(
                f"{tool} analysis for category /language:{category} at {ref} "
                f"for {analysis.commit_sha} has no analysis key or SARIF "
                f"upload identity"
            )
            continue
        expected_category = f"{analysis.analysis_key}/language:{category}"
        if analysis.category != expected_category:
            failures.append(
                f"{tool} analysis for category /language:{category} at {ref} "
                f"has category {analysis.category!r}, expected "
                f"{expected_category!r} for its analysis key"
            )
            continue
        if analysis.commit_sha != sha:
            failures.append(
                f"latest {tool} analysis for category /language:{category} at "
                f"{ref} is commit {analysis.commit_sha}, expected {sha}"
            )
            continue
        if analysis.error.strip():
            failures.append(
                f"{tool} analysis for {category} at {ref} for {sha} failed: "
                f"{analysis.error}"
            )
            continue
        if analysis.tool_version != CODEQL_CLI_VERSION:
            failures.append(
                f"{tool} analysis for {category} at {ref} for {sha} used CLI "
                f"{analysis.tool_version}, expected reviewed "
                f"{CODEQL_CLI_VERSION}"
            )
            continue
        if analysis.results_count != 0:
            failures.append(
                f"{tool} analysis for {category} at {ref} for {sha} reports "
                f"{analysis.results_count} result(s), expected zero"
            )
    return failures


def run_gate(  # noqa: PLR0913 - the inputs and injectable fetchers stay explicit
    repo: str,
    ref: str,
    sha: str,
    tool: str,
    expected_categories: tuple[str, ...] = EXPECTED_CATEGORIES,
    *,
    fetch_analyses: Callable[[str, str], str] = fetch_analysis_json,
    fetch_alerts: Callable[[str, str], str] = fetch_alert_json,
) -> int:
    """Require exact-run analyses, then reject every open alert at the ref."""
    try:
        analyses = parse_analyses(fetch_analyses(repo, ref))
    except AlertQueryError as error:
        print(f"codeql-alerts: {error}", file=sys.stderr)
        return 1
    failures = analysis_failures(
        analyses,
        ref=ref,
        sha=sha,
        tool=tool,
        expected_categories=expected_categories,
    )
    if failures:
        print("\n".join(failures), file=sys.stderr)
        return 1
    try:
        alerts = parse_alerts(fetch_alerts(repo, ref))
    except AlertQueryError as error:
        print(f"codeql-alerts: {error}", file=sys.stderr)
        return 1
    matches = open_alerts(alerts, tool=tool)
    exact = [alert for alert in matches if alert.commit_sha == sha]
    for alert in matches:
        print(alert.report(), file=sys.stderr)
    if matches:
        print(
            f"codeql-alerts: {len(matches)} open {tool} alert(s) at {ref} "
            f"({len(exact)} with a latest instance at {sha})",
            file=sys.stderr,
        )
        return 1
    print(f"codeql-alerts: no open {tool} alerts at {ref} for commit {sha}")
    return 0


def tracked_cpp_files() -> list[str]:
    """Return every tracked first-party C/C++ source and header."""
    try:
        result = subprocess.run(  # noqa: S603 - fixed argument vector, no shell
            ["git", "ls-files", "-z", "--", *INVENTORY_GLOBS],  # noqa: S607
            cwd=ROOT,
            check=False,
            capture_output=True,
        )
    except OSError as error:
        msg = f"could not run git ls-files: {error}"
        raise AlertQueryError(msg) from error
    if result.returncode != 0:
        msg = f"git ls-files failed with exit {result.returncode}"
        raise AlertQueryError(msg)
    names = [name.decode() for name in result.stdout.split(b"\0") if name]
    # Archive extraction on some hosts creates AppleDouble sidecars (`._name`)
    # that are not tracked source.  Ignore them in the inventory audit.
    return [name for name in names if not Path(name).name.startswith("._")]


def _run_bazel(bazel: str, arguments: list[str]) -> str:
    """Run one read-only Bazel query and return its stdout."""
    try:
        result = subprocess.run(  # noqa: S603 - fixed argument vector, no shell
            [bazel, *arguments],
            cwd=ROOT,
            check=False,
            capture_output=True,
            text=True,
            timeout=BAZEL_TIMEOUT_SECONDS,
        )
    except (OSError, subprocess.TimeoutExpired) as error:
        msg = f"could not run {bazel} {arguments[0]}: {error}"
        raise AlertQueryError(msg) from error
    if result.returncode != 0:
        detail = result.stderr.strip() or "no error output"
        msg = f"{bazel} {arguments[0]} failed with exit {result.returncode}: {detail}"
        raise AlertQueryError(msg)
    return result.stdout


def parse_aquery_inputs(text: str) -> set[str]:
    """Return the source inputs of the compile actions in ``aquery`` text."""
    paths: set[str] = set()
    for line in text.splitlines():
        match = AQUERY_INPUTS.match(line)
        if match is None or not match.group("inputs"):
            continue
        for raw in match.group("inputs").split(", "):
            path = raw.strip()
            if not path or path.startswith(("bazel-out/", "external/", "/")):
                continue
            paths.add(path)
    return paths


def covered_source_paths(bazel: str) -> set[str]:
    """Return the first-party sources in actual CodeQL C/C++ compile actions.

    ``deps()`` proves target reachability only; an ``aquery`` over the same
    graph proves that the extraction configuration emits a ``CppCompile``
    action with the file as an input.
    """
    output = _run_bazel(
        bazel,
        ["aquery", "-c", "dbg", "--output=text", CODEQL_COMPILE_QUERY],
    )
    covered = parse_aquery_inputs(output)
    if not covered:
        msg = "aquery returned no C/C++ compile inputs"
        raise AlertQueryError(msg)
    return covered


def _arch_gated_target_failures(bazel: str) -> list[str]:
    """Verify every platform-restricted exclusion still names a gated target."""
    failures: list[str] = []
    for path, (label, target_platform, reason) in sorted(
        INVENTORY_ARCH_EXCLUSIONS.items()
    ):
        if not reason.strip():
            failures.append(f"architecture exclusion has no reason: {path}")
            continue
        try:
            matches = _run_bazel(
                bazel,
                [
                    "query",
                    "--output=label",
                    f'attr(target_compatible_with, "{target_platform}", {label})',
                ],
            )
        except AlertQueryError as error:
            failures.append(f"cannot verify architecture exclusion {path}: {error}")
            continue
        if label not in matches.split():
            failures.append(
                f"architecture exclusion {path} no longer names a target "
                f"restricted to {target_platform}: {label}"
            )
    return failures


def inventory_failures(
    tracked: list[str],
    covered: set[str],
    exclusions: dict[str, str],
    *,
    host_arch: str,
) -> list[str]:
    """Return uncovered files, stale exclusions, and reasonless exclusions."""
    tracked_set = set(tracked)
    excluded = set(exclusions)
    arch_excluded = set(INVENTORY_ARCH_EXCLUSIONS)
    required = tracked_set - excluded - arch_excluded
    failures = [
        f"not covered by a CodeQL-built target or exclusion: {path}"
        for path in sorted(required - covered)
    ]
    if host_arch in ARM64_MACHINES:
        failures.extend(
            f"not covered by an actual compile action on arm64: {path}"
            for path in sorted(arch_excluded - covered)
        )
    for path, reason in sorted(exclusions.items()):
        if not reason.strip():
            failures.append(f"exclusion has no reason: {path}")
        if path not in tracked_set:
            failures.append(f"exclusion is not a tracked C/C++ file: {path}")
        elif path in covered:
            failures.append(f"exclusion is already covered by a build target: {path}")
    for path, (_label, _platform, reason) in sorted(INVENTORY_ARCH_EXCLUSIONS.items()):
        if not reason.strip():
            failures.append(f"architecture exclusion has no reason: {path}")
        if path not in tracked_set:
            failures.append(
                f"architecture exclusion is not a tracked C/C++ file: {path}"
            )
    return failures


def run_inventory(bazel: str) -> int:
    """Check that every tracked first-party C/C++ file has extraction evidence."""
    try:
        covered = covered_source_paths(bazel)
        tracked = tracked_cpp_files()
        arch_failures = _arch_gated_target_failures(bazel)
    except AlertQueryError as error:
        print(f"codeql-inventory: {error}", file=sys.stderr)
        return 1
    failures = arch_failures + inventory_failures(
        tracked,
        covered,
        INVENTORY_EXCLUSIONS,
        host_arch=platform.machine(),
    )
    if failures:
        print("\n".join(failures), file=sys.stderr)
        return 1
    compiled = len(set(tracked) & covered)
    print(
        f"codeql-inventory: {compiled} tracked C/C++ file(s) in actual compile "
        f"actions ({len(INVENTORY_EXCLUSIONS)} reasoned exclusions, "
        f"{len(INVENTORY_ARCH_EXCLUSIONS)} architecture-gated)"
    )
    return 0


_SELFTEST_PAGES = """
[
  {
    "number": 7,
    "state": "open",
    "html_url": "https://example.invalid/alerts/7",
    "rule": {"id": "cpp/uncontrolled-arithmetic"},
    "tool": {"name": "CodeQL"},
    "most_recent_instance": {
      "commit_sha": "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa",
      "location": {"path": "bindings/c/src/mpmc.c", "start_line": 42}
    }
  },
  {
    "number": 2,
    "state": "open",
    "html_url": "https://example.invalid/alerts/2",
    "rule": {"id": "other/rule"},
    "tool": {"name": "OtherTool"},
    "most_recent_instance": {
      "commit_sha": "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa",
      "location": {"path": "other/file.c", "start_line": 1}
    }
  }
]
[
  {
    "number": 3,
    "state": "open",
    "html_url": "https://example.invalid/alerts/3",
    "rule": {"id": "cpp/wrong-commit"},
    "tool": {"name": "CodeQL"},
    "most_recent_instance": {
      "commit_sha": "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb",
      "location": {"path": "bindings/c/src/mpmc.c", "start_line": 9}
    }
  },
  {
    "number": 4,
    "state": "dismissed",
    "html_url": "https://example.invalid/alerts/4",
    "rule": {"id": "cpp/dismissed"},
    "tool": {"name": "CodeQL"},
    "most_recent_instance": {
      "commit_sha": "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa",
      "location": {"path": "bindings/c/src/mpmc.c", "start_line": 7}
    }
  },
  {
    "number": 9,
    "state": "open",
    "html_url": "https://example.invalid/alerts/9",
    "rule": {"id": "csharp/unsafe-call"},
    "tool": {"name": "CodeQL"},
    "most_recent_instance": {
      "commit_sha": "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa",
      "location": {"path": "bindings/csharp/Mpmc.Lean/ShmBorrow.cs", "start_line": 5}
    }
  }
]
"""

_SELFTEST_MALFORMED = {
    "empty response": "",
    "truncated JSON": '{bad-json"',
    "object instead of page": "{}",
    "alert without an instance": '[{"number": 7}]',
    "negative alert number": (
        '[{"number": -1, "state": "open", "html_url": "u",'
        ' "rule": {"id": "r"}, "tool": {"name": "CodeQL"},'
        ' "most_recent_instance": {"commit_sha": "c",'
        ' "location": {"path": "p", "start_line": 1}}}]'
    ),
}

_SELFTEST_MALFORMED_ANALYSES = {
    "analysis without a category": (
        '[{"ref": "refs/heads/main", "commit_sha": "c",'
        ' "tool": {"name": "CodeQL"}, "error": ""}]'
    ),
    "analysis without a ref": (
        '[{"category": "/language:rust", "commit_sha": "c",'
        ' "tool": {"name": "CodeQL"}, "error": ""}]'
    ),
    "analysis with a non-string error": (
        '[{"category": "/language:rust", "ref": "refs/heads/main",'
        ' "commit_sha": "c", "tool": {"name": "CodeQL"}, "error": 7}]'
    ),
}

_SELFTEST_REF = "refs/heads/main"
_SELFTEST_SHA = "a" * 40
_SELFTEST_OTHER_SHA = "b" * 40
_SELFTEST_ANALYSIS_KEY = ".github/workflows/codeql.yml:analyze"
_SELFTEST_EARLIER = "2025-12-31T00:00:00Z"
_SELFTEST_CREATED = "2026-01-01T00:00:00Z"
_SELFTEST_LATER = "2026-01-02T00:00:00Z"


def _analysis_fixture(  # noqa: PLR0913 - explicit fixture fields stay readable
    category: str,
    *,
    error: str = "",
    results: int = 0,
    created: str = _SELFTEST_CREATED,
    analysis_id: int = 1,
    sha: str = _SELFTEST_SHA,
    analysis_key: str = _SELFTEST_ANALYSIS_KEY,
    sarif: str = "sarif-fixture",
    tool_version: str = CODEQL_CLI_VERSION,
) -> dict[str, Any]:
    """Return one analysis API object for the self-test target commit."""
    return {
        "id": analysis_id,
        "category": f"{analysis_key}/language:{category}",
        "ref": _SELFTEST_REF,
        "commit_sha": sha,
        "analysis_key": analysis_key,
        "results_count": results,
        "rules_count": 10,
        "sarif_id": sarif,
        "created_at": created,
        "tool": {"name": DEFAULT_TOOL, "version": tool_version},
        "error": error,
    }


def _clean_analysis_objects() -> list[dict[str, Any]]:
    """Return one clean analysis object per expected category."""
    return [
        _analysis_fixture(category, analysis_id=index + 1)
        for index, category in enumerate(EXPECTED_CATEGORIES)
    ]


def _analysis_list_with(*extra: dict[str, Any]) -> list[dict[str, Any]]:
    """Return clean analyses for every category without ``extra`` categories."""
    replaced = {raw["category"].rsplit("/", 1)[-1] for raw in extra}
    return [
        raw
        for raw in _clean_analysis_objects()
        if raw["category"].rsplit("/", 1)[-1] not in replaced
    ] + list(extra)


def _missing_field(mapping: dict[str, Any], key: str) -> str:
    """Return a one-analysis page without ``key``."""
    raw = dict(mapping)
    del raw[key]
    return json.dumps([raw])


_SELFTEST_MALFORMED_ANALYSES = {
    "analysis without a category": _missing_field(
        _analysis_fixture("rust"), "category"
    ),
    "analysis without a ref": _missing_field(_analysis_fixture("rust"), "ref"),
    "analysis without a result count": _missing_field(
        _analysis_fixture("rust"), "results_count"
    ),
    "analysis without a creation time": _missing_field(
        _analysis_fixture("rust"), "created_at"
    ),
    "analysis with a non-string error": json.dumps(
        [{**_analysis_fixture("rust"), "error": 7}]
    ),
}

_SELFTEST_ANALYSES = json.dumps(_clean_analysis_objects())
_SELFTEST_ANALYSES_MISSING_RUST = json.dumps(
    [
        raw
        for raw in _clean_analysis_objects()
        if not raw["category"].endswith("/language:rust")
    ]
)
_SELFTEST_ANALYSES_MISSING_CPP = json.dumps(
    [
        raw
        for raw in _clean_analysis_objects()
        if not raw["category"].endswith("/language:c-cpp")
    ]
)
_SELFTEST_ANALYSES_WITH_OLD_FAILURE = json.dumps(
    [
        *[
            raw
            for raw in _clean_analysis_objects()
            if not raw["category"].endswith("/language:rust")
        ],
        _analysis_fixture(
            "rust",
            error="an earlier attempt failed",
            created=_SELFTEST_EARLIER,
            analysis_id=100,
        ),
        _analysis_fixture("rust", created=_SELFTEST_CREATED, analysis_id=101),
    ]
)
_SELFTEST_ANALYSES_FAILED_RUST = json.dumps(
    [
        *[
            raw
            for raw in _clean_analysis_objects()
            if not raw["category"].endswith("/language:rust")
        ],
        _analysis_fixture(
            "rust",
            error="the only rust analysis failed",
            created=_SELFTEST_LATER,
            analysis_id=100,
        ),
    ]
)
_SELFTEST_ANALYSES_NONZERO_CPP = json.dumps(
    _analysis_list_with(
        _analysis_fixture("c-cpp", results=2, created=_SELFTEST_LATER, analysis_id=100)
    )
)
_SELFTEST_ANALYSES_OLD_MASKED = json.dumps(
    [
        *[
            raw
            for raw in _clean_analysis_objects()
            if not raw["category"].endswith("/language:c-cpp")
        ],
        _analysis_fixture("c-cpp", created=_SELFTEST_EARLIER, analysis_id=50),
        _analysis_fixture("c-cpp", results=3, created=_SELFTEST_LATER, analysis_id=51),
    ]
)
_SELFTEST_ANALYSES_INCOHERENT_KEY = json.dumps(
    [
        {
            **raw,
            "analysis_key": ".github/workflows/other.yml:analyze",
        }
        if raw["category"].endswith("/language:c-cpp")
        else raw
        for raw in _clean_analysis_objects()
    ]
)
_SELFTEST_ANALYSES_VERSION_DRIFT = json.dumps(
    _analysis_list_with(
        _analysis_fixture(
            "c-cpp",
            created=_SELFTEST_LATER,
            analysis_id=100,
            tool_version="2.27.3",
        )
    )
)
_SELFTEST_ANALYSES_LATER_COMMIT = json.dumps(
    _analysis_list_with(
        _analysis_fixture(
            "c-cpp",
            created=_SELFTEST_LATER,
            analysis_id=100,
            sha=_SELFTEST_OTHER_SHA,
        )
    )
)
_SELFTEST_ANALYSES_MISSING_IDENTITY = json.dumps(
    _analysis_list_with(
        _analysis_fixture(
            "c-cpp",
            created=_SELFTEST_LATER,
            analysis_id=100,
            sarif="",
        )
    )
)
_SELFTEST_ANALYSES_MISSING_KEY = json.dumps(
    _analysis_list_with(
        _analysis_fixture(
            "c-cpp",
            created=_SELFTEST_LATER,
            analysis_id=100,
            analysis_key="",
        )
    )
)


def _alert_fixture(
    number: int,
    *,
    state: str = "open",
    tool: str = DEFAULT_TOOL,
    commit_sha: str = _SELFTEST_SHA,
) -> dict[str, Any]:
    """Return one code-scanning alert API object for the self-test."""
    return {
        "number": number,
        "state": state,
        "html_url": f"https://example.invalid/alerts/{number}",
        "rule": {"id": "cpp/fixture"},
        "tool": {"name": tool},
        "most_recent_instance": {
            "commit_sha": commit_sha,
            "location": {"path": "bindings/c/src/mpmc.c", "start_line": 1},
        },
    }


_SELFTEST_CLEAN_ALERTS = json.dumps([_alert_fixture(6, state="dismissed")])
_SELFTEST_DISPLACED_ALERTS = json.dumps(
    [_alert_fixture(5, commit_sha=_SELFTEST_OTHER_SHA)]
)
_SELFTEST_MATCHING_ALERTS = json.dumps([_alert_fixture(7)])


def _selftest_error(text: str) -> str | None:
    """Return the fail-closed error for ``text``, or ``None`` when accepted."""
    try:
        [parse_alert(raw) for raw in parse_pages(text)]
    except AlertQueryError as error:
        return str(error)
    return None


def _scenario_failures(
    label: str,
    analyses_text: str,
    alerts_text: str,
    *,
    expected_pass: bool,
) -> list[str]:
    """Return the verification failures for one evidence scenario."""
    try:
        analyses = parse_analyses(analyses_text)
        alerts = parse_alerts(alerts_text)
    except AlertQueryError as error:
        return [f"{label}: fixture failed to parse: {error}"]
    gaps = analysis_failures(
        analyses,
        ref=_SELFTEST_REF,
        sha=_SELFTEST_SHA,
        tool=DEFAULT_TOOL,
        expected_categories=EXPECTED_CATEGORIES,
    )
    matches = open_alerts(alerts, tool=DEFAULT_TOOL)
    passed = not gaps and not matches
    if passed != expected_pass:
        numbers = [alert.number for alert in matches]
        return [
            (
                f"{label}: expected {'pass' if expected_pass else 'fail'}, "
                f"got gaps={gaps} matches={numbers}"
            )
        ]
    expectations = {
        "missing category": "no CodeQL analysis for category /language:rust",
        "displaced instance without analysis": "language:c-cpp",
        "failed category": "failed: the only rust analysis failed",
        "nonzero result count": "reports 2 result(s)",
        "old analysis does not mask a newer rerun": "reports 3 result(s)",
        "incoherent analysis key": "for its analysis key",
        "CLI version drift": "2.27.3",
        "later analysis commit": f"is commit {_SELFTEST_OTHER_SHA}",
        "missing upload identity": "no analysis key or SARIF upload identity",
        "missing analysis key": "no analysis key or SARIF upload identity",
    }
    required = expectations.get(label)
    if required is not None and not any(required in gap for gap in gaps):
        return [f"{label} did not report the {required} gap"]
    return []


def _evidence_selftest(failures: list[str]) -> None:
    """Exercise analyses, displaced instances, empty results, and API failures."""
    scenarios = (
        ("clean set", _SELFTEST_ANALYSES, "[]", True),
        ("dismissed alert", _SELFTEST_ANALYSES, _SELFTEST_CLEAN_ALERTS, True),
        (
            "displaced latest instance",
            _SELFTEST_ANALYSES,
            _SELFTEST_DISPLACED_ALERTS,
            False,
        ),
        (
            "missing category",
            _SELFTEST_ANALYSES_MISSING_RUST,
            "[]",
            False,
        ),
        (
            "displaced instance without analysis",
            _SELFTEST_ANALYSES_MISSING_CPP,
            _SELFTEST_DISPLACED_ALERTS,
            False,
        ),
        (
            "failed analysis with later success",
            _SELFTEST_ANALYSES_WITH_OLD_FAILURE,
            "[]",
            True,
        ),
        (
            "failed category",
            _SELFTEST_ANALYSES_FAILED_RUST,
            "[]",
            False,
        ),
        (
            "nonzero result count",
            _SELFTEST_ANALYSES_NONZERO_CPP,
            "[]",
            False,
        ),
        (
            "old analysis does not mask a newer rerun",
            _SELFTEST_ANALYSES_OLD_MASKED,
            "[]",
            False,
        ),
        (
            "incoherent analysis key",
            _SELFTEST_ANALYSES_INCOHERENT_KEY,
            "[]",
            False,
        ),
        (
            "CLI version drift",
            _SELFTEST_ANALYSES_VERSION_DRIFT,
            "[]",
            False,
        ),
        (
            "later analysis commit",
            _SELFTEST_ANALYSES_LATER_COMMIT,
            "[]",
            False,
        ),
        (
            "missing upload identity",
            _SELFTEST_ANALYSES_MISSING_IDENTITY,
            "[]",
            False,
        ),
        (
            "missing analysis key",
            _SELFTEST_ANALYSES_MISSING_KEY,
            "[]",
            False,
        ),
        ("empty result", "[]", "[]", False),
        ("matching alert", _SELFTEST_ANALYSES, _SELFTEST_MATCHING_ALERTS, False),
    )
    for label, analyses_text, alerts_text, expected_pass in scenarios:
        failures.extend(
            _scenario_failures(
                label, analyses_text, alerts_text, expected_pass=expected_pass
            )
        )

    def fixed_analyses(_repo: str, _ref: str) -> str:
        """Return the complete self-test analyses."""
        return _SELFTEST_ANALYSES

    def failing_analyses(_repo: str, _ref: str) -> str:
        """Raise a simulated analyses API failure."""
        msg = "simulated analyses API failure"
        raise AlertQueryError(msg)

    def failing_alerts(_repo: str, _ref: str) -> str:
        """Raise a simulated alerts API failure."""
        msg = "simulated alerts API failure"
        raise AlertQueryError(msg)

    for label, fetch_analyses, fetch_alerts in (
        ("analyses API failure", failing_analyses, fetch_alert_json),
        ("alerts API failure", fixed_analyses, failing_alerts),
    ):
        with contextlib.redirect_stderr(io.StringIO()):
            status = run_gate(
                "owner/repo",
                _SELFTEST_REF,
                _SELFTEST_SHA,
                DEFAULT_TOOL,
                fetch_analyses=fetch_analyses,
                fetch_alerts=fetch_alerts,
            )
        if status != 1:
            failures.append(f"{label} did not fail the gate")


def _inventory_selftest(failures: list[str]) -> None:
    """Exercise compile-action parsing, coverage gaps, and exclusions."""
    inputs = parse_aquery_inputs(
        "action 'Compiling x'\n"
        "  Mnemonic: CppCompile\n"
        "  Inputs: [bazel-out/x.cppmap, bindings/c/src/mpmc.c,"
        " external/foo.h, /abs.cc, bindings/c/include/mpmc.h]\n"
        "  Outputs: [bazel-out/x.o]\n"
    )
    expected_inputs = {
        "bindings/c/src/mpmc.c",
        "bindings/c/include/mpmc.h",
    }
    if inputs != expected_inputs:
        failures.append(
            f"aquery input parsing returned {sorted(inputs)}, "
            f"expected {sorted(expected_inputs)}"
        )
    tracked = [
        "bindings/c/src/mpmc.c",
        "tests/consumer/main.c",
        "verification/cbmc/queue_init.c",
        "bindings/c/tests/test_lse_gate.c",
    ]
    covered = {"bindings/c/src/mpmc.c", "tests/consumer/main.c"}
    exclusions = {"verification/cbmc/queue_init.c": "CBMC proof harness"}
    if inventory_failures(tracked, covered, exclusions, host_arch="x86_64"):
        failures.append("clean x86_64 inventory reported a gap")
    arm_missing = inventory_failures(tracked, covered, exclusions, host_arch="arm64")
    if not any("on arm64" in failure for failure in arm_missing):
        failures.append("uncovered architecture source was accepted on arm64")
    missing = inventory_failures(
        [*tracked, "bindings/c/src/uncovered.c"],
        covered,
        exclusions,
        host_arch="x86_64",
    )
    if not any("uncovered.c" in failure for failure in missing):
        failures.append("uncovered source was not reported")
    stale = inventory_failures(
        tracked,
        covered | {"verification/cbmc/queue_init.c"},
        exclusions,
        host_arch="x86_64",
    )
    if not any("already covered" in failure for failure in stale):
        failures.append("stale exclusion was not reported")
    unknown = inventory_failures(
        tracked,
        covered,
        {"verification/cbmc/missing.c": "reason"},
        host_arch="x86_64",
    )
    if not any("not a tracked" in failure for failure in unknown):
        failures.append("untracked exclusion was not reported")
    unreasoned = inventory_failures(
        tracked,
        covered,
        {"verification/cbmc/queue_init.c": " "},
        host_arch="x86_64",
    )
    if not any("no reason" in failure for failure in unreasoned):
        failures.append("reasonless exclusion was not reported")


def selftest() -> int:
    """Exercise parsing, filtering, reporting, and fail-closed behavior."""
    try:
        alerts = parse_alerts(_SELFTEST_PAGES)
    except AlertQueryError as error:
        print(f"selftest: fixture failed to parse: {error}", file=sys.stderr)
        return 1
    matching_sha = "a" * 40
    matches = open_alerts(alerts, tool=DEFAULT_TOOL)
    failures: list[str] = []
    numbers = [alert.number for alert in matches]
    if numbers != [7, 3, 9]:
        failures.append(f"open-alert filter returned {numbers}, expected [7, 3, 9]")
    exact = [alert for alert in matches if alert.commit_sha == matching_sha]
    if [alert.number for alert in exact] != [7, 9]:
        failures.append("failed to separate exact-commit alert instances")
    reported = matches[0].report() if matches else ""
    failures.extend(
        f"report {reported!r} lacks {field!r}"
        for field in (
            "#7",
            "cpp/uncontrolled-arithmetic",
            "bindings/c/src/mpmc.c:42",
            "https://example.invalid/alerts/7",
            matching_sha,
        )
        if field not in reported
    )
    for label, text in _SELFTEST_MALFORMED.items():
        if _selftest_error(text) is None:
            failures.append(f"{label} did not fail closed")
    for label, text in _SELFTEST_MALFORMED_ANALYSES.items():
        try:
            parse_analyses(text)
        except AlertQueryError:
            continue
        failures.append(f"{label} did not fail closed")
    _evidence_selftest(failures)
    _inventory_selftest(failures)
    if failures:
        for failure in failures:
            print(f"selftest: {failure}", file=sys.stderr)
        return 1
    print(
        "codeql selftest: ok (pagination, newest analysis per category, result "
        "counts, analysis keys, upload identity, CLI version, displaced alert "
        "instances, API failures, compile-action inventory, fail-closed JSON)"
    )
    return 0


def main(argv: list[str] | None = None) -> int:
    """Run the evidence gate, the inventory check, or the self-test."""
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--repo", help="repository as OWNER/NAME")
    parser.add_argument("--ref", help="full ref, for example refs/heads/main")
    parser.add_argument("--sha", help="exact 40-character commit SHA")
    parser.add_argument("--tool", default=DEFAULT_TOOL, help="alert tool name")
    parser.add_argument(
        "--inventory",
        action="store_true",
        help="check tracked first-party C/C++ files against the CodeQL build",
    )
    parser.add_argument(
        "--bazel",
        default="bazel",
        help="Bazel/Bazelisk executable used by --inventory (default: bazel)",
    )
    parser.add_argument(
        "--selftest",
        action="store_true",
        help="run the offline self-test instead of querying the API",
    )
    args = parser.parse_args(argv)
    if args.selftest:
        return selftest()
    if args.inventory:
        return run_inventory(args.bazel)
    if args.repo is None or args.ref is None or args.sha is None:
        parser.error("--repo, --ref, and --sha are required unless --selftest is used")
    repo = args.repo
    if repo.count("/") != 1 or not all(repo.split("/")):
        parser.error("--repo must be OWNER/NAME")
    ref = args.ref
    if not ref.startswith("refs/") or " " in ref:
        parser.error("--ref must be a full ref such as refs/heads/main")
    sha = args.sha
    if SHA_PATTERN.fullmatch(sha) is None:
        parser.error("--sha must be a 40-character lowercase hexadecimal commit id")
    tool = args.tool
    if not tool:
        parser.error("--tool must be a non-empty alert tool name")
    return run_gate(repo, ref, sha, tool)


if __name__ == "__main__":
    raise SystemExit(main())
