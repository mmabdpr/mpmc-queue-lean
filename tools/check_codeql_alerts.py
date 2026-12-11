#!/usr/bin/env python3
# Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
# SPDX-License-Identifier: CPAL-1.0
"""Gate CodeQL evidence: exact SARIF provenance, open alerts, and inventory.

The CodeQL workflow and the release workflow must gate on the analysis of the
commit they just built, not on alerts inherited from an older commit or an
older upload for the same commit.  Each analyze job records the ``sarif-id``
returned by the pinned action after querying that upload's processing status
and filtered analysis records.  The aggregate gate then accepts exactly one
provenance document per expected language, from the current workflow run and
attempt, validates its independently expected analysis key and category, and
re-queries the SARIF upload and its analysis before querying open alerts.  A
missing, duplicate, stale, failed, or unprepared upload never turns into a
clean result.  A failed ``gh`` call, empty output, or JSON that does not match
the API schema is a failure rather than an empty result.

The release gate verifies the recorded push run attempt through the Actions
API, requires one completed successful ``Analyze <language>`` job per expected
language and no other analyze job, and requires exactly one provenance document
per expected language from that attempt.  Each provenance document must sit in
its own `codeql-provenance-<attempt>-<language>` artifact directory matching
its recorded language, so a swapped c-cpp/csharp payload fails.  Each document
must name the selected run id and attempt, the exact ref and commit, the
expected language, analysis key, category, tool, CLI version, and a non-empty
SARIF upload id.  The gate re-queries each recorded upload and requires exactly one
clean analysis carrying that SARIF id.  Any attempt-window analysis for the
same category with a different or missing SARIF id is rejected, so a lookalike
parse at the same ref, commit, and time cannot substitute for the recorded
upload.  There is no API-only release fallback: if the selected attempt's
provenance documents cannot be read, the release fails closed.

``--inventory`` checks the other direction: every tracked first-party C/C++
file must be referenced by a target in the C/C++ extraction build or listed in
a reasoned exclusion.
"""

from __future__ import annotations

import argparse
import contextlib
import io
import json
import re
import runpy
import subprocess
import sys
import tempfile
from dataclasses import dataclass, replace
from pathlib import Path
from typing import TYPE_CHECKING, Any, cast
from unittest import mock

if TYPE_CHECKING:
    from collections.abc import Callable, Iterator

DEFAULT_TOOL = "CodeQL"
CODEQL_CLI_VERSION = "2.27.6"
GH_TIMEOUT_SECONDS = 120
BAZEL_TIMEOUT_SECONDS = 300
SHA_PATTERN = re.compile(r"[0-9a-f]{40}")
EXPECTED_CATEGORIES = ("c-cpp", "csharp", "python", "actions")
EXPECTED_ANALYSIS_KEY = ".github/workflows/codeql.yml:analyze"
EXPECTED_WORKFLOW = ".github/workflows/codeql.yml"
# The analyze step passes ``category: /language:<lang>``.  The action keeps
# that literal value in the SARIF run and GitHub records it as the analysis
# category; it does not prefix the workflow/analyze key.
EXPECTED_CATEGORY_PREFIX = "/language:"
PROVENANCE_SCHEMA = 2
PROVENANCE_ARTIFACT_PREFIX = "codeql-provenance"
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
    "//examples/cross_language:cpp_node union "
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


@dataclass(frozen=True)
class SarifStatus:
    """The processing state of one uploaded SARIF file."""

    processing_status: str
    errors: tuple[str, ...]


@dataclass(frozen=True)
class RunEvidence:
    """The exact workflow run attempt, verified through the Actions API."""

    id: int
    attempt: int
    head_branch: str
    sha: str
    event: str
    status: str
    conclusion: str
    workflow_path: str
    started_at: str
    updated_at: str


@dataclass(frozen=True)
class JobEvidence:
    """One workflow job in the recorded run attempt."""

    name: str
    status: str
    conclusion: str


@dataclass(frozen=True)
class RunIdentity:
    """The exact workflow run, ref, and commit that must be named."""

    run_id: int
    run_attempt: int
    ref: str
    sha: str


@dataclass(frozen=True)
class AnalysisExpectation:
    """The exact analysis identity one SARIF upload must carry."""

    language: str
    sarif_id: str
    ref: str
    sha: str
    tool: str

    @property
    def category(self) -> str:
        """Return the independently expected category for this language."""
        return expected_category(self.language)


@dataclass(frozen=True)
class ProvenanceRequest:
    """The inputs for validating and recording one analyze job's upload."""

    path: Path
    language: str
    sarif_id: str
    repo: str
    identity: RunIdentity
    tool: str

    def expectation(self) -> AnalysisExpectation:
        """Return the analysis identity this request must observe."""
        return AnalysisExpectation(
            language=self.language,
            sarif_id=self.sarif_id,
            ref=self.identity.ref,
            sha=self.identity.sha,
            tool=self.tool,
        )


@dataclass(frozen=True)
class GateSpec:
    """The exact evidence one alert gate must validate."""

    repo: str
    identity: RunIdentity
    tool: str
    provenance_dir: Path
    expected_categories: tuple[str, ...] = EXPECTED_CATEGORIES


@dataclass(frozen=True)
class Provenance:
    """The identity of one analyze job's exact SARIF upload."""

    schema: int
    language: str
    analysis_key: str
    category: str
    sarif_id: str
    run_id: int
    run_attempt: int
    ref: str
    sha: str
    workflow: str
    tool: str
    tool_version: str
    artifact_dir: str = ""

    def as_json(self) -> dict[str, object]:
        """Return the JSON object written to the provenance artifact."""
        return {
            "schema": self.schema,
            "language": self.language,
            "analysis_key": self.analysis_key,
            "category": self.category,
            "sarif_id": self.sarif_id,
            "run_id": self.run_id,
            "run_attempt": self.run_attempt,
            "ref": self.ref,
            "sha": self.sha,
            "workflow": self.workflow,
            "tool": self.tool,
            "tool_version": self.tool_version,
        }


@dataclass(frozen=True)
class ReleaseSpec:
    """The exact attempt evidence a release gate must validate."""

    repo: str
    identity: RunIdentity
    tool: str
    provenance_dir: Path
    expected_categories: tuple[str, ...] = EXPECTED_CATEGORIES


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


def _explicit_string(mapping: dict[str, Any], key: str, label: str) -> str:
    """Return a required string field that may be empty but not absent or null."""
    value = mapping.get(key)
    if not isinstance(value, str):
        msg = f"{label}.{key} is missing, null, or not a string"
        raise AlertQueryError(msg)
    return value


def _integer(mapping: dict[str, Any], key: str, label: str) -> int:
    """Return a required non-negative integer field."""
    value = mapping.get(key)
    if not isinstance(value, int) or isinstance(value, bool) or value < 0:
        msg = f"{label}.{key} is missing or not a non-negative integer"
        raise AlertQueryError(msg)
    return value


def _positive_integer(mapping: dict[str, Any], key: str, label: str) -> int:
    """Return a required positive integer field."""
    value = mapping.get(key)
    if not isinstance(value, int) or isinstance(value, bool) or value <= 0:
        msg = f"{label}.{key} is missing or not a positive integer"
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


def parse_single_object(text: str, label: str) -> dict[str, Any]:
    """Parse one JSON object response, rejecting empty or non-object text."""
    if not text.strip():
        msg = f"{label} response is empty"
        raise AlertQueryError(msg)
    try:
        value = json.loads(text)
    except json.JSONDecodeError as error:
        msg = f"{label} response is not valid JSON: {error}"
        raise AlertQueryError(msg) from error
    return _object(value, label)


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
        error=_explicit_string(analysis, "error", "analysis"),
    )


def parse_alerts(text: str) -> list[Alert]:
    """Parse and validate every alert in the paginated response text."""
    return [parse_alert(raw) for raw in parse_pages(text)]


def parse_analyses(text: str) -> list[Analysis]:
    """Parse and validate every analysis in the paginated response text."""
    return [parse_analysis(raw) for raw in parse_pages(text)]


def parse_sarif_status(text: str) -> SarifStatus:
    """Validate one SARIF upload status object.

    GitHub omits ``errors`` when the upload has none, so a missing or null
    field means an empty error list.  A present value of any other type is
    malformed and fails closed.
    """
    raw = parse_single_object(text, "SARIF upload status")
    status = _string(raw, "processing_status", "SARIF upload status")
    errors = raw.get("errors")
    if errors is None:
        errors = []
    elif not isinstance(errors, list):
        msg = "SARIF upload status.errors is present but not a list"
        raise AlertQueryError(msg)
    return SarifStatus(
        processing_status=status,
        errors=tuple(str(error) for error in errors),
    )


def parse_run_evidence(text: str) -> RunEvidence:
    """Validate one workflow run attempt object and return its gate fields."""
    raw = parse_single_object(text, "workflow run attempt")
    return RunEvidence(
        id=_integer(raw, "id", "workflow run attempt"),
        attempt=_integer(raw, "run_attempt", "workflow run attempt"),
        head_branch=_string(raw, "head_branch", "workflow run attempt"),
        sha=_string(raw, "head_sha", "workflow run attempt"),
        event=_string(raw, "event", "workflow run attempt"),
        status=_string(raw, "status", "workflow run attempt"),
        conclusion=_optional_string(raw, "conclusion", "workflow run attempt"),
        workflow_path=_string(raw, "path", "workflow run attempt"),
        started_at=_string(raw, "run_started_at", "workflow run attempt"),
        updated_at=_string(raw, "updated_at", "workflow run attempt"),
    )


def parse_job(raw: object) -> JobEvidence:
    """Validate one workflow job object and return its gate fields."""
    job = _object(raw, "workflow job")
    return JobEvidence(
        name=_string(job, "name", "workflow job"),
        status=_string(job, "status", "workflow job"),
        conclusion=_optional_string(job, "conclusion", "workflow job"),
    )


def parse_jobs(text: str) -> list[JobEvidence]:
    """Parse every job in one or more paginated job-list responses."""
    decoder = json.JSONDecoder()
    jobs: list[JobEvidence] = []
    position = 0
    while True:
        while position < len(text) and text[position].isspace():
            position += 1
        if position == len(text):
            break
        try:
            value, position = decoder.raw_decode(text, position)
        except json.JSONDecodeError as error:
            msg = f"malformed job-list JSON at byte {position}: {error}"
            raise AlertQueryError(msg) from error
        page = _object(value, "workflow job page")
        raw_jobs = page.get("jobs")
        if not isinstance(raw_jobs, list):
            msg = "workflow job page.jobs is missing or not a JSON array"
            raise AlertQueryError(msg)
        jobs.extend(parse_job(raw) for raw in raw_jobs)
    if not jobs and not text.strip():
        msg = "workflow job response is empty"
        raise AlertQueryError(msg)
    return jobs


def parse_provenance(text: str, label: str) -> Provenance:
    """Validate one recorded provenance document."""
    raw = parse_single_object(text, label)
    schema = _integer(raw, "schema", label)
    if schema != PROVENANCE_SCHEMA:
        msg = f"{label}.schema is {schema}, expected {PROVENANCE_SCHEMA}"
        raise AlertQueryError(msg)
    return Provenance(
        schema=schema,
        language=_string(raw, "language", label),
        analysis_key=_string(raw, "analysis_key", label),
        category=_string(raw, "category", label),
        sarif_id=_string(raw, "sarif_id", label),
        run_id=_positive_integer(raw, "run_id", label),
        run_attempt=_positive_integer(raw, "run_attempt", label),
        ref=_string(raw, "ref", label),
        sha=_string(raw, "sha", label),
        workflow=_string(raw, "workflow", label),
        tool=_string(raw, "tool", label),
        tool_version=_string(raw, "tool_version", label),
    )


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


def fetch_sarif_json(repo: str, sarif_id: str) -> str:
    """Return the processing status of one exact SARIF upload."""
    return _run_gh(
        [
            "gh",
            "api",
            "--method",
            "GET",
            "-H",
            "Accept: application/vnd.github+json",
            f"repos/{repo}/code-scanning/sarifs/{sarif_id}",
        ]
    )


def fetch_sarif_analysis_json(repo: str, sarif_id: str) -> str:
    """Return the analyses attributed to one exact SARIF upload."""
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
            f"sarif_id={sarif_id}",
            "-f",
            "per_page=100",
            f"repos/{repo}/code-scanning/analyses",
        ]
    )


def fetch_run_attempt_json(repo: str, run_id: int, attempt: int) -> str:
    """Return one exact workflow run attempt."""
    return _run_gh(
        [
            "gh",
            "api",
            "--method",
            "GET",
            "-H",
            "Accept: application/vnd.github+json",
            f"repos/{repo}/actions/runs/{run_id}/attempts/{attempt}",
        ]
    )


def fetch_run_jobs_json(repo: str, run_id: int, attempt: int) -> str:
    """Return every job in one exact workflow run attempt."""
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
            "per_page=100",
            f"repos/{repo}/actions/runs/{run_id}/attempts/{attempt}/jobs",
        ]
    )


def fetch_ref_analyses_json(repo: str, ref: str) -> str:
    """Return every analysis attributed to one exact ref."""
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


@dataclass(frozen=True)
class Fetchers:
    """Injectable GitHub API readers used by the gate and its self-test."""

    sarif: Callable[[str, str], str] = fetch_sarif_json
    analyses: Callable[[str, str], str] = fetch_sarif_analysis_json
    alerts: Callable[[str, str], str] = fetch_alert_json


DEFAULT_FETCHERS = Fetchers()


@dataclass(frozen=True)
class ReleaseFetchers:
    """Injectable API readers used by the provenance-bound release gate."""

    run: Callable[[str, int, int], str] = fetch_run_attempt_json
    jobs: Callable[[str, int, int], str] = fetch_run_jobs_json
    analyses: Callable[[str, str], str] = fetch_ref_analyses_json
    sarif: Callable[[str, str], str] = fetch_sarif_json
    sarif_analyses: Callable[[str, str], str] = fetch_sarif_analysis_json
    alerts: Callable[[str, str], str] = fetch_alert_json


DEFAULT_RELEASE_FETCHERS = ReleaseFetchers()


def open_alerts(alerts: list[Alert], *, tool: str) -> list[Alert]:
    """Return every open alert from ``tool`` at the queried ref."""
    return [alert for alert in alerts if alert.state == "open" and alert.tool == tool]


def expected_category(language: str) -> str:
    """Return the independently expected category for one analyze job."""
    return f"{EXPECTED_CATEGORY_PREFIX}{language}"


def _branch_name(ref: str) -> str:
    """Return the branch named by a full branch ref, or ``""`` for another ref."""
    if not ref.startswith("refs/heads/"):
        return ""
    return ref.removeprefix("refs/heads/")


def sarif_status_failures(status: SarifStatus, sarif_id: str) -> list[str]:
    """Return the processing failures for one SARIF upload."""
    failures: list[str] = []
    if status.processing_status != "complete":
        failures.append(
            f"SARIF upload {sarif_id} processing status is "
            f"{status.processing_status!r}, expected 'complete'"
        )
    if status.errors:
        failures.append(
            f"SARIF upload {sarif_id} reports errors: " + "; ".join(status.errors)
        )
    return failures


