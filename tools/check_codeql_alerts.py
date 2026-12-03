#!/usr/bin/env python3
# Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
# SPDX-License-Identifier: CPAL-1.0
"""Fail when an exact commit has open code-scanning alerts from one tool.

The CodeQL workflow and the release workflow must gate on the analysis of the
commit they just built, not on alerts inherited from an older commit on the
same branch.  This tool asks the code-scanning alerts API for open alerts at
one exact ref, keeps the alerts whose most recent instance is the requested
commit, and reports every match.  A failed ``gh`` call, empty output, or JSON
that does not match the alerts schema is a failure rather than an empty result.
"""

from __future__ import annotations

import argparse
import json
import re
import subprocess
import sys
from dataclasses import dataclass
from typing import Any

DEFAULT_TOOL = "CodeQL"
GH_TIMEOUT_SECONDS = 120
SHA_PATTERN = re.compile(r"[0-9a-f]{40}")


class AlertQueryError(Exception):
    """The alert response is unavailable or cannot be trusted."""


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
            f" ({self.tool}) {self.url}"
        )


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


def _integer(mapping: dict[str, Any], key: str, label: str) -> int:
    """Return a required non-negative integer field."""
    value = mapping.get(key)
    if not isinstance(value, int) or isinstance(value, bool) or value < 0:
        msg = f"{label}.{key} is missing or not a non-negative integer"
        raise AlertQueryError(msg)
    return value


def parse_pages(text: str) -> list[object]:
    """Parse the concatenated JSON arrays emitted by ``gh api --paginate``.

    An empty response is treated as an error: a successful query with no
    alerts still returns one page containing ``[]``.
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
            msg = f"malformed alert JSON at byte {position}: {error}"
            raise AlertQueryError(msg) from error
        if not isinstance(value, list):
            msg = "alert response page is not a JSON array"
            raise AlertQueryError(msg)
        pages.extend(value)
    if not pages and not text.strip():
        msg = "alert response is empty"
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


def fetch_alert_json(repo: str, ref: str) -> str:
    """Return the concatenated open-alert pages for one exact ref."""
    command = [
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
        f"ref={ref}",
        "-f",
        "per_page=100",
        f"repos/{repo}/code-scanning/alerts",
    ]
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


def matching_alerts(alerts: list[Alert], *, sha: str, tool: str) -> list[Alert]:
    """Return the open alerts from ``tool`` whose latest instance is ``sha``."""
    return [
        alert
        for alert in alerts
        if alert.state == "open" and alert.tool == tool and alert.commit_sha == sha
    ]


def run_gate(repo: str, ref: str, sha: str, tool: str) -> int:
    """Query alerts, print every match, and return the process status."""
    try:
        raw_alerts = parse_pages(fetch_alert_json(repo, ref))
        alerts = [parse_alert(raw) for raw in raw_alerts]
    except AlertQueryError as error:
        print(f"codeql-alerts: {error}", file=sys.stderr)
        return 1
    matches = matching_alerts(alerts, sha=sha, tool=tool)
    for alert in matches:
        print(alert.report(), file=sys.stderr)
    if matches:
        print(
            f"codeql-alerts: {len(matches)} open {tool} alert(s) "
            f"for commit {sha} at {ref}",
            file=sys.stderr,
        )
        return 1
    print(f"codeql-alerts: no open {tool} alerts for commit {sha} at {ref}")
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


def _selftest_error(text: str) -> str | None:
    """Return the fail-closed error for ``text``, or ``None`` when accepted."""
    try:
        [parse_alert(raw) for raw in parse_pages(text)]
    except AlertQueryError as error:
        return str(error)
    return None


def selftest() -> int:
    """Exercise parsing, filtering, reporting, and fail-closed behavior."""
    try:
        alerts = [parse_alert(raw) for raw in parse_pages(_SELFTEST_PAGES)]
    except AlertQueryError as error:
        print(f"selftest: fixture failed to parse: {error}", file=sys.stderr)
        return 1
    matching_sha = "a" * 40
    matches = matching_alerts(alerts, sha=matching_sha, tool=DEFAULT_TOOL)
    failures: list[str] = []
    numbers = [alert.number for alert in matches]
    if numbers != [7, 9]:
        failures.append(f"exact-commit/tool filter returned {numbers}, expected [7, 9]")
    reported = matches[0].report() if matches else ""
    failures.extend(
        f"report {reported!r} lacks {field!r}"
        for field in (
            "#7",
            "cpp/uncontrolled-arithmetic",
            "bindings/c/src/mpmc.c:42",
            "https://example.invalid/alerts/7",
        )
        if field not in reported
    )
    for label, text in _SELFTEST_MALFORMED.items():
        if _selftest_error(text) is None:
            failures.append(f"{label} did not fail closed")
    if failures:
        for failure in failures:
            print(f"selftest: {failure}", file=sys.stderr)
        return 1
    print(
        "codeql-alerts selftest: ok (pagination, exact commit/tool filter, "
        "report fields, fail-closed JSON)"
    )
    return 0


def main(argv: list[str] | None = None) -> int:
    """Run the alert gate or the offline self-test."""
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--repo", help="repository as OWNER/NAME")
    parser.add_argument("--ref", help="full ref, for example refs/heads/main")
    parser.add_argument("--sha", help="exact 40-character commit SHA")
    parser.add_argument("--tool", default=DEFAULT_TOOL, help="alert tool name")
    parser.add_argument(
        "--selftest",
        action="store_true",
        help="run the offline parser self-test instead of querying the API",
    )
    args = parser.parse_args(argv)
    if args.selftest:
        return selftest()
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