def _analysis_field_failures(
    analysis: Analysis,
    expectation: AnalysisExpectation,
) -> list[str]:
    """Return the field failures for one matched analysis record."""
    category = expectation.category
    failures: list[str] = []
    if analysis.category != category:
        failures.append(
            f"analysis category is {analysis.category!r}, expected {category!r}"
        )
    if analysis.analysis_key != EXPECTED_ANALYSIS_KEY:
        failures.append(
            f"analysis key is {analysis.analysis_key!r}, expected "
            f"{EXPECTED_ANALYSIS_KEY!r}"
        )
    if analysis.ref != expectation.ref:
        failures.append(
            f"analysis ref is {analysis.ref!r}, expected {expectation.ref!r}"
        )
    if analysis.commit_sha != expectation.sha:
        failures.append(
            f"analysis commit is {analysis.commit_sha}, expected {expectation.sha}"
        )
    if analysis.tool != expectation.tool:
        failures.append(
            f"analysis tool is {analysis.tool!r}, expected {expectation.tool!r}"
        )
    if analysis.tool_version != CODEQL_CLI_VERSION:
        failures.append(
            f"analysis used CLI {analysis.tool_version}, expected reviewed "
            f"{CODEQL_CLI_VERSION}"
        )
    if analysis.results_count != 0:
        failures.append(
            f"analysis reports {analysis.results_count} result(s), expected zero"
        )
    if analysis.rules_count <= 0:
        failures.append(
            "analysis reports no rules, expected a non-empty rule inventory"
        )
    if analysis.error:
        failures.append(f"analysis failed: {analysis.error!r}")
    return failures


def analysis_evidence_failures(
    analyses: list[Analysis],
    expectation: AnalysisExpectation,
) -> list[str]:
    """Validate the single analysis record for one exact SARIF upload."""
    matching = [
        analysis for analysis in analyses if analysis.sarif_id == expectation.sarif_id
    ]
    if not matching:
        return [
            (
                f"no {expectation.tool} analysis record for SARIF upload "
                f"{expectation.sarif_id}"
            )
        ]
    if len(matching) != 1:
        return [
            (
                f"{len(matching)} {expectation.tool} analysis records reference SARIF "
                f"upload {expectation.sarif_id}, expected exactly one"
            )
        ]
    return _analysis_field_failures(matching[0], expectation)


def _provenance_entry_failures(
    provenance: Provenance,
    identity: RunIdentity,
    tool: str,
) -> list[str]:
    """Return the identity failures for one provenance document."""
    language = provenance.language
    failures: list[str] = []
    if provenance.analysis_key != EXPECTED_ANALYSIS_KEY:
        failures.append(
            f"provenance for {language!r} names analysis key "
            f"{provenance.analysis_key!r}, expected {EXPECTED_ANALYSIS_KEY!r}"
        )
    if provenance.category != expected_category(language):
        failures.append(
            f"provenance for {language!r} names category "
            f"{provenance.category!r}, expected "
            f"{expected_category(language)!r}"
        )
    if provenance.tool != tool:
        failures.append(
            f"provenance for {language!r} names tool {provenance.tool!r}, "
            f"expected {tool!r}"
        )
    if provenance.tool_version != CODEQL_CLI_VERSION:
        failures.append(
            f"provenance for {language!r} records CodeQL CLI "
            f"{provenance.tool_version!r}, expected reviewed {CODEQL_CLI_VERSION!r}"
        )
    if provenance.run_id != identity.run_id:
        failures.append(
            f"provenance for {language!r} is from run {provenance.run_id}, "
            f"expected {identity.run_id}"
        )
    if provenance.run_attempt != identity.run_attempt:
        failures.append(
            f"provenance for {language!r} is from attempt "
            f"{provenance.run_attempt}, expected {identity.run_attempt}"
        )
    if provenance.ref != identity.ref:
        failures.append(
            f"provenance for {language!r} is for ref {provenance.ref!r}, "
            f"expected {identity.ref!r}"
        )
    if provenance.sha != identity.sha:
        failures.append(
            f"provenance for {language!r} is for commit {provenance.sha}, "
            f"expected {identity.sha}"
        )
    if provenance.workflow != EXPECTED_WORKFLOW:
        failures.append(
            f"provenance for {language!r} names workflow "
            f"{provenance.workflow!r}, expected {EXPECTED_WORKFLOW!r}"
        )
    return failures


def provenance_failures(
    provenances: list[Provenance],
    identity: RunIdentity,
    *,
    tool: str = DEFAULT_TOOL,
    expected_languages: tuple[str, ...] = EXPECTED_CATEGORIES,
) -> list[str]:
    """Validate the exact per-language provenance document set."""
    failures: list[str] = []
    by_language: dict[str, Provenance] = {}
    expected = set(expected_languages)
    for provenance in provenances:
        language = provenance.language
        if language not in expected:
            failures.append(f"unexpected provenance language {language!r}")
        if language in by_language:
            failures.append(f"duplicate provenance for language {language!r}")
        else:
            by_language[language] = provenance
        failures.extend(_provenance_entry_failures(provenance, identity, tool))
    failures.extend(
        f"no provenance document for expected language {language!r}"
        for language in expected_languages
        if language not in by_language
    )
    return failures


def load_provenances(directory: Path) -> list[Provenance]:
    """Read every provenance JSON document below ``directory``."""
    if not directory.is_dir():
        msg = f"provenance directory does not exist: {directory}"
        raise AlertQueryError(msg)
    files = sorted(path for path in directory.rglob("*") if path.is_file())
    if not files:
        msg = f"provenance directory is empty: {directory}"
        raise AlertQueryError(msg)
    non_json = [path for path in files if path.suffix != ".json"]
    if non_json:
        msg = "provenance artifacts contain unexpected files: " + ", ".join(
            str(path) for path in non_json
        )
        raise AlertQueryError(msg)
    provenances: list[Provenance] = []
    for path in files:
        try:
            text = path.read_text(encoding="utf-8")
        except OSError as error:
            msg = f"could not read provenance document {path}: {error}"
            raise AlertQueryError(msg) from error
        relative = path.relative_to(directory)
        parent = relative.parent
        artifact_dir = "" if parent == Path() else parent.as_posix()
        provenances.append(
            replace(
                parse_provenance(text, f"provenance {path.name}"),
                artifact_dir=artifact_dir,
            )
        )
    return provenances


def record_provenance(
    request: ProvenanceRequest,
    fetchers: Fetchers = DEFAULT_FETCHERS,
) -> int:
    """Validate one analyze job's upload and record its exact identity."""
    try:
        status = parse_sarif_status(fetchers.sarif(request.repo, request.sarif_id))
        analyses = parse_analyses(fetchers.analyses(request.repo, request.sarif_id))
    except AlertQueryError as error:
        print(f"codeql-provenance: {error}", file=sys.stderr)  # noqa: T201 - CLI output
        return 1
    failures = sarif_status_failures(status, request.sarif_id)
    failures.extend(analysis_evidence_failures(analyses, request.expectation()))
    if failures:
        print("\n".join(failures), file=sys.stderr)  # noqa: T201 - CLI output
        return 1
    provenance = Provenance(
        schema=PROVENANCE_SCHEMA,
        language=request.language,
        analysis_key=EXPECTED_ANALYSIS_KEY,
        category=expected_category(request.language),
        sarif_id=request.sarif_id,
        run_id=request.identity.run_id,
        run_attempt=request.identity.run_attempt,
        ref=request.identity.ref,
        sha=request.identity.sha,
        workflow=EXPECTED_WORKFLOW,
        tool=request.tool,
        tool_version=CODEQL_CLI_VERSION,
    )
    request.path.parent.mkdir(parents=True, exist_ok=True)
    request.path.write_text(
        json.dumps(provenance.as_json(), indent=2) + "\n",
        encoding="utf-8",
    )
    print(  # noqa: T201 - CLI output
        f"codeql-provenance: recorded {request.language} SARIF "
        f"{request.sarif_id} for run {request.identity.run_id} attempt "
        f"{request.identity.run_attempt}"
    )
    return 0


def run_gate(
    spec: GateSpec,
    fetchers: Fetchers = DEFAULT_FETCHERS,
) -> int:
    """Require exact SARIF provenance, then reject every open alert at the ref."""
    try:
        provenances = load_provenances(spec.provenance_dir)
    except AlertQueryError as error:
        print(f"codeql-alerts: {error}", file=sys.stderr)  # noqa: T201 - CLI output
        return 1
    failures = provenance_failures(
        provenances,
        spec.identity,
        tool=spec.tool,
        expected_languages=spec.expected_categories,
    )
    if failures:
        print("\n".join(failures), file=sys.stderr)  # noqa: T201 - CLI output
        return 1
    by_language = {provenance.language: provenance for provenance in provenances}
    for language in spec.expected_categories:
        provenance = by_language[language]
        try:
            status = parse_sarif_status(fetchers.sarif(spec.repo, provenance.sarif_id))
            analyses = parse_analyses(fetchers.analyses(spec.repo, provenance.sarif_id))
        except AlertQueryError as error:
            failures.append(f"{language}: {error}")
            continue
        evidence = sarif_status_failures(status, provenance.sarif_id)
        evidence.extend(
            analysis_evidence_failures(
                analyses,
                AnalysisExpectation(
                    language=language,
                    sarif_id=provenance.sarif_id,
                    ref=spec.identity.ref,
                    sha=spec.identity.sha,
                    tool=spec.tool,
                ),
            )
        )
        failures.extend(f"{language}: {failure}" for failure in evidence)
    if failures:
        print("\n".join(failures), file=sys.stderr)  # noqa: T201 - CLI output
        return 1
    try:
        alerts = parse_alerts(fetchers.alerts(spec.repo, spec.identity.ref))
    except AlertQueryError as error:
        print(f"codeql-alerts: {error}", file=sys.stderr)  # noqa: T201 - CLI output
        return 1
    matches = open_alerts(alerts, tool=spec.tool)
    exact = [alert for alert in matches if alert.commit_sha == spec.identity.sha]
    for alert in matches:
        print(alert.report(), file=sys.stderr)  # noqa: T201 - CLI output
    if matches:
        print(  # noqa: T201 - CLI output
            f"codeql-alerts: {len(matches)} open {spec.tool} alert(s) at "
            f"{spec.identity.ref} ({len(exact)} with a latest instance at "
            f"{spec.identity.sha})",
            file=sys.stderr,
        )
        return 1
    print(  # noqa: T201 - CLI output
        f"codeql-alerts: no open {spec.tool} alerts at {spec.identity.ref} "
        f"for commit {spec.identity.sha}"
    )
    return 0


def run_evidence_failures(evidence: RunEvidence, identity: RunIdentity) -> list[str]:
    """Validate one workflow run attempt against the release identity."""
    failures: list[str] = []
    if evidence.id != identity.run_id:
        failures.append(f"workflow run id is {evidence.id}, expected {identity.run_id}")
    if evidence.attempt != identity.run_attempt:
        failures.append(
            f"workflow attempt is {evidence.attempt}, expected {identity.run_attempt}"
        )
    expected_branch = _branch_name(identity.ref)
    if not expected_branch:
        failures.append(
            f"workflow run ref {identity.ref!r} is not a branch ref; the release "
            "gate requires refs/heads/<branch>"
        )
    elif evidence.head_branch != expected_branch:
        failures.append(
            f"workflow run branch is {evidence.head_branch!r}, expected "
            f"{expected_branch!r} for ref {identity.ref!r}"
        )
    if evidence.sha != identity.sha:
        failures.append(
            f"workflow run commit is {evidence.sha}, expected {identity.sha}"
        )
    if evidence.event != "push":
        failures.append(f"workflow run event is {evidence.event!r}, expected 'push'")
    if evidence.status != "completed":
        failures.append(
            f"workflow run status is {evidence.status!r}, expected 'completed'"
        )
    if evidence.conclusion != "success":
        failures.append(
            f"workflow run conclusion is {evidence.conclusion!r}, expected 'success'"
        )
    if evidence.workflow_path != EXPECTED_WORKFLOW:
        failures.append(
            f"workflow run path is {evidence.workflow_path!r}, expected "
            f"{EXPECTED_WORKFLOW!r}"
        )
    return failures


def job_evidence_failures(
    jobs: list[JobEvidence],
    expected_languages: tuple[str, ...] = EXPECTED_CATEGORIES,
) -> list[str]:
    """Require exactly one completed successful analyze job per language."""
    failures: list[str] = []
    expected_names = {f"Analyze {language}" for language in expected_languages}
    unexpected = sorted(
        {
            job.name
            for job in jobs
            if job.name.startswith("Analyze ") and job.name not in expected_names
        }
    )
    if unexpected:
        failures.append(
            "recorded run attempt has unexpected analyze jobs: "
            + ", ".join(repr(name) for name in unexpected)
        )
    for language in expected_languages:
        expected_name = f"Analyze {language}"
        matching = [job for job in jobs if job.name == expected_name]
        if not matching:
            failures.append(f"recorded run attempt has no {expected_name!r} job")
            continue
        if len(matching) != 1:
            failures.append(
                f"recorded run attempt has {len(matching)} {expected_name!r} jobs, "
                "expected exactly one"
            )
            continue
        job = matching[0]
        if job.status != "completed":
            failures.append(
                f"{expected_name!r} job status is {job.status!r}, expected 'completed'"
            )
        if job.conclusion != "success":
            failures.append(
                f"{expected_name!r} job conclusion is {job.conclusion!r}, "
                "expected 'success'"
            )
    return failures


def release_attempt_failures(
    analyses: list[Analysis],
    provenances: list[Provenance],
    identity: RunIdentity,
    *,
    window: tuple[str, str],
    expected_languages: tuple[str, ...] = EXPECTED_CATEGORIES,
) -> list[str]:
    """Reject attempt-window analyses whose SARIF id is not the recorded one.

    A same-ref, same-commit, same-category analysis created inside the
    attempt's completion window is only acceptable when it references the
    exact SARIF upload recorded by that attempt's analyze job.  A substitute
    with a different or missing SARIF id is rejected even when it is the only
    analysis for its category in that window.
    """
    started_at, completed_at = window
    failures: list[str] = []
    attributable = [
        analysis
        for analysis in analyses
        if analysis.ref == identity.ref
        and analysis.commit_sha == identity.sha
        and started_at <= analysis.created_at <= completed_at
    ]
    expected = {expected_category(language) for language in expected_languages}
    unexpected = sorted({analysis.category for analysis in attributable} - expected)
    if unexpected:
        failures.append(
            "recorded run attempt produced unexpected CodeQL analysis "
            f"categories: {', '.join(unexpected)}"
        )
    by_language: dict[str, Provenance] = {}
    for entry in provenances:
        by_language.setdefault(entry.language, entry)
    for language in expected_languages:
        document = by_language.get(language)
        if document is None:
            continue
        category = expected_category(language)
        recorded = document.sarif_id
        for analysis in attributable:
            if analysis.category != category or analysis.sarif_id == recorded:
                continue
            if analysis.sarif_id:
                failures.append(
                    f"{language}: run attempt analysis references SARIF upload "
                    f"{analysis.sarif_id!r}, not the recorded upload {recorded!r}"
                )
            else:
                failures.append(
                    f"{language}: run attempt analysis has no SARIF upload id, "
                    f"expected the recorded upload {recorded!r}"
                )
    return failures


def release_provenance_failures(
    provenances: list[Provenance],
    identity: RunIdentity,
    *,
    tool: str,
    expected_languages: tuple[str, ...],
) -> list[str]:
    """Validate the attempt's provenance set and name missing artifacts."""
    failures = provenance_failures(
        provenances,
        identity,
        tool=tool,
        expected_languages=expected_languages,
    )
    for document in provenances:
        expected_dir = (
            f"{PROVENANCE_ARTIFACT_PREFIX}-{identity.run_attempt}-{document.language}"
        )
        if document.artifact_dir != expected_dir:
            failures.append(
                f"provenance for {document.language!r} is in artifact "
                f"directory {document.artifact_dir!r}, expected "
                f"{expected_dir!r}"
            )
    present = {document.language for document in provenances}
    failures.extend(
        f"run {identity.run_id} attempt {identity.run_attempt}: no provenance "
        f"artifact {PROVENANCE_ARTIFACT_PREFIX}-{identity.run_attempt}-{language} "
        f"for expected language {language!r}"
        for language in expected_languages
        if language not in present
    )
    return failures


def release_sarif_failures(
    provenances: list[Provenance],
    spec: ReleaseSpec,
    *,
    window: tuple[str, str],
    fetchers: ReleaseFetchers,
) -> list[str]:
    """Re-query every recorded upload and require its exact analysis."""
    identity = spec.identity
    by_language: dict[str, Provenance] = {}
    for entry in provenances:
        by_language.setdefault(entry.language, entry)
    failures: list[str] = []
    for language in spec.expected_categories:
        document = by_language.get(language)
        if document is None:
            continue
        sarif_id = document.sarif_id
        try:
            status = parse_sarif_status(fetchers.sarif(spec.repo, sarif_id))
            sarif_analyses = parse_analyses(
                fetchers.sarif_analyses(spec.repo, sarif_id)
            )
        except AlertQueryError as error:
            failures.append(f"{language}: {error}")
            continue
        evidence_failures = sarif_status_failures(status, sarif_id)
        evidence_failures.extend(
            analysis_evidence_failures(
                sarif_analyses,
                AnalysisExpectation(
                    language=language,
                    sarif_id=sarif_id,
                    ref=identity.ref,
                    sha=identity.sha,
                    tool=spec.tool,
                ),
            )
        )
        created = [
            analysis.created_at
            for analysis in sarif_analyses
            if analysis.sarif_id == sarif_id
        ]
        if len(created) == 1 and not window[0] <= created[0] <= window[1]:
            evidence_failures.append(
                f"analysis for the recorded SARIF upload {sarif_id!r} was "
                f"created at {created[0]}, outside the run attempt window "
                f"{window[0]}..{window[1]}"
            )
        failures.extend(f"{language}: {failure}" for failure in evidence_failures)
    return failures


def run_release(
    spec: ReleaseSpec,
    fetchers: ReleaseFetchers = DEFAULT_RELEASE_FETCHERS,
) -> int:
    """Verify the selected attempt's provenance, analyses, and open alerts."""
    identity = spec.identity
    try:
        provenances = load_provenances(spec.provenance_dir)
    except AlertQueryError as error:
        print(  # noqa: T201 - CLI output
            f"codeql-alerts: run {identity.run_id} attempt "
            f"{identity.run_attempt} provenance artifacts "
            f"{spec.provenance_dir}: {error}",
            file=sys.stderr,
        )
        return 1
    failures = release_provenance_failures(
        provenances,
        identity,
        tool=spec.tool,
        expected_languages=spec.expected_categories,
    )
    try:
        evidence = parse_run_evidence(
            fetchers.run(spec.repo, identity.run_id, identity.run_attempt)
        )
    except AlertQueryError as error:
        print(  # noqa: T201 - CLI output
            f"codeql-alerts: run {identity.run_id} attempt "
            f"{identity.run_attempt}: {error}",
            file=sys.stderr,
        )
        return 1
    failures.extend(run_evidence_failures(evidence, identity))
    try:
        jobs = parse_jobs(
            fetchers.jobs(
                spec.repo,
                identity.run_id,
                identity.run_attempt,
            )
        )
    except AlertQueryError as error:
        failures.append(f"jobs: {error}")
    else:
        failures.extend(job_evidence_failures(jobs, spec.expected_categories))
    try:
        analyses = parse_analyses(fetchers.analyses(spec.repo, identity.ref))
    except AlertQueryError as error:
        failures.append(f"analyses: {error}")
        analyses = []
    window = (evidence.started_at, evidence.updated_at)
    failures.extend(
        release_attempt_failures(
            analyses,
            provenances,
            identity,
            window=window,
            expected_languages=spec.expected_categories,
        )
    )
    failures.extend(
        release_sarif_failures(
            provenances,
            spec,
            window=window,
            fetchers=fetchers,
        )
    )
    if failures:
        print("\n".join(failures), file=sys.stderr)  # noqa: T201 - CLI output
        return 1
    try:
        alerts = parse_alerts(fetchers.alerts(spec.repo, identity.ref))
    except AlertQueryError as error:
        print(f"codeql-alerts: {error}", file=sys.stderr)  # noqa: T201 - CLI output
        return 1
    matches = open_alerts(alerts, tool=spec.tool)
    for alert in matches:
        print(alert.report(), file=sys.stderr)  # noqa: T201 - CLI output
    if matches:
        print(  # noqa: T201 - CLI output
            f"codeql-alerts: {len(matches)} open {spec.tool} alert(s) at "
            f"{identity.ref}",
            file=sys.stderr,
        )
        return 1
    print(  # noqa: T201 - CLI output
        f"codeql-alerts: release gate verified run {identity.run_id} "
        f"attempt {identity.run_attempt} for {identity.ref} commit "
        f"{identity.sha}, its recorded SARIF provenance, one clean analysis "
        f"per language, and no open {spec.tool} alerts"
    )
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


def parse_execution_log(text: str) -> list[dict[str, Any]]:
    """Parse Bazel's concatenated JSON execution-log objects."""
    objects: list[dict[str, Any]] = []
    decoder = json.JSONDecoder()
    index = 0
    while index < len(text):
        while index < len(text) and text[index].isspace():
            index += 1
        if index >= len(text):
            break
        try:
            value, index = decoder.raw_decode(text, index)
        except json.JSONDecodeError as error:
            msg = f"malformed Bazel execution log: {error}"
            raise AlertQueryError(msg) from error
        if not isinstance(value, dict):
            msg = "Bazel execution log contains a non-object entry"
            raise AlertQueryError(msg)
        objects.append(value)
    if not objects:
        msg = "Bazel execution log is empty"
        raise AlertQueryError(msg)
    return objects


def _first_party_paths(
    paths: set[str],
    execution_root: Path | None = None,
    repo_root: Path = ROOT,
) -> set[str]:
    """Return repository-relative first-party paths from one path set.

    Bazel compiles ``hdrs`` through ``bazel-out/.../_virtual_includes``
    symlinks.  The compiler depfile records those symlink paths, so resolve
    them back to the workspace source they are evidence for.  Only a symlink
    that stays inside ``repo_root`` is accepted; a generated or external file
    never becomes first-party coverage.
    """
    first_party: set[str] = set()
    for path in paths:
        if path.startswith(("external/", "/")):
            continue
        if path.startswith("bazel-out/"):
            if execution_root is None:
                continue
            try:
                resolved = (execution_root / path).resolve()
                relative = resolved.relative_to(repo_root.resolve())
            except (OSError, ValueError):
                continue
            if relative.parts:
                first_party.add(relative.as_posix())
            continue
        if "/" in path and not Path(path).name.startswith("._"):
            first_party.add(path)
    return first_party


def _depfile_paths(text: str) -> set[str]:
    """Return the dependency paths from one makefile-style depfile."""
    flattened = text.replace("\\\n", " ")
    _, _, dependencies = flattened.partition(":")
    return {word for word in dependencies.split() if word}


def execution_log_coverage(
    execution_log: Path,
    execution_root: Path,
    tracked: list[str],
    repo_root: Path = ROOT,
) -> tuple[set[str], list[str]]:
    """Return actual compiled sources and actively included headers.

    The log is produced by the same Bazel invocation CodeQL traced, so a
    ``CppCompile`` entry is an action the extractor saw.  A cached action did
    not run and cannot be evidence.  The compiler's depfile, not the declared
    Bazel inputs, proves which first-party headers were actually included.
    Bazel virtual-include symlinks in a depfile are resolved to the workspace
    source they point at.
    """
    try:
        text = execution_log.read_text(encoding="utf-8")
    except OSError as error:
        msg = f"cannot read Bazel execution log {execution_log}: {error}"
        raise AlertQueryError(msg) from error
    objects = parse_execution_log(text)
    source_suffixes = {".c", ".cc", ".cpp", ".cxx"}
    covered: set[str] = set()
    problems: list[str] = []
    actions = 0
    for entry in objects:
        if entry.get("mnemonic") != "CppCompile":
            continue
        actions += 1
        label = entry.get("targetLabel", "<unknown>")
        if entry.get("cacheHit"):
            problems.append(f"compile action was served from cache: {label}")
        if entry.get("exitCode") != 0:
            problems.append(
                f"compile action failed with {entry.get('exitCode')}: {label}"
            )
        inputs = {
            item["path"]
            for item in entry.get("inputs", [])
            if isinstance(item, dict) and isinstance(item.get("path"), str)
        }
        covered.update(
            path
            for path in _first_party_paths(inputs)
            if Path(path).suffix.lower() in source_suffixes
        )
        depfiles = [
            output
            for output in entry.get("listedOutputs", [])
            if isinstance(output, str) and output.endswith(".d")
        ]
        if not depfiles:
            problems.append(f"compile action has no depfile: {label}")
            continue
        for depfile in depfiles:
            path = execution_root / depfile
            try:
                dependencies = _depfile_paths(path.read_text(encoding="utf-8"))
            except OSError as error:
                problems.append(f"cannot read depfile {depfile}: {error}")
                continue
            covered.update(
                path
                for path in _first_party_paths(dependencies, execution_root, repo_root)
                if path in set(tracked)
            )
    if actions == 0:
        problems.append("execution log contains no CppCompile action")
    return covered, problems


def inventory_failures(
    tracked: list[str],
    covered: set[str],
    exclusions: dict[str, str],
) -> list[str]:
    """Return uncovered files, stale exclusions, and reasonless exclusions."""
    tracked_set = set(tracked)
    excluded = set(exclusions)
    required = tracked_set - excluded
    failures = [
        f"not covered by a CodeQL-built target or exclusion: {path}"
        for path in sorted(required - covered)
    ]
    for path, reason in sorted(exclusions.items()):
        if not reason.strip():
            failures.append(f"exclusion has no reason: {path}")
        if path not in tracked_set:
            failures.append(f"exclusion is not a tracked C/C++ file: {path}")
        elif path in covered:
            failures.append(f"exclusion is already covered by a build target: {path}")
    return failures


def run_inventory(
    bazel: str,
    execution_log: Path | None = None,
    execution_root: Path | None = None,
) -> int:
    """Check that every tracked first-party C/C++ file has extraction evidence.

    With ``--execution-log`` the coverage comes from the same build CodeQL
    traced: executed ``CppCompile`` actions and their depfiles.  Without it,
    the declared ``aquery`` inputs remain the local fallback; CI always passes
    the execution log.
    """
    if execution_log is not None and execution_root is None:
        print(  # noqa: T201 - CLI output
            "codeql-inventory: --execution-log requires --execution-root",
            file=sys.stderr,
        )
        return 1
    try:
        tracked = tracked_cpp_files()
        if execution_log is not None:
            covered, execution_failures = execution_log_coverage(
                execution_log, cast("Path", execution_root), tracked
            )
        else:
            covered = covered_source_paths(bazel)
            execution_failures = []
    except AlertQueryError as error:
        print(f"codeql-inventory: {error}", file=sys.stderr)  # noqa: T201 - CLI output
        return 1
    failures = execution_failures + inventory_failures(
        tracked,
        covered,
        INVENTORY_EXCLUSIONS,
    )
    if failures:
        print("\n".join(failures), file=sys.stderr)  # noqa: T201 - CLI output
        return 1
    compiled = len(set(tracked) & covered)
    mode = "executed compile actions" if execution_log else "declared compile actions"
    print(  # noqa: T201 - CLI output
        f"codeql-inventory: {compiled} tracked C/C++ file(s) in {mode} "
        f"({len(INVENTORY_EXCLUSIONS)} reasoned exclusions)"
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

_SELFTEST_REF = "refs/heads/main"
_SELFTEST_SHA = "a" * 40
_SELFTEST_OTHER_SHA = "b" * 40
_SELFTEST_RUN_ID = 4242
_SELFTEST_RUN_ATTEMPT = 3
_SELFTEST_CREATED = "2026-01-01T00:00:00Z"
_SELFTEST_IDENTITY = RunIdentity(
    run_id=_SELFTEST_RUN_ID,
    run_attempt=_SELFTEST_RUN_ATTEMPT,
    ref=_SELFTEST_REF,
    sha=_SELFTEST_SHA,
)


def _sarif_id(language: str) -> str:
    """Return the self-test SARIF upload id for one language."""
    return f"sarif-{language}"


# Literal analysis categories produced by the pinned analyze action's uploaded
# SARIF fixture for the workflow's explicit ``category: /language:<lang>``.
# These are copied from the SARIF run's automation identity, not derived from
# EXPECTED_ANALYSIS_KEY; the self-test below requires the checker's independent
# expectation to agree with them for every language.
_SELFTEST_ACTION_SARIF_CATEGORIES = {
    "c-cpp": "/language:c-cpp",
    "csharp": "/language:csharp",
    "python": "/language:python",
    "actions": "/language:actions",
}


@dataclass(frozen=True)
class AnalysisFixture:
    """Optional field overrides for one synthetic analysis record."""

    error: str = ""
    results: int = 0
    rules: int = 10
    sha: str = _SELFTEST_SHA
    ref: str = _SELFTEST_REF
    analysis_key: str = EXPECTED_ANALYSIS_KEY
    category: str | None = None
    sarif: str | None = None
    tool: str = DEFAULT_TOOL
    tool_version: str = CODEQL_CLI_VERSION
    id: int = 1
    created_at: str = _SELFTEST_CREATED


@dataclass(frozen=True)
class ProvenanceFixture:
    """Optional field overrides for one synthetic provenance document."""

    schema: int = PROVENANCE_SCHEMA
    analysis_key: str = EXPECTED_ANALYSIS_KEY
    category: str | None = None
    sarif: str | None = None
    run_id: int = _SELFTEST_RUN_ID
    run_attempt: int = _SELFTEST_RUN_ATTEMPT
    ref: str = _SELFTEST_REF
    sha: str = _SELFTEST_SHA
    workflow: str = EXPECTED_WORKFLOW
    tool: str = DEFAULT_TOOL
    tool_version: str = CODEQL_CLI_VERSION


def _job_fixture(
    language: str,
    *,
    name: str | None = None,
    status: str = "completed",
    conclusion: str = "success",
) -> dict[str, Any]:
    """Return one synthetic analyze job for the self-test attempt."""
    return {
        "name": name if name is not None else f"Analyze {language}",
        "status": status,
        "conclusion": conclusion,
    }


def _analysis_fixture(
    language: str,
    fixture: AnalysisFixture | None = None,
) -> dict[str, Any]:
    """Return one analysis API object for the self-test target commit."""
    values = fixture or AnalysisFixture()
    return {
        "id": values.id,
        "category": (
            values.category
            if values.category is not None
            else _SELFTEST_ACTION_SARIF_CATEGORIES.get(
                language, f"{EXPECTED_CATEGORY_PREFIX}{language}"
            )
        ),
        "ref": values.ref,
        "commit_sha": values.sha,
        "analysis_key": values.analysis_key,
        "results_count": values.results,
        "rules_count": values.rules,
        "sarif_id": (values.sarif if values.sarif is not None else _sarif_id(language)),
        "created_at": values.created_at,
        "tool": {"name": values.tool, "version": values.tool_version},
        "error": values.error,
    }


def _provenance_fixture(
    language: str,
    fixture: ProvenanceFixture | None = None,
) -> dict[str, Any]:
    """Return one provenance document for the self-test run."""
    values = fixture or ProvenanceFixture()
    return {
        "schema": values.schema,
        "language": language,
        "analysis_key": values.analysis_key,
        "category": (
            values.category
            if values.category is not None
            else _SELFTEST_ACTION_SARIF_CATEGORIES.get(
                language, f"{EXPECTED_CATEGORY_PREFIX}{language}"
            )
        ),
        "sarif_id": (values.sarif if values.sarif is not None else _sarif_id(language)),
        "run_id": values.run_id,
        "run_attempt": values.run_attempt,
        "ref": values.ref,
        "sha": values.sha,
        "workflow": values.workflow,
        "tool": values.tool,
        "tool_version": values.tool_version,
    }


def _provenance(
    language: str,
    fixture: ProvenanceFixture | None = None,
) -> Provenance:
    """Parse one provenance fixture into a dataclass."""
    raw = _provenance_fixture(language, fixture)
    return parse_provenance(json.dumps(raw), f"{language} provenance")


def _provenance_documents() -> list[Provenance]:
    """Return one clean provenance document per expected language."""
    return [_provenance(language) for language in EXPECTED_CATEGORIES]


def _write_provenances(directory: Path, documents: list[Provenance]) -> None:
    """Write provenance documents into their attempt- and language-named artifacts."""
    directory.mkdir(parents=True, exist_ok=True)
    for index, document in enumerate(documents):
        artifact_dir = document.artifact_dir or (
            f"{PROVENANCE_ARTIFACT_PREFIX}-{document.run_attempt}-{document.language}"
        )
        target = directory / artifact_dir
        target.mkdir(parents=True, exist_ok=True)
        (target / f"{index}-{document.language}.json").write_text(
            json.dumps(document.as_json()), encoding="utf-8"
        )


def _missing_field(mapping: dict[str, Any], key: str) -> str:
    """Return a one-analysis page without ``key``."""
    raw = dict(mapping)
    del raw[key]
    return json.dumps([raw])


_SELFTEST_COMPLETE_SARIF = json.dumps(
    {"processing_status": "complete", "analyses_url": "u", "errors": []}
)
_SELFTEST_MALFORMED_ANALYSES = {
    "analysis without a category": _missing_field(
        _analysis_fixture("csharp"), "category"
    ),
    "analysis without a ref": _missing_field(_analysis_fixture("csharp"), "ref"),
    "analysis without a result count": _missing_field(
        _analysis_fixture("csharp"), "results_count"
    ),
    "analysis without a creation time": _missing_field(
        _analysis_fixture("csharp"), "created_at"
    ),
    "analysis with a non-string error": json.dumps(
        [{**_analysis_fixture("csharp"), "error": 7}]
    ),
    "analysis without an error field": _missing_field(
        _analysis_fixture("csharp"), "error"
    ),
    "analysis with a null error": json.dumps(
        [{**_analysis_fixture("csharp"), "error": None}]
    ),
}
_SELFTEST_MALFORMED_PROVENANCE = {
    "empty provenance": "",
    "non-object provenance": "[]",
    "zero schema": json.dumps({**_provenance_fixture("csharp"), "schema": 0}),
    "zero run id": json.dumps({**_provenance_fixture("csharp"), "run_id": 0}),
    "string run attempt": json.dumps(
        {**_provenance_fixture("csharp"), "run_attempt": "3"}
    ),
    "missing workflow": json.dumps(
        {k: v for k, v in _provenance_fixture("csharp").items() if k != "workflow"}
    ),
    "missing tool": json.dumps(
        {k: v for k, v in _provenance_fixture("csharp").items() if k != "tool"}
    ),
    "empty CLI version": json.dumps(
        {**_provenance_fixture("csharp"), "tool_version": ""}
    ),
    "empty SARIF id": json.dumps({**_provenance_fixture("csharp"), "sarif_id": ""}),
}
_SELFTEST_CLEAN_ANALYSIS = json.dumps([_analysis_fixture("csharp")])
_SELFTEST_OTHER_ANALYSIS_SHA = "b" * 40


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


def _expect_provenance_failure(
    failures: list[str],
    label: str,
    documents: list[Provenance],
    needle: str,
) -> None:
    """Append a self-test failure unless the provenance set is rejected."""
    gaps = provenance_failures(documents, _SELFTEST_IDENTITY)
    if not gaps or not any(needle in gap for gap in gaps):
        failures.append(f"{label}: expected a {needle!r} failure, got {gaps}")


def _expect_analysis_failure(
    failures: list[str],
    label: str,
    analyses: list[dict[str, Any]],
    needle: str,
    *,
    sarif_id: str | None = None,
) -> None:
    """Append a self-test failure unless the analysis set is rejected."""
    parsed = [parse_analysis(raw) for raw in analyses]
    gaps = analysis_evidence_failures(
        parsed,
        AnalysisExpectation(
            language="csharp",
            sarif_id=sarif_id if sarif_id is not None else _sarif_id("csharp"),
            ref=_SELFTEST_REF,
            sha=_SELFTEST_SHA,
            tool=DEFAULT_TOOL,
        ),
    )
    if not gaps or not any(needle in gap for gap in gaps):
        failures.append(f"{label}: expected a {needle!r} failure, got {gaps}")


def _check(
    failures: list[str],
    condition: bool,  # noqa: FBT001 - internal self-test helper
    message: str,
) -> None:
    """Append ``message`` unless ``condition`` holds."""
    if not condition:
        failures.append(message)


def _expect_alert_query_error(
    failures: list[str], label: str, action: Callable[[], object]
) -> None:
    """Append a self-test failure unless ``action`` fails closed."""
    try:
        action()
    except AlertQueryError:
        return
    failures.append(f"{label}: expected AlertQueryError")


def _expect_system_exit(
    failures: list[str], label: str, action: Callable[[], object]
) -> None:
    """Append a self-test failure unless ``action`` exits through the parser."""
    try:
        action()
    except SystemExit:
        return
    failures.append(f"{label}: expected SystemExit")


def _selftest_provenance(failures: list[str]) -> None:
    """Exercise the provenance document set and its rejection paths."""
    clean = _provenance_documents()
    if provenance_failures(clean, _SELFTEST_IDENTITY):
        failures.append("a clean provenance set was rejected")
    failures.extend(
        f"expected category for {language} is "
        f"{expected_category(language)!r}, but the action's SARIF records "
        f"{_SELFTEST_ACTION_SARIF_CATEGORIES[language]!r}"
        for language in EXPECTED_CATEGORIES
        if expected_category(language) != _SELFTEST_ACTION_SARIF_CATEGORIES[language]
    )
    _expect_provenance_failure(
        failures,
        "missing language",
        [document for document in clean if document.language != "csharp"],
        "no provenance document",
    )
    _expect_provenance_failure(
        failures,
        "duplicate language",
        [*clean, _provenance("csharp")],
        "duplicate provenance",
    )
    _expect_provenance_failure(
        failures,
        "extra language",
        [*clean, _provenance("go")],
        "unexpected provenance language",
    )
    replacements = {
        "wrong run id": (
            _provenance("csharp", ProvenanceFixture(run_id=_SELFTEST_RUN_ID + 1)),
            "from run",
        ),
        "wrong attempt": (
            _provenance(
                "csharp", ProvenanceFixture(run_attempt=_SELFTEST_RUN_ATTEMPT + 1)
            ),
            "from attempt",
        ),
        "wrong ref": (
            _provenance("csharp", ProvenanceFixture(ref="refs/heads/other")),
            "is for ref",
        ),
        "wrong commit": (
            _provenance("csharp", ProvenanceFixture(sha=_SELFTEST_OTHER_SHA)),
            "is for commit",
        ),
        "wrong key": (
            _provenance(
                "csharp",
                ProvenanceFixture(analysis_key=".github/workflows/other.yml:analyze"),
            ),
            "names analysis key",
        ),
        "wrong category": (
            _provenance("csharp", ProvenanceFixture(category="/language:python")),
            "names category",
        ),
        "wrong workflow": (
            _provenance(
                "csharp",
                ProvenanceFixture(workflow=".github/workflows/other.yml"),
            ),
            "names workflow",
        ),
        "wrong tool": (
            _provenance("csharp", ProvenanceFixture(tool="OtherTool")),
            "names tool",
        ),
        "CLI version drift": (
            _provenance("csharp", ProvenanceFixture(tool_version="2.27.3")),
            "records CodeQL CLI",
        ),
    }
    for label, (replacement, needle) in replacements.items():
        _expect_provenance_failure(
            failures,
            label,
            [
                replacement if document.language == "csharp" else document
                for document in clean
            ],
            needle,
        )
    for label, text in _SELFTEST_MALFORMED_PROVENANCE.items():
        try:
            parse_provenance(text, label)
        except AlertQueryError:
            continue
        failures.append(f"{label} did not fail closed")


def _selftest_analysis_evidence(failures: list[str]) -> None:
    """Exercise analysis identity, clean evidence, and count rejection."""
    for language in EXPECTED_CATEGORIES:
        parsed = parse_analysis(_analysis_fixture(language))
        if analysis_evidence_failures(
            [parsed],
            AnalysisExpectation(
                language=language,
                sarif_id=_sarif_id(language),
                ref=_SELFTEST_REF,
                sha=_SELFTEST_SHA,
                tool=DEFAULT_TOOL,
            ),
        ):
            failures.append(f"clean {language} analysis evidence was rejected")
    analysis_cases = {
        "wrong analysis category": (
            _analysis_fixture("csharp", AnalysisFixture(category="/language:python")),
            "analysis category",
        ),
        "wrong analysis key": (
            _analysis_fixture(
                "csharp",
                AnalysisFixture(analysis_key=".github/workflows/other.yml:analyze"),
            ),
            "analysis key",
        ),
        "wrong analysis ref": (
            _analysis_fixture("csharp", AnalysisFixture(ref="refs/heads/other")),
            "analysis ref",
        ),
        "wrong analysis commit": (
            _analysis_fixture("csharp", AnalysisFixture(sha=_SELFTEST_OTHER_SHA)),
            "analysis commit",
        ),
        "wrong analysis tool": (
            _analysis_fixture("csharp", AnalysisFixture(tool="OtherTool")),
            "analysis tool",
        ),
        "CLI version drift": (
            _analysis_fixture("csharp", AnalysisFixture(tool_version="2.27.3")),
            "used CLI 2.27.3",
        ),
        "nonzero result count": (
            _analysis_fixture("csharp", AnalysisFixture(results=2)),
            "reports 2 result",
        ),
        "empty rule inventory": (
            _analysis_fixture("csharp", AnalysisFixture(rules=0)),
            "reports no rules",
        ),
        "analysis error": (
            _analysis_fixture("csharp", AnalysisFixture(error="analysis failed")),
            "analysis failed",
        ),
        "whitespace analysis error": (
            _analysis_fixture("csharp", AnalysisFixture(error=" ")),
            "analysis failed",
        ),
        "wrong SARIF identity": (
            _analysis_fixture("csharp", AnalysisFixture(sarif="other-sarif")),
            "no CodeQL analysis record",
        ),
    }
    for label, (analysis, needle) in analysis_cases.items():
        _expect_analysis_failure(failures, label, [analysis], needle)
    _expect_analysis_failure(
        failures, "missing analysis", [], "no CodeQL analysis record"
    )
    _expect_analysis_failure(
        failures,
        "duplicate analysis",
        [_analysis_fixture("csharp"), _analysis_fixture("csharp")],
        "expected exactly one",
    )


def _selftest_sarif_status(failures: list[str]) -> None:
    """Exercise SARIF processing status and its malformed inputs."""
    complete = parse_sarif_status(_SELFTEST_COMPLETE_SARIF)
    if sarif_status_failures(complete, _sarif_id("csharp")):
        failures.append("a complete SARIF upload was rejected")
    for label, text, needle in (
        (
            "pending SARIF",
            json.dumps({"processing_status": "pending", "errors": []}),
            "status is 'pending'",
        ),
        (
            "failed SARIF",
            json.dumps({"processing_status": "failed", "errors": []}),
            "status is 'failed'",
        ),
        (
            "SARIF errors",
            json.dumps(
                {"processing_status": "complete", "errors": [{"message": "bad"}]}
            ),
            "reports errors",
        ),
    ):
        gaps = sarif_status_failures(parse_sarif_status(text), _sarif_id("csharp"))
        if not any(needle in gap for gap in gaps):
            failures.append(f"{label}: expected {needle!r}, got {gaps}")

    # GitHub omits `errors` when a SARIF upload has none.  A missing or null
    # field is the empty list; a present non-list value is malformed.
    accepted_statuses: dict[str, dict[str, object]] = {
        "missing errors": {"processing_status": "complete"},
        "null errors": {"processing_status": "complete", "errors": None},
        "empty errors": {"processing_status": "complete", "errors": []},
    }
    for label, sarif_status in accepted_statuses.items():
        gaps = sarif_status_failures(
            parse_sarif_status(json.dumps(sarif_status)), _sarif_id("csharp")
        )
        if gaps:
            failures.append(f"{label}: expected a complete upload, got {gaps}")
    for label, bad_status in {
        "string errors": {"processing_status": "complete", "errors": "bad"},
        "object errors": {"processing_status": "complete", "errors": {}},
    }.items():
        try:
            parse_sarif_status(json.dumps(bad_status))
        except AlertQueryError:
            continue
        failures.append(f"{label} did not fail closed")


def _selftest_record_provenance(failures: list[str]) -> None:
    """Exercise valid and rejected provenance recording."""

    def recording_analyses(_repo: str, sarif_id_value: str) -> str:
        """Return the clean analysis for the language in the SARIF id."""
        language = sarif_id_value.removeprefix("sarif-")
        return json.dumps([_analysis_fixture(language)])

    def record_complete_status(_repo: str, _sarif_id_value: str) -> str:
        """Return a complete upload for the recording test."""
        return _SELFTEST_COMPLETE_SARIF

    with tempfile.TemporaryDirectory(prefix="codeql-record-") as temp:
        record_path = Path(temp) / "nested" / "provenance.json"
        with (
            contextlib.redirect_stdout(io.StringIO()),
            contextlib.redirect_stderr(io.StringIO()),
        ):
            status = record_provenance(
                ProvenanceRequest(
                    path=record_path,
                    language="csharp",
                    sarif_id=_sarif_id("csharp"),
                    repo="owner/repo",
                    identity=_SELFTEST_IDENTITY,
                    tool=DEFAULT_TOOL,
                ),
                Fetchers(
                    sarif=record_complete_status,
                    analyses=recording_analyses,
                ),
            )
        if status != 0 or not record_path.is_file():
            failures.append("valid SARIF provenance was not recorded")
        else:
            recorded = parse_provenance(
                record_path.read_text(encoding="utf-8"), "recorded provenance"
            )
            if (
                recorded.language != "csharp"
                or recorded.sarif_id != _sarif_id("csharp")
                or recorded.run_attempt != _SELFTEST_RUN_ATTEMPT
                or recorded.tool != DEFAULT_TOOL
                or recorded.tool_version != CODEQL_CLI_VERSION
            ):
                failures.append(f"recorded provenance has wrong fields: {recorded}")

    def pending_record_status(_repo: str, _sarif_id_value: str) -> str:
        """Return a pending upload for the recording test."""
        return json.dumps({"processing_status": "pending", "errors": []})

    with tempfile.TemporaryDirectory(prefix="codeql-record-") as temp:
        rejected_path = Path(temp) / "provenance.json"
        with (
            contextlib.redirect_stdout(io.StringIO()),
            contextlib.redirect_stderr(io.StringIO()),
        ):
            status = record_provenance(
                ProvenanceRequest(
                    path=rejected_path,
                    language="csharp",
                    sarif_id=_sarif_id("csharp"),
                    repo="owner/repo",
                    identity=_SELFTEST_IDENTITY,
                    tool=DEFAULT_TOOL,
                ),
                Fetchers(
                    sarif=pending_record_status,
                    analyses=recording_analyses,
                ),
            )
        if status != 1 or rejected_path.exists():
            failures.append("pending SARIF upload was recorded as provenance")


def _clean_fetchers() -> Fetchers:
    """Return API readers that accept every clean fixture."""

    def clean_status(_repo: str, _sarif_id_value: str) -> str:
        """Return a complete upload status."""
        return _SELFTEST_COMPLETE_SARIF

    def clean_analyses(_repo: str, sarif_id_value: str) -> str:
        """Return the analysis for the language encoded in the SARIF id."""
        language = sarif_id_value.removeprefix("sarif-")
        return json.dumps([_analysis_fixture(language)])

    def clean_alerts(_repo: str, _ref: str) -> str:
        """Return a dismissed alert."""
        return _SELFTEST_CLEAN_ALERTS

    return Fetchers(
        sarif=clean_status,
        analyses=clean_analyses,
        alerts=clean_alerts,
    )


def _run_gate_case(
    failures: list[str],
    label: str,
    documents: list[Provenance],
    expected_status: int,
    fetchers: Fetchers,
) -> None:
    """Run one gate scenario against a temporary provenance directory."""
    with tempfile.TemporaryDirectory(prefix="codeql-selftest-") as temp:
        directory = Path(temp)
        _write_provenances(directory, documents)
        with (
            contextlib.redirect_stdout(io.StringIO()),
            contextlib.redirect_stderr(io.StringIO()),
        ):
            status = run_gate(
                GateSpec(
                    repo="owner/repo",
                    identity=_SELFTEST_IDENTITY,
                    tool=DEFAULT_TOOL,
                    provenance_dir=directory,
                ),
                fetchers,
            )
    if status != expected_status:
        failures.append(f"{label}: expected gate exit {expected_status}, got {status}")


def _selftest_gate_rejections(
    failures: list[str],
    clean: list[Provenance],
    clean_fetchers: Fetchers,
) -> None:
    """Exercise every gate rejection path against clean provenance."""

    def pending_status(_repo: str, sarif_id_value: str) -> str:
        """Return pending for c-cpp and complete otherwise."""
        if sarif_id_value == _sarif_id("c-cpp"):
            return json.dumps({"processing_status": "pending", "errors": []})
        return _SELFTEST_COMPLETE_SARIF

    def bad_analyses(_repo: str, sarif_id_value: str) -> str:
        """Return an empty rule inventory for csharp and clean data otherwise."""
        language = sarif_id_value.removeprefix("sarif-")
        rules = 0 if language == "csharp" else 10
        return json.dumps([_analysis_fixture(language, AnalysisFixture(rules=rules))])

    def failing_status(_repo: str, _sarif_id_value: str) -> str:
        """Raise a simulated SARIF status API failure."""
        msg = "simulated SARIF status API failure"
        raise AlertQueryError(msg)

    def failing_analyses(_repo: str, _sarif_id_value: str) -> str:
        """Raise a simulated analyses API failure."""
        msg = "simulated analyses API failure"
        raise AlertQueryError(msg)

    def failing_alerts(_repo: str, _ref: str) -> str:
        """Raise a simulated alerts API failure."""
        msg = "simulated alerts API failure"
        raise AlertQueryError(msg)

    def matching_alerts(_repo: str, _ref: str) -> str:
        """Return an open alert at the gated commit."""
        return _SELFTEST_MATCHING_ALERTS

    def displaced_alerts(_repo: str, _ref: str) -> str:
        """Return an open alert whose latest instance moved to another commit."""
        return _SELFTEST_DISPLACED_ALERTS

    _run_gate_case(
        failures, "missing provenance at gate", clean[:-1], 1, clean_fetchers
    )
    _run_gate_case(
        failures,
        "duplicate provenance at gate",
        [*clean, _provenance("csharp")],
        1,
        clean_fetchers,
    )
    _run_gate_case(
        failures,
        "pending SARIF at gate",
        clean,
        1,
        replace(clean_fetchers, sarif=pending_status),
    )
    _run_gate_case(
        failures,
        "bad analysis at gate",
        clean,
        1,
        replace(clean_fetchers, analyses=bad_analyses),
    )
    _run_gate_case(
        failures,
        "SARIF API failure",
        clean,
        1,
        replace(clean_fetchers, sarif=failing_status),
    )
    _run_gate_case(
        failures,
        "analyses API failure",
        clean,
        1,
        replace(clean_fetchers, analyses=failing_analyses),
    )
    _run_gate_case(
        failures,
        "alerts API failure",
        clean,
        1,
        replace(clean_fetchers, alerts=failing_alerts),
    )
    _run_gate_case(
        failures,
        "matching alert",
        clean,
        1,
        replace(clean_fetchers, alerts=matching_alerts),
    )
    _run_gate_case(
        failures,
        "displaced alert",
        clean,
        1,
        replace(clean_fetchers, alerts=displaced_alerts),
    )
    _run_gate_case(failures, "dismissed alert", clean, 0, clean_fetchers)


def _selftest_gate(failures: list[str]) -> None:
    """Exercise the provenance gate's clean and rejection paths."""
    clean = _provenance_documents()
    clean_fetchers = _clean_fetchers()
    _run_gate_case(failures, "clean gate", clean, 0, clean_fetchers)
    _selftest_gate_rejections(failures, clean, clean_fetchers)


def _evidence_selftest(failures: list[str]) -> None:
    """Exercise provenance, SARIF status, analysis identity, and API failures."""
    _selftest_provenance(failures)
    _selftest_analysis_evidence(failures)
    _selftest_sarif_status(failures)
    _selftest_record_provenance(failures)
    _selftest_gate(failures)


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
    covered = {
        "bindings/c/src/mpmc.c",
        "tests/consumer/main.c",
        "bindings/c/tests/test_lse_gate.c",
    }
    exclusions = {"verification/cbmc/queue_init.c": "CBMC proof harness"}
    if inventory_failures(tracked, covered, exclusions):
        failures.append("clean inventory reported a gap")
    missing_lse = inventory_failures(
        tracked,
        covered - {"bindings/c/tests/test_lse_gate.c"},
        exclusions,
    )
    if not any("test_lse_gate.c" in failure for failure in missing_lse):
        failures.append("missing test_lse_gate.c compile action was accepted")
    missing = inventory_failures(
        [*tracked, "bindings/c/src/uncovered.c"],
        covered,
        exclusions,
    )
    if not any("uncovered.c" in failure for failure in missing):
        failures.append("uncovered source was not reported")
    stale = inventory_failures(
        tracked,
        covered | {"verification/cbmc/queue_init.c"},
        exclusions,
    )
    if not any("already covered" in failure for failure in stale):
        failures.append("stale exclusion was not reported")
    unknown = inventory_failures(
        tracked,
        covered,
        {"verification/cbmc/missing.c": "reason"},
    )
    if not any("not a tracked" in failure for failure in unknown):
        failures.append("untracked exclusion was not reported")
    unreasoned = inventory_failures(
        tracked,
        covered,
        {"verification/cbmc/queue_init.c": " "},
    )
    if not any("no reason" in failure for failure in unreasoned):
        failures.append("reasonless exclusion was not reported")
    _execution_log_selftest(failures)


def _execution_log_selftest(failures: list[str]) -> None:
    """Exercise executed-action, depfile, virtual-include, and cache checks."""
    with tempfile.TemporaryDirectory(prefix="codeql-execution-selftest-") as tmp:
        root = Path(tmp)
        included = root / "src/include/mpmc.h"
        included.parent.mkdir(parents=True)
        included.write_text("/* header */\n", encoding="utf-8")
        virtual = root / "bazel-out/bin/_virtual_includes/pkg/mpmc.h"
        virtual.parent.mkdir(parents=True)
        virtual.symlink_to(included)
        depfile = root / "bazel-out/x.d"
        depfile.parent.mkdir(parents=True, exist_ok=True)
        depfile.write_text(
            "x.o: bindings/c/src/mpmc.c bindings/c/include/mpmc.h "
            "bazel-out/bin/_virtual_includes/pkg/mpmc.h\n",
            encoding="utf-8",
        )
        lse_depfile = root / "bazel-out/lse.d"
        lse_depfile.write_text(
            "lse.o: bindings/c/tests/test_lse_gate.c\n", encoding="utf-8"
        )
        entry = {
            "mnemonic": "CppCompile",
            "targetLabel": "//bindings/c:mpmc",
            "exitCode": 0,
            "cacheHit": False,
            "inputs": [
                {"path": "bindings/c/src/mpmc.c"},
                {"path": "external/sdk/header.h"},
            ],
            "listedOutputs": ["bazel-out/x.d", "bazel-out/x.o"],
        }
        lse_entry = {
            "mnemonic": "CppCompile",
            "targetLabel": "//bindings/c/tests:lse_gate",
            "exitCode": 0,
            "cacheHit": False,
            "inputs": [{"path": "bindings/c/tests/test_lse_gate.c"}],
            "listedOutputs": ["bazel-out/lse.d", "bazel-out/lse.o"],
        }
        log = root / "execution.json"
        log.write_text(
            json.dumps(entry) + "\n" + json.dumps(lse_entry), encoding="utf-8"
        )
        actual_tracked = [
            "bindings/c/src/mpmc.c",
            "bindings/c/include/mpmc.h",
            "src/include/mpmc.h",
            "bindings/c/tests/test_lse_gate.c",
        ]
        covered_actual, actual_problems = execution_log_coverage(
            log, root, actual_tracked, repo_root=root
        )
        if actual_problems or covered_actual != set(actual_tracked):
            failures.append(
                "execution-log coverage did not use depfile inclusions or "
                "virtual-include sources: "
                f"{sorted(covered_actual)} {actual_problems}"
            )
        log.write_text(json.dumps(entry), encoding="utf-8")
        covered_without_lse, without_lse_problems = execution_log_coverage(
            log, root, actual_tracked, repo_root=root
        )
        if without_lse_problems:
            failures.append(
                "removing the lse_gate compile action produced parsing failures: "
                f"{without_lse_problems}"
            )
        if not any(
            "test_lse_gate.c" in failure
            for failure in inventory_failures(actual_tracked, covered_without_lse, {})
        ):
            failures.append(
                "removing the lse_gate compile action was accepted as coverage"
            )
        cached = dict(entry, cacheHit=True)
        log.write_text(json.dumps(cached), encoding="utf-8")
        _, cached_problems = execution_log_coverage(log, root, actual_tracked)
        if not any("cache" in problem for problem in cached_problems):
            failures.append("cached compile action was accepted as execution evidence")
        failed = dict(entry, exitCode=1)
        log.write_text(json.dumps(failed), encoding="utf-8")
        _, failed_problems = execution_log_coverage(log, root, actual_tracked)
        if not any("failed" in problem for problem in failed_problems):
            failures.append("failed compile action was accepted as execution evidence")
        log.write_text("{not json", encoding="utf-8")
        try:
            parse_execution_log(log.read_text(encoding="utf-8"))
        except AlertQueryError:
            pass
        else:
            failures.append("malformed execution log was accepted")


@dataclass(frozen=True)
class ReleaseScenario:
    """One release-gate fixture and the error text it must produce."""

    label: str = ""
    expected_text: str = ""
    evidence: dict[str, Any] | None = None
    jobs: list[dict[str, Any]] | None = None
    analyses: list[dict[str, Any]] | None = None
    provenances: list[Provenance] | None = None
    alerts: str = "[]"
    provenance_missing: bool = False
    sarif_status: str | None = None
    api_failure: str = ""


@dataclass(frozen=True)
class ReleaseHarness:
    """Synthetic release evidence and the API readers that serve it."""

    run_evidence: dict[str, Any]
    clean_analyses: list[dict[str, Any]]
    clean_jobs: list[dict[str, Any]]
    clean_provenances: list[Provenance]

    def run(self, scenario: ReleaseScenario | None = None) -> tuple[int, str]:
        """Run the release gate with one scenario's synthetic responses."""
        case = scenario or ReleaseScenario()
        documents, fetchers = self.responses(case)
        with tempfile.TemporaryDirectory(prefix="codeql-release-") as temp:
            directory = Path(temp) / "provenance"
            if not case.provenance_missing:
                _write_provenances(directory, documents)
            stderr = io.StringIO()
            with (
                contextlib.redirect_stdout(io.StringIO()),
                contextlib.redirect_stderr(stderr),
            ):
                status = run_release(
                    ReleaseSpec(
                        repo="owner/repo",
                        identity=_SELFTEST_IDENTITY,
                        tool=DEFAULT_TOOL,
                        provenance_dir=directory,
                    ),
                    fetchers,
                )
        return status, stderr.getvalue()

    def responses(
        self, case: ReleaseScenario
    ) -> tuple[list[Provenance], ReleaseFetchers]:
        """Return the scenario's provenance documents and API readers."""
        documents = (
            self.clean_provenances if case.provenances is None else case.provenances
        )
        ref_analyses = self.clean_analyses if case.analyses is None else case.analyses
        status_text = (
            _SELFTEST_COMPLETE_SARIF if case.sarif_status is None else case.sarif_status
        )
        run_text = json.dumps(case.evidence or self.run_evidence)
        jobs = self.clean_jobs if case.jobs is None else case.jobs
        job_text = json.dumps({"total_count": len(jobs), "jobs": jobs})
        analysis_text = json.dumps(ref_analyses)

        def run_reader(_repo: str, _id: int, _attempt: int) -> str:
            """Return the selected run attempt fixture."""
            return run_text

        def jobs_reader(_repo: str, _id: int, _attempt: int) -> str:
            """Return the selected run attempt's job set."""
            return job_text

        def analyses_reader(_repo: str, _ref: str) -> str:
            """Return the ref-scoped analyses used for substitute detection."""
            return analysis_text

        def sarif_reader(_repo: str, _sarif_id: str) -> str:
            """Return the recorded upload's processing status."""
            return status_text

        def sarif_analyses_reader(_repo: str, sarif_id_value: str) -> str:
            """Return the analyses attributed to the queried SARIF upload."""
            return json.dumps(
                [
                    fixture
                    for fixture in ref_analyses
                    if fixture["sarif_id"] == sarif_id_value
                ]
            )

        def alerts_reader(_repo: str, _ref: str) -> str:
            """Return the alert fixture."""
            return case.alerts

        def failing(name: str) -> Callable[..., str]:
            """Return a reader that raises one simulated API failure."""

            def call(*_args: object) -> str:
                msg = f"simulated {name} API failure"
                raise AlertQueryError(msg)

            return call

        readers: dict[str, Callable[..., str]] = {
            "run": run_reader,
            "jobs": jobs_reader,
            "analyses": analyses_reader,
            "sarif": sarif_reader,
            "sarif_analyses": sarif_analyses_reader,
            "alerts": alerts_reader,
        }
        if case.api_failure:
            readers[case.api_failure] = failing(case.api_failure)
        fetchers = ReleaseFetchers(
            run=readers["run"],
            jobs=readers["jobs"],
            analyses=readers["analyses"],
            sarif=readers["sarif"],
            sarif_analyses=readers["sarif_analyses"],
            alerts=readers["alerts"],
        )
        return documents, fetchers


def _release_harness() -> ReleaseHarness:
    """Return the clean attempt fixture and its concurrency neighbours."""
    return ReleaseHarness(
        run_evidence={
            "id": _SELFTEST_RUN_ID,
            "run_attempt": _SELFTEST_RUN_ATTEMPT,
            "head_branch": "main",
            "head_sha": _SELFTEST_SHA,
            "event": "push",
            "status": "completed",
            "conclusion": "success",
            "path": EXPECTED_WORKFLOW,
            "run_started_at": _SELFTEST_CREATED,
            "updated_at": "2026-01-01T00:20:00Z",
        },
        clean_analyses=[
            _analysis_fixture(language) for language in EXPECTED_CATEGORIES
        ],
        clean_jobs=[_job_fixture(language) for language in EXPECTED_CATEGORIES],
        clean_provenances=_provenance_documents(),
    )


def _expect_release_rejected(
    failures: list[str],
    harness: ReleaseHarness,
    scenario: ReleaseScenario,
) -> None:
    """Require one release-gate scenario to fail with the expected text."""
    status, error = harness.run(scenario)
    if status == 0:
        failures.append(f"release gate accepted {scenario.label}")
    elif scenario.expected_text not in error:
        failures.append(
            f"release gate rejected {scenario.label} without "
            f"{scenario.expected_text!r}: {error}"
        )


def _release_analysis_rejections(failures: list[str], harness: ReleaseHarness) -> None:
    """Exercise analysis identity, substitution, and window rejections."""
    clean_analyses = harness.clean_analyses

    def expect(scenario: ReleaseScenario) -> None:
        """Require one analysis scenario to be rejected."""
        _expect_release_rejected(failures, harness, scenario)

    expect(
        ReleaseScenario(
            "a duplicate analysis for one recorded SARIF upload",
            "expected exactly one",
            analyses=[
                *clean_analyses,
                _analysis_fixture("csharp", AnalysisFixture(id=2)),
            ],
        )
    )
    expect(
        ReleaseScenario(
            "a different SARIF id inside the attempt window",
            "not the recorded upload",
            analyses=[
                *clean_analyses,
                _analysis_fixture(
                    "csharp", AnalysisFixture(id=8, sarif="sarif-csharp-substitute")
                ),
            ],
        )
    )
    expect(
        ReleaseScenario(
            "a missing SARIF id inside the attempt window",
            "has no SARIF upload id",
            analyses=[
                *clean_analyses,
                _analysis_fixture("csharp", AnalysisFixture(id=8, sarif="")),
            ],
        )
    )
    expect(
        ReleaseScenario(
            "an analysis predating the run attempt",
            "outside the run attempt window",
            analyses=[
                _analysis_fixture(
                    "csharp", AnalysisFixture(created_at="2025-12-31T00:00:00Z")
                )
                if fixture["category"] == "/language:csharp"
                else fixture
                for fixture in clean_analyses
            ],
        )
    )
    expect(
        ReleaseScenario(
            "an unexpected analysis category",
            "unexpected CodeQL analysis",
            analyses=[
                *clean_analyses,
                _analysis_fixture(
                    "csharp",
                    AnalysisFixture(category="/language:ruby", sarif="sarif-ruby"),
                ),
            ],
        )
    )
    expect(
        ReleaseScenario(
            "a missing language analysis",
            "no CodeQL analysis record",
            analyses=[
                fixture
                for fixture in clean_analyses
                if fixture["category"] != "/language:csharp"
            ],
        )
    )
    expect(
        ReleaseScenario(
            "a later same-commit analysis outside the attempt",
            "outside the run attempt window",
            analyses=[
                *[
                    fixture
                    for fixture in clean_analyses
                    if fixture["category"] != "/language:csharp"
                ],
                _analysis_fixture(
                    "csharp",
                    AnalysisFixture(id=11, created_at="2026-01-01T00:30:00Z"),
                ),
            ],
        )
    )
    expect(
        ReleaseScenario(
            "a wrong category",
            "analysis category",
            analyses=[
                {
                    **fixture,
                    "category": (
                        "/language:python"
                        if fixture["category"] == "/language:c-cpp"
                        else fixture["category"]
                    ),
                }
                for fixture in clean_analyses
            ],
        )
    )
    expect(
        ReleaseScenario(
            "a wrong analysis ref",
            "analysis ref",
            analyses=[
                {
                    **fixture,
                    "ref": (
                        "refs/heads/dev"
                        if fixture["category"] == "/language:python"
                        else fixture["ref"]
                    ),
                }
                for fixture in clean_analyses
            ],
        )
    )
    expect(
        ReleaseScenario(
            "an unclean analysis",
            "analysis failed",
            analyses=[
                _analysis_fixture(
                    "csharp",
                    AnalysisFixture(
                        id=9,
                        created_at="2026-01-01T00:10:00Z",
                        error="failed",
                    ),
                )
                if fixture["category"] == "/language:csharp"
                else fixture
                for fixture in clean_analyses
            ],
        )
    )
    expect(
        ReleaseScenario(
            "an analysis error",
            "analysis failed",
            analyses=[
                {
                    **fixture,
                    "error": "database finalization failed"
                    if fixture["category"] == "/language:python"
                    else fixture["error"],
                }
                for fixture in clean_analyses
            ],
        )
    )


def _release_run_rejections(failures: list[str], harness: ReleaseHarness) -> None:
    """Exercise run-attempt and analyze-job rejections."""
    run_evidence = harness.run_evidence
    clean_jobs = harness.clean_jobs

    def expect(scenario: ReleaseScenario) -> None:
        """Require one run or job scenario to be rejected."""
        _expect_release_rejected(failures, harness, scenario)

    expect(
        ReleaseScenario(
            "a wrong run branch",
            "workflow run branch",
            evidence={**run_evidence, "head_branch": "dev"},
        )
    )
    expect(
        ReleaseScenario(
            "a missing run branch",
            "workflow run attempt.head_branch",
            evidence={
                key: value
                for key, value in run_evidence.items()
                if key != "head_branch"
            },
        )
    )
    expect(
        ReleaseScenario(
            "a wrong run commit",
            "workflow run commit",
            evidence={**run_evidence, "head_sha": _SELFTEST_OTHER_SHA},
        )
    )
    expect(
        ReleaseScenario(
            "a wrong run attempt",
            "workflow attempt",
            evidence={**run_evidence, "run_attempt": _SELFTEST_RUN_ATTEMPT + 1},
        )
    )
    expect(
        ReleaseScenario(
            "a failed run",
            "conclusion",
            evidence={**run_evidence, "conclusion": "failure"},
        )
    )
    expect(
        ReleaseScenario(
            "a missing analyze job",
            "has no 'Analyze csharp' job",
            jobs=[job for job in clean_jobs if job["name"] != "Analyze csharp"],
        )
    )
    expect(
        ReleaseScenario(
            "a failed analyze job",
            "job conclusion is 'failure'",
            jobs=[
                _job_fixture("csharp", conclusion="failure")
                if job["name"] == "Analyze csharp"
                else job
                for job in clean_jobs
            ],
        )
    )
    expect(
        ReleaseScenario(
            "a duplicate analyze job",
            "expected exactly one",
            jobs=[*clean_jobs, _job_fixture("csharp")],
        )
    )
    expect(
        ReleaseScenario(
            "an unexpected analyze job",
            "unexpected analyze jobs: 'Analyze ruby'",
            jobs=[*clean_jobs, _job_fixture("ruby")],
        )
    )


def _release_provenance_rejections(
    failures: list[str], harness: ReleaseHarness
) -> None:
    """Exercise provenance document set and identity rejections."""
    clean_provenances = harness.clean_provenances

    def expect(scenario: ReleaseScenario) -> None:
        """Require one provenance scenario to be rejected."""
        _expect_release_rejected(failures, harness, scenario)

    def without_language(language: str) -> list[Provenance]:
        """Return the clean provenance set without one language."""
        return [
            provenance
            for provenance in clean_provenances
            if provenance.language != language
        ]

    def replaced(language: str, fixture: ProvenanceFixture) -> list[Provenance]:
        """Return the clean provenance set with one language replaced."""
        return [
            _provenance(language, fixture)
            if provenance.language == language
            else provenance
            for provenance in clean_provenances
        ]

    expect(
        ReleaseScenario(
            "a missing provenance document",
            f"{PROVENANCE_ARTIFACT_PREFIX}-{_SELFTEST_RUN_ATTEMPT}-csharp",
            provenances=without_language("csharp"),
        )
    )
    expect(
        ReleaseScenario(
            "a duplicate provenance document",
            "duplicate provenance",
            provenances=[*clean_provenances, _provenance("csharp")],
        )
    )
    expect(
        ReleaseScenario(
            "an extra provenance document",
            "unexpected provenance language",
            provenances=[*clean_provenances, _provenance("go")],
        )
    )
    swapped_dirs = {
        provenance.language: (
            f"{PROVENANCE_ARTIFACT_PREFIX}-{_SELFTEST_RUN_ATTEMPT}-"
            f"{'csharp' if provenance.language == 'c-cpp' else 'c-cpp'}"
        )
        for provenance in clean_provenances
    }
    expect(
        ReleaseScenario(
            "a swapped c-cpp and csharp payload",
            "artifact directory",
            provenances=[
                (
                    replace(
                        provenance,
                        artifact_dir=swapped_dirs[provenance.language],
                    )
                    if provenance.language in {"c-cpp", "csharp"}
                    else provenance
                )
                for provenance in clean_provenances
            ],
        )
    )
    for label, fixture, needle in (
        (
            "a provenance from another run",
            ProvenanceFixture(run_id=_SELFTEST_RUN_ID + 1),
            "from run",
        ),
        (
            "a provenance from another attempt",
            ProvenanceFixture(run_attempt=_SELFTEST_RUN_ATTEMPT + 1),
            "from attempt",
        ),
        (
            "a provenance naming another tool",
            ProvenanceFixture(tool="OtherTool"),
            "names tool",
        ),
        (
            "a provenance with CLI drift",
            ProvenanceFixture(tool_version="2.27.3"),
            "records CodeQL CLI",
        ),
    ):
        expect(ReleaseScenario(label, needle, provenances=replaced("csharp", fixture)))
    expect(
        ReleaseScenario(
            "missing provenance artifacts",
            "provenance directory does not exist",
            provenance_missing=True,
        )
    )


def _release_api_rejections(failures: list[str], harness: ReleaseHarness) -> None:
    """Exercise SARIF status, API failure, and open-alert rejections."""
    _expect_release_rejected(
        failures,
        harness,
        ReleaseScenario(
            "a pending SARIF upload",
            "status is 'pending'",
            sarif_status=json.dumps({"processing_status": "pending", "errors": []}),
        ),
    )
    for api in ("run", "jobs", "analyses", "sarif", "sarif_analyses", "alerts"):
        _expect_release_rejected(
            failures,
            harness,
            ReleaseScenario(
                f"a {api} API failure",
                f"simulated {api} API failure",
                api_failure=api,
            ),
        )
    _expect_release_rejected(
        failures,
        harness,
        ReleaseScenario(
            "open alerts",
            "open CodeQL alert",
            alerts=_SELFTEST_PAGES,
        ),
    )


def _release_selftest(failures: list[str]) -> None:
    """Exercise the provenance-bound release gate and its rejection paths."""
    harness = _release_harness()
    if harness.run()[0] != 0:
        failures.append("release gate rejected a clean attempt provenance set")

    # An older rerun analysis at the same commit predates this attempt and is
    # not attributable to it; it is ignored rather than selected.  Its SARIF
    # upload is not the one this attempt recorded.
    for label, extra in {
        "a superseded failed analysis": _analysis_fixture(
            "csharp",
            AnalysisFixture(
                id=7,
                sarif="sarif-csharp-superseded",
                created_at="2025-12-31T00:00:00Z",
                error="superseded failure",
            ),
        ),
        "a newer analysis at another commit": _analysis_fixture(
            "csharp",
            AnalysisFixture(
                id=9,
                sarif="sarif-csharp-later",
                sha=_SELFTEST_OTHER_SHA,
                created_at="2026-02-01T00:00:00Z",
                error="other commit failure",
            ),
        ),
    }.items():
        status, error = harness.run(
            ReleaseScenario(analyses=[*harness.clean_analyses, extra])
        )
        if status != 0:
            failures.append(f"release gate rejected {label}: {error}")

    _release_analysis_rejections(failures, harness)
    _release_run_rejections(failures, harness)
    _release_provenance_rejections(failures, harness)
    _release_api_rejections(failures, harness)


def _parsing_selftest(failures: list[str]) -> None:
    """Exercise optional field helpers and fail-closed job parsing."""
    _check(
        failures,
        _optional_string({}, "value", "probe") == "",
        "optional string did not default to empty",
    )
    _expect_alert_query_error(
        failures,
        "non-string optional field",
        lambda: _optional_string({"value": 1}, "value", "probe"),
    )
    _check(
        failures,
        _optional_integer({}, "value", "probe") == 0,
        "optional integer did not default to zero",
    )
    _expect_alert_query_error(
        failures,
        "non-integer optional field",
        lambda: _optional_integer({"value": "1"}, "value", "probe"),
    )
    _expect_alert_query_error(
        failures,
        "boolean optional field",
        lambda: _optional_integer({"value": True}, "value", "probe"),
    )
    _expect_alert_query_error(
        failures,
        "malformed single object",
        lambda: parse_single_object("{bad", "probe"),
    )
    jobs_text = (
        ' \n{"jobs": [{"name": "Analyze csharp", "status": "completed",'
        ' "conclusion": "success"}]}'
    )
    jobs = parse_jobs(jobs_text)
    _check(
        failures,
        len(jobs) == 1 and jobs[0].name == "Analyze csharp",
        f"job parsing returned {jobs}",
    )
    _expect_alert_query_error(
        failures, "malformed job page", lambda: parse_jobs("{bad")
    )
    _expect_alert_query_error(
        failures, "job page without jobs", lambda: parse_jobs("{}")
    )
    _expect_alert_query_error(
        failures, "empty job response", lambda: parse_jobs(" \n ")
    )
    _check(
        failures,
        _branch_name("refs/tags/v1") == "",
        "a non-branch ref produced a branch name",
    )
    _check(
        failures,
        _selftest_error("[]") is None,
        "an accepted alert page was reported as malformed",
    )


def _gh_selftest(failures: list[str]) -> None:
    """Exercise gh process failures, success, and every fetch wrapper."""
    success = mock.Mock(returncode=0, stdout="payload")
    with mock.patch.object(subprocess, "run", return_value=success):
        _check(failures, _run_gh(["gh"]) == "payload", "gh success output was lost")
    with mock.patch.object(subprocess, "run", side_effect=OSError("probe")):
        _expect_alert_query_error(failures, "gh OSError", lambda: _run_gh(["gh"]))
    with mock.patch.object(
        subprocess, "run", side_effect=subprocess.TimeoutExpired("gh", 1)
    ):
        _expect_alert_query_error(failures, "gh timeout", lambda: _run_gh(["gh"]))
    failed = mock.Mock(returncode=2, stdout="", stderr=" boom\n")
    with mock.patch.object(subprocess, "run", return_value=failed):
        _expect_alert_query_error(failures, "gh nonzero exit", lambda: _run_gh(["gh"]))

    module = sys.modules[__name__]
    expected_wrappers = 6
    with mock.patch.object(module, "_run_gh", return_value="payload") as runner:
        _check(
            failures,
            fetch_alert_json("owner/repo", _SELFTEST_REF) == "payload",
            "alert fetch wrapper lost its payload",
        )
        _check(
            failures,
            fetch_sarif_json("owner/repo", _sarif_id("csharp")) == "payload",
            "SARIF fetch wrapper lost its payload",
        )
        _check(
            failures,
            fetch_sarif_analysis_json("owner/repo", _sarif_id("csharp")) == "payload",
            "SARIF analysis fetch wrapper lost its payload",
        )
        _check(
            failures,
            fetch_run_attempt_json("owner/repo", _SELFTEST_RUN_ID, 1) == "payload",
            "run fetch wrapper lost its payload",
        )
        _check(
            failures,
            fetch_run_jobs_json("owner/repo", _SELFTEST_RUN_ID, 1) == "payload",
            "jobs fetch wrapper lost its payload",
        )
        _check(
            failures,
            fetch_ref_analyses_json("owner/repo", _SELFTEST_REF) == "payload",
            "ref analyses fetch wrapper lost its payload",
        )
        _check(
            failures,
            runner.call_count == expected_wrappers,
            "a fetch wrapper did not call the gh runner",
        )


def _provenance_loading_selftest(failures: list[str]) -> None:
    """Exercise missing, empty, malformed, and unreadable provenance dirs."""
    with tempfile.TemporaryDirectory(prefix="codeql-load-selftest-") as temp:
        directory = Path(temp)
        _expect_alert_query_error(
            failures,
            "missing provenance directory",
            lambda: load_provenances(directory / "missing"),
        )
        _expect_alert_query_error(
            failures, "empty provenance directory", lambda: load_provenances(directory)
        )
        stray = directory / "stray.txt"
        stray.write_text("not provenance\n", encoding="utf-8")
        _expect_alert_query_error(
            failures,
            "non-JSON provenance artifact",
            lambda: load_provenances(directory),
        )
        stray.unlink()
        nested = directory / "nested"
        nested.mkdir()
        (nested / "csharp.json").write_text(
            json.dumps(_provenance_fixture("csharp")), encoding="utf-8"
        )
        loaded = load_provenances(directory)
        _check(
            failures,
            len(loaded) == 1 and loaded[0].artifact_dir == "nested",
            f"nested provenance loading returned {loaded}",
        )
        with mock.patch.object(Path, "read_text", side_effect=OSError("probe")):
            _expect_alert_query_error(
                failures,
                "unreadable provenance document",
                lambda: load_provenances(directory),
            )


def _gate_extra_selftest(failures: list[str]) -> None:
    """Exercise gate load failures and the gate-case mismatch report."""
    with tempfile.TemporaryDirectory(prefix="codeql-gate-selftest-") as temp:
        missing = Path(temp) / "missing"
        status = run_gate(
            GateSpec(
                repo="owner/repo",
                identity=_SELFTEST_IDENTITY,
                tool=DEFAULT_TOOL,
                provenance_dir=missing,
            ),
            _clean_fetchers(),
        )
    _check(failures, status == 1, "gate accepted a missing provenance directory")
    scratch: list[str] = []
    _run_gate_case(
        scratch, "meta gate mismatch", _provenance_documents(), 1, _clean_fetchers()
    )
    _check(failures, bool(scratch), "gate case mismatch was not reported")

    def failing_sarif(_repo: str, _sarif_id_value: str) -> str:
        """Raise a simulated SARIF status API failure."""
        msg = "simulated SARIF status API failure"
        raise AlertQueryError(msg)

    with (
        tempfile.TemporaryDirectory(prefix="codeql-record-error-") as temp,
        contextlib.redirect_stdout(io.StringIO()),
        contextlib.redirect_stderr(io.StringIO()),
    ):
        status = record_provenance(
            ProvenanceRequest(
                path=Path(temp) / "provenance.json",
                language="csharp",
                sarif_id=_sarif_id("csharp"),
                repo="owner/repo",
                identity=_SELFTEST_IDENTITY,
                tool=DEFAULT_TOOL,
            ),
            replace(_clean_fetchers(), sarif=failing_sarif),
        )
    _check(
        failures,
        status == 1,
        "record provenance accepted a failing SARIF query",
    )


def _evidence_failure_selftest(failures: list[str]) -> None:
    """Exercise run identity and job status rejection fields."""
    base = RunEvidence(
        id=_SELFTEST_RUN_ID,
        attempt=_SELFTEST_RUN_ATTEMPT,
        head_branch="main",
        sha=_SELFTEST_SHA,
        event="push",
        status="completed",
        conclusion="success",
        workflow_path=EXPECTED_WORKFLOW,
        started_at=_SELFTEST_CREATED,
        updated_at="2026-01-01T00:20:00Z",
    )
    cases = (
        (
            "wrong run id",
            replace(base, id=_SELFTEST_RUN_ID + 1),
            _SELFTEST_IDENTITY,
            "workflow run id",
        ),
        (
            "non-branch identity",
            base,
            replace(_SELFTEST_IDENTITY, ref="refs/tags/v1"),
            "not a branch ref",
        ),
        (
            "wrong event",
            replace(base, event="pull_request"),
            _SELFTEST_IDENTITY,
            "event",
        ),
        (
            "wrong run status",
            replace(base, status="queued"),
            _SELFTEST_IDENTITY,
            "status is 'queued'",
        ),
        (
            "wrong workflow path",
            replace(base, workflow_path=".github/workflows/other.yml"),
            _SELFTEST_IDENTITY,
            "workflow run path",
        ),
    )
    for label, evidence, identity, needle in cases:
        gaps = run_evidence_failures(evidence, identity)
        _check(
            failures,
            any(needle in gap for gap in gaps),
            f"{label}: expected {needle!r}, got {gaps}",
        )
    clean_jobs = [
        JobEvidence(
            name=f"Analyze {language}", status="completed", conclusion="success"
        )
        for language in EXPECTED_CATEGORIES
    ]
    queued = [
        replace(job, status="queued") if job.name == "Analyze csharp" else job
        for job in clean_jobs
    ]
    gaps = job_evidence_failures(queued)
    _check(
        failures,
        any("status is 'queued'" in gap for gap in gaps),
        f"queued analyze job was accepted: {gaps}",
    )


def _inventory_unit_selftest(failures: list[str]) -> None:
    """Exercise tracked-file, Bazel, execution-log, and inventory helpers."""
    module = sys.modules[__name__]
    tracked = mock.Mock(returncode=0, stdout=b"a.c\0._sidecar.c\0")
    with mock.patch.object(subprocess, "run", return_value=tracked):
        _check(
            failures,
            tracked_cpp_files() == ["a.c"],
            "tracked C/C++ filtering did not drop AppleDouble files",
        )
    with mock.patch.object(subprocess, "run", side_effect=OSError("probe")):
        _expect_alert_query_error(failures, "git ls-files OSError", tracked_cpp_files)
    failed_git = mock.Mock(returncode=1, stdout=b"")
    with mock.patch.object(subprocess, "run", return_value=failed_git):
        _expect_alert_query_error(failures, "git ls-files failure", tracked_cpp_files)

    bazel = mock.Mock(returncode=0, stdout="query output")
    with mock.patch.object(subprocess, "run", return_value=bazel):
        _check(
            failures,
            _run_bazel("bazel", ["aquery"]) == "query output",
            "Bazel output was lost",
        )
    with mock.patch.object(subprocess, "run", side_effect=OSError("probe")):
        _expect_alert_query_error(
            failures, "Bazel OSError", lambda: _run_bazel("bazel", ["aquery"])
        )
    failed_bazel = mock.Mock(returncode=2, stderr="")
    with mock.patch.object(subprocess, "run", return_value=failed_bazel):
        _expect_alert_query_error(
            failures, "Bazel failure", lambda: _run_bazel("bazel", ["aquery"])
        )

    with mock.patch.object(module, "_run_bazel", return_value="  Inputs: [a.c]\n"):
        _check(
            failures,
            covered_source_paths("bazel") == {"a.c"},
            "compile inputs were not returned",
        )
    with mock.patch.object(module, "_run_bazel", return_value=""):
        _expect_alert_query_error(
            failures,
            "empty aquery",
            lambda: covered_source_paths("bazel"),
        )

    objects = parse_execution_log('{"mnemonic": "CppCompile"}   ')
    _check(
        failures,
        len(objects) == 1,
        "execution-log trailing whitespace was rejected",
    )
    _expect_alert_query_error(
        failures, "non-object execution log", lambda: parse_execution_log("[]")
    )
    _expect_alert_query_error(
        failures, "empty execution log", lambda: parse_execution_log(" \n ")
    )

    with tempfile.TemporaryDirectory(prefix="codeql-paths-selftest-") as temp:
        root = Path(temp)
        (root / "src").mkdir()
        (root / "src" / "a.h").write_text("", encoding="utf-8")
        _check(
            failures,
            _first_party_paths({"src/a.h"}, repo_root=root) == {"src/a.h"},
            "first-party source path was not returned",
        )
        _check(
            failures,
            _first_party_paths({"header.h"}, repo_root=root) == set(),
            "a bare header became a first-party source",
        )
        _check(
            failures,
            _first_party_paths({"bazel-out/x.h"}, None, root) == set(),
            "a virtual include without an execution root was accepted",
        )
        _check(
            failures,
            _first_party_paths({"bazel-out/../src/a.h"}, root, root) == {"src/a.h"},
            "a repository-internal virtual include was not resolved",
        )
        _check(
            failures,
            _first_party_paths({"bazel-out/.."}, root, root) == set(),
            "the repository root became a first-party source",
        )

    _execution_log_unit_selftest(failures)


def _execution_log_unit_selftest(failures: list[str]) -> None:
    """Exercise execution-log parsing, depfiles, and inventory exit paths."""
    module = sys.modules[__name__]
    with tempfile.TemporaryDirectory(prefix="codeql-execution-unit-") as temp:
        root = Path(temp)
        log = root / "execution.json"
        _expect_alert_query_error(
            failures,
            "missing execution log",
            lambda: execution_log_coverage(root / "missing.json", root, []),
        )
        log.write_text(json.dumps({"mnemonic": "Other"}), encoding="utf-8")
        covered, problems = execution_log_coverage(log, root, [])
        _check(
            failures,
            not covered and any("no CppCompile" in problem for problem in problems),
            f"non-compile execution log produced {covered} {problems}",
        )
        log.write_text(
            json.dumps(
                {
                    "mnemonic": "CppCompile",
                    "targetLabel": "//x",
                    "inputs": [],
                    "listedOutputs": [],
                }
            ),
            encoding="utf-8",
        )
        _, problems = execution_log_coverage(log, root, [])
        _check(
            failures,
            any("no depfile" in problem for problem in problems),
            f"depfile-less compile action produced {problems}",
        )
        log.write_text(
            json.dumps(
                {
                    "mnemonic": "CppCompile",
                    "targetLabel": "//x",
                    "inputs": [],
                    "listedOutputs": ["bazel-out/missing.d"],
                }
            ),
            encoding="utf-8",
        )
        _, problems = execution_log_coverage(log, root, [])
        _check(
            failures,
            any("cannot read depfile" in problem for problem in problems),
            f"unreadable depfile produced {problems}",
        )

    with (
        mock.patch.object(module, "tracked_cpp_files", return_value=[]),
        mock.patch.object(module, "inventory_failures", return_value=[]),
    ):
        with mock.patch.object(
            module, "execution_log_coverage", return_value=(set(), [])
        ):
            log_status = run_inventory("bazel", Path("log.json"), Path("root"))
        with mock.patch.object(module, "covered_source_paths", return_value=set()):
            aquery_status = run_inventory("bazel")
    _check(
        failures,
        log_status == 0 and aquery_status == 0,
        f"clean inventory exits were {log_status} and {aquery_status}",
    )
    _check(
        failures,
        run_inventory("bazel", Path("log.json")) == 1,
        "execution log without an execution root was accepted",
    )
    with mock.patch.object(
        module, "tracked_cpp_files", side_effect=AlertQueryError("probe")
    ):
        _check(
            failures,
            run_inventory("bazel") == 1,
            "inventory did not fail closed on a tracked-file error",
        )
    with (
        mock.patch.object(module, "tracked_cpp_files", return_value=["src/a.c"]),
        mock.patch.object(module, "covered_source_paths", return_value=set()),
        mock.patch.object(module, "inventory_failures", return_value=["forced"]),
    ):
        _check(
            failures,
            run_inventory("bazel") == 1,
            "inventory accepted an uncovered tracked source",
        )


def _selftest_failure_paths(failures: list[str]) -> None:
    """Exercise the self-test's own mismatch and error-reporting branches."""
    module = sys.modules[__name__]
    scratch: list[str] = []
    _expect_alert_query_error(scratch, "meta accepted", lambda: None)
    _check(
        failures,
        bool(scratch),
        "alert-query helper accepted a non-raising action",
    )
    scratch = []
    _expect_system_exit(scratch, "meta no exit", lambda: None)
    _check(
        failures,
        bool(scratch),
        "system-exit helper accepted a non-exiting action",
    )
    scratch = []
    _expect_provenance_failure(
        scratch, "meta provenance", _provenance_documents(), "needle"
    )
    _check(
        failures,
        bool(scratch),
        "provenance expectation helper accepted a clean set",
    )
    scratch = []
    _expect_analysis_failure(
        scratch, "meta analysis", [_analysis_fixture("csharp")], "needle"
    )
    _check(
        failures,
        bool(scratch),
        "analysis expectation helper accepted clean evidence",
    )

    wrong_provenance = _provenance("python")
    with (
        mock.patch.object(module, "provenance_failures", return_value=["bad"]),
        mock.patch.object(module, "parse_provenance", return_value=wrong_provenance),
    ):
        scratch = []
        _selftest_provenance(scratch)
    _check(
        failures,
        bool(scratch),
        "provenance self-test did not report forced mismatches",
    )

    with mock.patch.object(module, "analysis_evidence_failures", return_value=["bad"]):
        scratch = []
        _selftest_analysis_evidence(scratch)
    _check(
        failures,
        bool(scratch),
        "analysis self-test did not report forced mismatches",
    )

    complete = SarifStatus(processing_status="complete", errors=())
    with (
        mock.patch.object(module, "parse_sarif_status", return_value=complete),
        mock.patch.object(module, "sarif_status_failures", return_value=["bad"]),
    ):
        scratch = []
        _selftest_sarif_status(scratch)
    _check(
        failures,
        bool(scratch),
        "SARIF status self-test did not report forced mismatches",
    )

    with mock.patch.object(module, "record_provenance", return_value=1):
        scratch = []
        _selftest_record_provenance(scratch)
    _check(
        failures,
        bool(scratch),
        "record self-test did not report a failed recording",
    )

    def write_and_accept(request: ProvenanceRequest, _fetchers: Fetchers) -> int:
        """Write a placeholder provenance file and report success."""
        request.path.parent.mkdir(parents=True, exist_ok=True)
        request.path.write_text("{}", encoding="utf-8")
        return 0

    wrong_recorded = _provenance("python")
    with (
        mock.patch.object(module, "record_provenance", side_effect=write_and_accept),
        mock.patch.object(module, "parse_provenance", return_value=wrong_recorded),
    ):
        scratch = []
        _selftest_record_provenance(scratch)
    _check(
        failures,
        bool(scratch),
        "record self-test did not report wrong or pending provenance",
    )

    scratch = []
    _run_gate_case(
        scratch,
        "meta gate mismatch",
        _provenance_documents(),
        1,
        _clean_fetchers(),
    )
    _check(failures, bool(scratch), "gate mismatch was not reported")

    _forced_component_mismatches(failures)

    _nested_selftest_failure_paths(failures)


def _forced_component_mismatches(failures: list[str]) -> None:
    """Exercise forced inventory, execution-log, and release mismatches."""
    module = sys.modules[__name__]
    with (
        mock.patch.object(module, "parse_aquery_inputs", return_value=set()),
        mock.patch.object(
            module,
            "inventory_failures",
            side_effect=[["bad"], [], [], [], [], [], []],
        ),
    ):
        scratch: list[str] = []
        _inventory_selftest(scratch)
    _check(
        failures,
        bool(scratch),
        "inventory self-test did not report forced mismatches",
    )

    coverage_results: Iterator[tuple[set[str], list[str]]] = iter(
        [
            (set(), []),
            (set(), ["forced problem"]),
            (set(), []),
            (set(), []),
        ]
    )
    with (
        mock.patch.object(
            module,
            "execution_log_coverage",
            side_effect=lambda *_args, **_kwargs: next(coverage_results),
        ),
        mock.patch.object(module, "inventory_failures", return_value=[]),
        mock.patch.object(module, "parse_execution_log", return_value=[]),
    ):
        scratch = []
        _execution_log_selftest(scratch)
    _check(
        failures,
        bool(scratch),
        "execution-log self-test did not report forced problems",
    )

    harness = _release_harness()
    scratch = []
    _expect_release_rejected(
        scratch, harness, ReleaseScenario("accepted clean release", "needle")
    )
    _check(
        failures,
        bool(scratch),
        "release expectation helper accepted a clean attempt",
    )
    with mock.patch.object(ReleaseHarness, "run", return_value=(1, "nothing")):
        scratch = []
        _expect_release_rejected(
            scratch, harness, ReleaseScenario("missing text", "needle")
        )
    _check(
        failures,
        bool(scratch),
        "release expectation helper accepted a wrong failure text",
    )
    with mock.patch.object(ReleaseHarness, "run", return_value=(1, "x")):
        scratch = []
        _release_selftest(scratch)
    _check(
        failures,
        bool(scratch),
        "release self-test did not report forced mismatches",
    )


def _nested_selftest_failure_paths(failures: list[str]) -> None:
    """Exercise the outer self-test's own failure reporting."""
    module = sys.modules[__name__]
    with (
        mock.patch.object(module, "parse_alerts", side_effect=AlertQueryError("probe")),
        contextlib.redirect_stdout(io.StringIO()),
        contextlib.redirect_stderr(io.StringIO()),
    ):
        status = selftest()
    _check(
        failures,
        status == 1,
        "self-test accepted a malformed alert fixture",
    )
    with (
        mock.patch.object(module, "open_alerts", return_value=[]),
        mock.patch.object(module, "_selftest_error", return_value=None),
        mock.patch.object(module, "parse_analyses", return_value=[]),
        mock.patch.object(module, "_selftest_failure_paths", return_value=None),
        contextlib.redirect_stdout(io.StringIO()),
        contextlib.redirect_stderr(io.StringIO()),
    ):
        status = selftest()
    _check(
        failures,
        status == 1,
        "self-test hid its accumulated failures",
    )
    runpy.run_path(str(Path(__file__)), run_name="_check_codeql_alerts_selftest_import")


def _cli_selftest(failures: list[str]) -> None:
    """Exercise positive integers, target validation, dispatch, and main."""
    module = sys.modules[__name__]
    parser = build_parser()
    record_status = 7
    release_status = 8
    gate_status = 9
    main_status = 3

    for value in (None, 0, -1):

        def check_positive(probe: int | None = value) -> None:
            positive(parser, "--run-id", probe)

        _expect_system_exit(
            failures,
            f"positive({value!r})",
            check_positive,
        )
    positive_value = 7
    _check(
        failures,
        positive(parser, "--run-id", positive_value) == positive_value,
        "positive integer was not returned",
    )
    identity_run_id = 9
    identity_attempt = 2
    identity = run_identity(
        parser,
        argparse.Namespace(run_id=identity_run_id, run_attempt=identity_attempt),
        _SELFTEST_REF,
        _SELFTEST_SHA,
    )
    _check(
        failures,
        identity.run_id == identity_run_id and identity.run_attempt == identity_attempt,
        f"run identity was {identity}",
    )

    def namespace(**overrides: object) -> argparse.Namespace:
        """Return a complete target namespace with overrides."""
        values: dict[str, object] = {
            "record_provenance": None,
            "provenance_dir": None,
            "release": False,
            "repo": "owner/repo",
            "ref": _SELFTEST_REF,
            "sha": _SELFTEST_SHA,
            "tool": DEFAULT_TOOL,
            "language": "csharp",
            "sarif_id": "sarif",
            "run_id": 1,
            "run_attempt": 1,
        }
        values.update(overrides)
        return argparse.Namespace(**values)

    invalid = (
        (
            "record and provenance dir",
            namespace(record_provenance="p", provenance_dir="d"),
        ),
        ("release and record", namespace(release=True, record_provenance="p")),
        ("missing repo", namespace(repo=None)),
        ("missing ref", namespace(ref=None)),
        ("missing sha", namespace(sha=None)),
        ("repo without slash", namespace(repo="owner")),
        ("repo with empty part", namespace(repo="/name")),
        ("ref without prefix", namespace(ref="main")),
        ("ref with space", namespace(ref="refs/heads/a b")),
        ("bad commit id", namespace(sha="ABC")),
        ("empty tool", namespace(tool="")),
    )
    for label, arguments in invalid:

        def check_target(probe: argparse.Namespace = arguments) -> None:
            validated_target(parser, probe)

        _expect_system_exit(
            failures,
            label,
            check_target,
        )
    target = validated_target(parser, namespace())
    _check(
        failures,
        target
        == Target(
            repo="owner/repo",
            ref=_SELFTEST_REF,
            sha=_SELFTEST_SHA,
            tool=DEFAULT_TOOL,
        ),
        f"validated target was {target}",
    )

    def stop_parser() -> mock.Mock:
        """Return a parser stub whose error path exits the parser."""
        stub = mock.Mock()
        stub.error.side_effect = SystemExit(2)
        return stub

    _expect_system_exit(
        failures,
        "record without language",
        lambda: dispatch(
            stop_parser(),
            namespace(record_provenance="provenance.json", language=None),
            target,
        ),
    )
    _expect_system_exit(
        failures,
        "record without SARIF id",
        lambda: dispatch(
            stop_parser(),
            namespace(record_provenance="provenance.json", sarif_id=None),
            target,
        ),
    )
    with mock.patch.object(
        module, "record_provenance", return_value=record_status
    ) as record:
        status = dispatch(
            stop_parser(),
            namespace(record_provenance="provenance.json"),
            target,
        )
    _check(
        failures,
        status == record_status and record.call_count == 1,
        "record dispatch did not return the recorder's status",
    )
    _expect_system_exit(
        failures,
        "release without provenance dir",
        lambda: dispatch(
            stop_parser(), namespace(release=True, provenance_dir=None), target
        ),
    )
    with mock.patch.object(
        module, "run_release", return_value=release_status
    ) as release:
        status = dispatch(
            stop_parser(),
            namespace(release=True, provenance_dir="provenance"),
            target,
        )
    _check(
        failures,
        status == release_status and release.call_count == 1,
        "release dispatch did not return the release status",
    )
    with mock.patch.object(module, "run_gate", return_value=gate_status) as gate:
        status = dispatch(stop_parser(), namespace(provenance_dir="provenance"), target)
    _check(
        failures,
        status == gate_status and gate.call_count == 1,
        "gate dispatch did not return the gate status",
    )
    no_op = mock.Mock()
    _check(
        failures,
        dispatch(no_op, namespace(), target) == 1 and no_op.error.called,
        "dispatch without a mode did not reject the command line",
    )

    with mock.patch.object(module, "selftest", return_value=0) as run_selftest:
        _check(
            failures,
            main(["--selftest"]) == 0 and run_selftest.call_count == 1,
            "main did not run the self-test",
        )
    with mock.patch.object(module, "run_inventory", return_value=1):
        _check(
            failures,
            main(["--inventory"]) == 1,
            "main did not run the inventory",
        )
    with (
        mock.patch.object(module, "validated_target", return_value=target),
        mock.patch.object(module, "dispatch", return_value=main_status) as run_dispatch,
    ):
        _check(
            failures,
            main(
                [
                    "--repo",
                    "owner/repo",
                    "--ref",
                    _SELFTEST_REF,
                    "--sha",
                    _SELFTEST_SHA,
                ]
            )
            == main_status
            and run_dispatch.call_count == 1,
            "main did not dispatch a validated target",
        )


def selftest() -> int:
    """Exercise parsing, filtering, reporting, and fail-closed behavior."""
    try:
        alerts = parse_alerts(_SELFTEST_PAGES)
    except AlertQueryError as error:
        print(f"selftest: fixture failed to parse: {error}", file=sys.stderr)  # noqa: T201 - CLI output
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
    _release_selftest(failures)
    _inventory_selftest(failures)
    with (
        contextlib.redirect_stdout(io.StringIO()),
        contextlib.redirect_stderr(io.StringIO()),
    ):
        _parsing_selftest(failures)
        _gh_selftest(failures)
        _provenance_loading_selftest(failures)
        _gate_extra_selftest(failures)
        _evidence_failure_selftest(failures)
        _inventory_unit_selftest(failures)
        _cli_selftest(failures)
        _selftest_failure_paths(failures)
    if failures:
        for failure in failures:
            print(f"selftest: {failure}", file=sys.stderr)  # noqa: T201 - CLI output
        return 1
    print(  # noqa: T201 - CLI output
        "codeql selftest: ok (pagination, exact SARIF provenance, processing "
        "status, filtered analyses, rules/results counts, independent analysis "
        "keys, CLI version, run/attempt/branch/commit identity, displaced alert "
        "instances, API failures, provenance-bound release jobs, recorded SARIF "
        "ids with attempt-window substitute rejection, and run identity, "
        "compile-action inventory, fail-closed JSON)"
    )
    return 0


@dataclass(frozen=True)
class Target:
    """The validated repository, ref, commit, and alert tool."""

    repo: str
    ref: str
    sha: str
    tool: str


def build_parser() -> argparse.ArgumentParser:
    """Build the command-line parser for the evidence gate."""
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--repo", help="repository as OWNER/NAME")
    parser.add_argument("--ref", help="full ref, for example refs/heads/main")
    parser.add_argument("--sha", help="exact 40-character commit SHA")
    parser.add_argument("--tool", default=DEFAULT_TOOL, help="alert tool name")
    parser.add_argument(
        "--record-provenance",
        metavar="FILE",
        help="validate one analyze job's SARIF upload and write FILE",
    )
    parser.add_argument(
        "--provenance-dir",
        metavar="DIR",
        help=(
            "gate on the provenance artifacts downloaded below DIR; with "
            "--release, the selected attempt's artifacts"
        ),
    )
    parser.add_argument(
        "--release",
        action="store_true",
        help=(
            "verify the exact successful codeql.yml push run attempt against "
            "its downloaded provenance directory"
        ),
    )
    parser.add_argument(
        "--language",
        choices=EXPECTED_CATEGORIES,
        help="CodeQL language for --record-provenance",
    )
    parser.add_argument(
        "--sarif-id",
        help="SARIF upload id returned by the analyze step",
    )
    parser.add_argument("--run-id", type=int, help="exact workflow run id")
    parser.add_argument("--run-attempt", type=int, help="exact workflow attempt")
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
        "--execution-log",
        type=Path,
        help="Bazel JSON execution log from the CodeQL-traced build",
    )
    parser.add_argument(
        "--execution-root",
        type=Path,
        help="Bazel execution root containing the depfiles named in the log",
    )
    parser.add_argument(
        "--selftest",
        action="store_true",
        help="run the offline self-test instead of querying the API",
    )
    return parser


def positive(parser: argparse.ArgumentParser, name: str, value: int | None) -> int:
    """Return a required positive integer argument."""
    if value is None or value <= 0:
        parser.error(f"{name} must be a positive integer")
    return value


def run_identity(
    parser: argparse.ArgumentParser,
    args: argparse.Namespace,
    ref: str,
    sha: str,
) -> RunIdentity:
    """Build the exact run identity from the parser's positive integers."""
    return RunIdentity(
        run_id=positive(parser, "--run-id", args.run_id),
        run_attempt=positive(parser, "--run-attempt", args.run_attempt),
        ref=ref,
        sha=sha,
    )


def validated_target(
    parser: argparse.ArgumentParser, args: argparse.Namespace
) -> Target:
    """Validate and return the repo, ref, sha, and tool arguments."""
    if args.record_provenance is not None and args.provenance_dir is not None:
        parser.error("--record-provenance and --provenance-dir are exclusive")
    if args.release and args.record_provenance is not None:
        parser.error("--release is exclusive with --record-provenance")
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
    return Target(repo=repo, ref=ref, sha=sha, tool=tool)


def dispatch(
    parser: argparse.ArgumentParser,
    args: argparse.Namespace,
    target: Target,
) -> int:
    """Run the requested provenance, gate, or release mode."""
    if args.record_provenance is not None:
        if args.language is None:
            parser.error("--language is required with --record-provenance")
        if not args.sarif_id:
            parser.error("--sarif-id is required with --record-provenance")
        return record_provenance(
            ProvenanceRequest(
                path=Path(args.record_provenance),
                language=args.language,
                sarif_id=args.sarif_id,
                repo=target.repo,
                identity=run_identity(parser, args, target.ref, target.sha),
                tool=target.tool,
            )
        )
    if args.release:
        if args.provenance_dir is None:
            parser.error("--provenance-dir is required with --release")
        return run_release(
            ReleaseSpec(
                repo=target.repo,
                identity=run_identity(parser, args, target.ref, target.sha),
                tool=target.tool,
                provenance_dir=Path(args.provenance_dir),
            )
        )
    if args.provenance_dir is not None:
        return run_gate(
            GateSpec(
                repo=target.repo,
                identity=run_identity(parser, args, target.ref, target.sha),
                tool=target.tool,
                provenance_dir=Path(args.provenance_dir),
            )
        )
    parser.error(
        "--record-provenance, --provenance-dir, or --release is required for "
        "the evidence gate"
    )
    return 1


def main(argv: list[str] | None = None) -> int:
    """Record one SARIF provenance, run the gate, or run the self-test."""
    parser = build_parser()
    args = parser.parse_args(argv)
    if args.selftest:
        return selftest()
    if args.inventory:
        return run_inventory(args.bazel, args.execution_log, args.execution_root)
    target = validated_target(parser, args)
    return dispatch(parser, args, target)


if __name__ == "__main__":
    raise SystemExit(main())
