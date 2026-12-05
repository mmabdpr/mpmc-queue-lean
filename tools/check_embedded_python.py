#!/usr/bin/env python3
# Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
# SPDX-License-Identifier: CPAL-1.0
"""Parse-check and lint Python embedded in tracked shell and workflow files.

Ruff and mypy only inspect ``tools/*.py``, so a syntax error or a name error in
a shell heredoc, a workflow ``python3 -c`` argument, or a composite action
``run:`` step would otherwise reach the quality gate unnoticed.  This tool
extracts every ``PY`` heredoc and every single-line ``python3 -c`` argument from
the tracked shell inputs, from the ``run:`` blocks of the tracked GitHub
workflows, and from the ``run:`` steps of tracked composite actions
(``.github/actions/**/action.yml`` and ``action.yaml``).  It understands the
inline ``- run:`` list-item spelling and both ``shell: bash`` command snippets
and direct ``shell: python`` bodies.  Each body is parsed with the CPython 3.11
grammar and linted with the repository's own Ruff configuration
(``select = ["ALL"]``, Python 3.11, line length 88).  Only rules that describe a
standalone module rather than a host-owned fragment are ignored, by exact rule
code; every other rule applies as it does to a tracked ``.py`` file.  It never
executes a snippet, never requires its runtime arguments, and never writes to
the repository.

Workflow diagnostics name the file, job, step, and line.  A snippet that cannot
satisfy a rule because of its embedding form carries a reviewed, per-snippet
Ruff exemption with a concrete reason; an unused exemption is an error.
"""

from __future__ import annotations

import argparse
import ast
import hashlib
import re
import shutil
import subprocess
import sys
from dataclasses import dataclass
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
FEATURE_VERSION = (3, 11)
# Rules that describe a standalone module file, not a fragment embedded in a
# shell heredoc or workflow argument.  Only the three module-shape rules remain:
# the host file carries the SPDX header, the fragment is not a package, and its
# public documentation belongs to the enclosing command.  File handling and
# import formatting are no longer exempt: file-processing fragments live in
# tracked helpers with context managers, and the remaining short snippets are
# formatted as tracked modules.  Every ignore is exercised by at least one
# snippet in the quality gate; an ignore no snippet needs is an error.
FRAGMENT_IGNORES = frozenset(
    {
        # The enclosing shell script or workflow owns the SPDX header.
        "CPY001",
        # A command fragment does not own a module docstring.
        "D100",
        # A stdin fragment is not a file in an importable package.
        "INP001",
    }
)
PY_DELIMITER = "PY"
SHELL_SUFFIXES = (".sh", ".bash")
SHELL_DIRECTIVE = "# shellcheck shell="
WORKFLOW_PREFIX = ".github/workflows/"
WORKFLOW_SUFFIXES = (".yml", ".yaml")
ACTION_PREFIX = ".github/actions/"
ACTION_BASENAMES = ("action.yml", "action.yaml")
PYTHON_SHELLS = frozenset({"python", "python3"})
DIGEST_LENGTH = 16
RUFF_VIOLATIONS = 1
MIN_QUOTED_LENGTH = 2
SELFTEST_SNIPPET_FORMS = {"shell": 5, "workflow": 7, "action": 7}
HEREDOC = re.compile(
    r"(?<!<)<<(?P<strip>-?)(?![<])[ \t]*"
    r"(?P<quote>['\"]?)(?P<word>[A-Za-z_][A-Za-z0-9_]*)(?P=quote)"
)
PYTHON_C = re.compile(r"\bpython3(?:\.\d+)?[ \t]+-c(?=[ \t]|$)")
JOB_KEY = re.compile(
    r"^  (?P<quote>['\"]?)(?P<name>[A-Za-z0-9_-]+)(?P=quote):\s*(?:#.*)?$"
)
JOBS_KEY = re.compile(r"^jobs:[ \t]*(?:#.*)?$")
STEPS_KEY = re.compile(r"^steps:[ \t]*(?:#.*)?$")
RUN_KEY = re.compile(
    r"^(?P<indent>[ \t]*)(?:- +)?(?P<quote>['\"]?)run(?P=quote):[ \t]*"
    r"(?P<value>[|>])[-+]?[ \t]*(?:#.*)?$"
)
RUN_INLINE = re.compile(
    r"^(?P<indent>[ \t]*)(?:- +)?(?P<quote>['\"]?)run(?P=quote):[ \t]*"
    r"(?P<value>[^|>].*)$"
)
STEP_ITEM = re.compile(r"^(?P<indent>[ \t]*)- (?P<rest>.*)$")
STEP_NAME = re.compile(r"^[ \t]*name:[ \t]*(?P<name>.+?)[ \t]*$")
SHELL_KEY = re.compile(r"^(?P<indent>[ \t]*)shell:[ \t]*(?P<value>.+?)[ \t]*$")
RUFF_MESSAGE = re.compile(
    r"^embedded_snippet\.py:(?P<line>\d+):(?P<column>\d+): (?P<text>.+)$"
)
RUFF_CODE = re.compile(r"^embedded_snippet\.py:\d+:\d+: (?P<code>[A-Z]+[0-9]+)\b")
YAML_QUOTES = "\"'"


class SnippetError(ValueError):
    """An embedded Python snippet is malformed or cannot be extracted."""


@dataclass(frozen=True)
class Snippet:
    """One Python snippet extracted from a tracked file."""

    path: str
    start_line: int
    source: str
    context: str
    kind: str

    @property
    def location(self) -> str:
        """Return the file, line, and workflow context."""
        return f"{self.path}:{self.start_line} ({self.context})"

    @property
    def digest(self) -> str:
        """Return the stable digest used by the Ruff exemption table."""
        return hashlib.sha256(self.source.encode("utf-8")).hexdigest()[:DIGEST_LENGTH]


@dataclass(frozen=True)
class RuffExemption:
    """A reviewed reason to relax selected Ruff rules for one snippet."""

    digest: str
    label: str
    rules: frozenset[str]
    reason: str


# Every entry below is one exact snippet source.  The digest deliberately
# replaces the line number: moving a snippet keeps its review, while editing
# its text requires a fresh review.  An unused entry is itself an error, so a
# stale exemption cannot survive.  The three entries suppress T201 only: these
# heredocs are command bodies whose stdout/stderr is the interface, and their
# line-local text is owned by the enclosing shell or workflow step.
RUFF_EXEMPTIONS: tuple[RuffExemption, ...] = (
    RuffExemption(
        digest="614ad7e398933246",
        label="tools/bench_shm.sh choose_port heredoc",
        rules=frozenset({"T201"}),
        reason="print writes the selected port to stdout, which is the interface.",
    ),
    RuffExemption(
        digest="4cd6bdb4f06023af",
        label="ci.yml NATS startup heredoc",
        rules=frozenset({"T201"}),
        reason="print reports the startup failure to stderr, the step's diagnostic.",
    ),
    RuffExemption(
        digest="5e503c8dbcbbc4e9",
        label="ci.yml NATS disconnect verdict heredoc",
        rules=frozenset({"T201"}),
        reason="print reports the matched disconnect row as the step's check result.",
    ),
)


def _run_git(arguments: list[str]) -> bytes:
    """Run one read-only Git command and return its standard output."""
    try:
        result = subprocess.run(  # noqa: S603 - fixed read-only Git subcommands
            ["git", *arguments],  # noqa: S607 - git is resolved from PATH
            cwd=ROOT,
            check=False,
            capture_output=True,
        )
    except OSError as error:
        msg = f"cannot run git: {error}"
        raise SnippetError(msg) from error
    if result.returncode != 0:
        detail = result.stderr.decode("utf-8", errors="replace").strip()
        msg = f"git {' '.join(arguments)} failed ({result.returncode}): {detail}"
        raise SnippetError(msg)
    return result.stdout


def tracked_names() -> list[str]:
    """Return every tracked path relative to the repository root."""
    names = _run_git(["ls-files", "-z"]).decode("utf-8").split("\0")
    return [name for name in names if name]


def _is_shell_input(name: str) -> bool:
    """Return whether one tracked non-``.sh`` path is a sourced shell input."""
    if name.endswith(SHELL_SUFFIXES):
        return False
    path = ROOT / name
    try:
        with path.open(encoding="utf-8") as handle:
            first_line = handle.readline()
    except UnicodeDecodeError:
        return False
    except OSError as error:
        msg = f"cannot read {name}: {error}"
        raise SnippetError(msg) from error
    return first_line.startswith(SHELL_DIRECTIVE)


def tracked_shell_names(names: list[str]) -> list[str]:
    """Select tracked shell entry points, including extensionless inputs."""
    return [
        name for name in names if name.endswith(SHELL_SUFFIXES) or _is_shell_input(name)
    ]


def tracked_workflow_names(names: list[str]) -> list[str]:
    """Select every tracked GitHub workflow file."""
    return [
        name
        for name in names
        if name.startswith(WORKFLOW_PREFIX) and name.endswith(WORKFLOW_SUFFIXES)
    ]


def tracked_action_names(names: list[str]) -> list[str]:
    """Select every tracked composite-action definition."""
    return [
        name
        for name in names
        if name.startswith(ACTION_PREFIX)
        and name.rsplit("/", 1)[-1] in ACTION_BASENAMES
    ]


def _advance_quote(char: str, quote: str, *, escaped: bool) -> tuple[str, bool]:
    """Return the shell quote state after consuming one character."""
    if quote == "'":
        return ("", False) if char == "'" else (quote, False)
    if quote == '"':
        if not escaped and char == '"':
            return "", False
        still_escaped = not escaped and char == "\\"
        return quote, still_escaped
    return (char, False) if char in YAML_QUOTES else ("", False)


def _is_active(line: str, position: int) -> bool:
    """Return whether ``position`` lies outside shell quotes and comments."""
    quote = ""
    escaped = False
    word_start = True
    for index, char in enumerate(line):
        if index >= position:
            return not quote
        if quote:
            quote, escaped = _advance_quote(char, quote, escaped=escaped)
            if not quote:
                word_start = False
            continue
        if char in YAML_QUOTES:
            quote = char
        elif char == "#" and word_start:
            return False
        elif char in " \t;&|()":
            word_start = True
        else:
            word_start = False
    return not quote


def _is_terminator(line: str, delimiter: str, *, strip_tabs: bool) -> bool:
    """Return whether ``line`` terminates the named heredoc."""
    candidate = line.rstrip("\r\n")
    if strip_tabs:
        candidate = candidate.lstrip("\t")
    return candidate == delimiter


def _read_single_quoted(line: str, start: int) -> tuple[str, int] | None:
    """Read one shell single-quoted literal and return its value and end."""
    value: list[str] = []
    position = start + 1
    while position < len(line):
        if line[position] != "'":
            value.append(line[position])
            position += 1
            continue
        if line.startswith("'\\''", position):
            value.append("'")
            position += 4
            continue
        return "".join(value), position + 1
    return None


def _read_double_quoted(line: str, start: int) -> tuple[str, int] | None:
    """Read one shell double-quoted literal and return its value and end."""
    value: list[str] = []
    position = start + 1
    while position < len(line):
        char = line[position]
        if char == '"':
            end = position + 1
            if end < len(line) and line[end] in YAML_QUOTES + "\\":
                msg = (
                    f"{line!r}: adjacent shell quoting in a python3 -c argument "
                    "cannot be parsed statically"
                )
                raise SnippetError(msg)
            return "".join(value), end
        if char in "$`":
            msg = (
                f"{line!r}: python3 -c uses shell expansion ({char}); "
                "use a single-quoted argument"
            )
            raise SnippetError(msg)
        if char == "\\" and position + 1 < len(line):
            following = line[position + 1]
            if following in '"\\$`':
                value.append(following)
            else:
                value.extend((char, following))
            position += 2
            continue
        value.append(char)
        position += 1
    return None


def _python_c_sources(line: str) -> list[str]:
    """Extract every ``python3 -c`` argument from one shell line."""
    sources: list[str] = []
    for match in PYTHON_C.finditer(line):
        if not _is_active(line, match.start()):
            continue
        position = match.end()
        while position < len(line) and line[position] in " \t":
            position += 1
        if position >= len(line) or line[position] not in YAML_QUOTES:
            msg = (
                f"{line!r}: python3 -c argument must be a single- or "
                "double-quoted literal on one line"
            )
            raise SnippetError(msg)
        quote = line[position]
        parsed = (
            _read_single_quoted(line, position)
            if quote == "'"
            else _read_double_quoted(line, position)
        )
        if parsed is None:
            msg = f"{line!r}: python3 -c argument does not close on one line"
            raise SnippetError(msg)
        source, _ = parsed
        sources.append(source)
    return sources


def extract_snippets(
    text: str,
    path: str,
    context: str,
    *,
    line_offset: int = 0,
) -> list[Snippet]:
    """Extract every ``PY`` heredoc and ``python3 -c`` argument from ``text``.

    Other heredocs of the same command line are skipped as a block so their
    bodies cannot be mistaken for shell code.  ``line_offset`` is the number of
    file lines before the first line of ``text``.
    """
    lines = text.splitlines(keepends=True)
    snippets: list[Snippet] = []
    index = 0
    while index < len(lines):
        line = lines[index]
        starts = [
            match for match in HEREDOC.finditer(line) if _is_active(line, match.start())
        ]
        if starts:
            body_start = index + 1
            for match in starts:
                delimiter = match.group("word")
                strip_tabs = match.group("strip") == "-"
                end = body_start
                while end < len(lines) and not _is_terminator(
                    lines[end], delimiter, strip_tabs=strip_tabs
                ):
                    end += 1
                if end == len(lines):
                    msg = (
                        f"{path}:{line_offset + index + 1}: "
                        f"unterminated {delimiter} heredoc"
                    )
                    raise SnippetError(msg)
                if delimiter == PY_DELIMITER:
                    body = lines[body_start:end]
                    if strip_tabs:
                        body = [body_line.lstrip("\t") for body_line in body]
                    snippets.append(
                        Snippet(
                            path=path,
                            start_line=line_offset + index + 1,
                            source="".join(body),
                            context=context,
                            kind="heredoc",
                        )
                    )
                body_start = end + 1
            index = body_start
            continue
        snippets.extend(
            Snippet(
                path=path,
                start_line=line_offset + index + 1,
                source=source,
                context=context,
                kind="argument",
            )
            for source in _python_c_sources(line)
        )
        index += 1
    return snippets


def _strip_yaml_scalar(value: str) -> str:
    """Remove one matching pair of YAML quotes from a scalar value."""
    scalar = value.strip()
    if (
        len(scalar) >= MIN_QUOTED_LENGTH
        and scalar[0] == scalar[-1]
        and scalar[0] in YAML_QUOTES
    ):
        return scalar[1:-1]
    return scalar


def _strip_yaml_comment(value: str) -> str:
    """Remove a trailing YAML comment, keeping ``#`` inside quoted scalars."""
    quote = ""
    escaped = False
    for index, char in enumerate(value):
        if quote == '"':
            if escaped:
                escaped = False
            elif char == "\\":
                escaped = True
            elif char == '"':
                quote = ""
        elif quote == "'":
            if char == "'":
                quote = ""
        elif char in YAML_QUOTES:
            quote = char
        elif char == "#" and (index == 0 or value[index - 1] in " \t"):
            return value[:index].rstrip()
    return value.rstrip()


def _shell_scalar(value: str) -> str:
    """Return the normalized shell name from a YAML scalar and its comment."""
    return _strip_yaml_scalar(_strip_yaml_comment(value)).lower()


def _dedent_block(body: list[str]) -> str:
    """Remove a YAML block scalar's content indentation, preserving line count."""
    content_indent: int | None = None
    for line in body:
        if line.strip():
            content_indent = len(line) - len(line.lstrip(" "))
            break
    if content_indent is None:
        return "".join(body)
    dedented: list[str] = []
    for line in body:
        if not line.strip():
            dedented.append("\n" if line.endswith("\n") else "")
            continue
        indent = len(line) - len(line.lstrip(" "))
        if indent >= content_indent:
            dedented.append(line[content_indent:])
        else:
            dedented.append(line.lstrip(" "))
    return "".join(dedented)


def _block_end(lines: list[str], start: int, run_indent: int) -> int:
    """Return the first line index after one YAML block scalar."""
    end = start
    while end < len(lines):
        line = lines[end].rstrip("\n")
        stripped = line.strip()
        indent = len(line) - len(line.lstrip(" "))
        if stripped and indent <= run_indent:
            break
        end += 1
    return end


@dataclass
class WorkflowCursor:
    """The job and step context while scanning a workflow's lines."""

    job: str = "<no job>"
    step: str = "<no step>"
    step_indent: int = -1
    shell: str = ""
    in_jobs: bool = False

    def reset_job(self, job: str) -> None:
        """Start a new job context."""
        self.job = job
        self.step = "<no step>"
        self.step_indent = -1
        self.shell = ""

    def start_step(self, indent: int, rest: str) -> None:
        """Start a new step context from the list item remainder."""
        self.step_indent = indent
        self.step = "<unnamed step>"
        self.shell = ""
        match = STEP_NAME.match(rest)
        if match:
            self.step = _strip_yaml_scalar(match.group("name"))

    @property
    def context(self) -> str:
        """Return the reporting context for the current workflow position."""
        return f'job "{self.job}", step "{self.step}"'


def _step_line(cursor: WorkflowCursor, raw: str) -> None:
    """Update the cursor for a step marker or step name line."""
    indent = len(raw) - len(raw.lstrip(" "))
    dash = STEP_ITEM.match(raw)
    if dash and cursor.step_indent in (-1, indent):
        cursor.start_step(indent, dash.group("rest"))
        return
    match = STEP_NAME.match(raw)
    if match and cursor.step_indent != -1 and indent == cursor.step_indent + 2:
        cursor.step = _strip_yaml_scalar(match.group("name"))
    shell = SHELL_KEY.match(raw)
    if shell and cursor.step_indent != -1 and indent == cursor.step_indent + 2:
        cursor.shell = _shell_scalar(shell.group("value"))


def _effective_shell(lines: list[str], index: int, cursor: WorkflowCursor) -> str:
    """Return the step shell, including a ``shell:`` key written after ``run:``."""
    if cursor.shell:
        return cursor.shell
    if cursor.step_indent < 0:
        return ""
    for raw in lines[index + 1 :]:
        line = raw.rstrip("\n")
        if not line.strip():
            continue
        indent = len(line) - len(line.lstrip(" "))
        if indent <= cursor.step_indent:
            break
        shell = SHELL_KEY.match(line)
        if shell and indent == cursor.step_indent + 2:
            return _shell_scalar(shell.group("value"))
    return ""


def _inline_run_snippets(
    cursor: WorkflowCursor,
    path: str,
    line_number: int,
    value: str,
    shell: str,
) -> list[Snippet]:
    """Return the Python snippets embedded in one inline ``run:`` value."""
    if shell in PYTHON_SHELLS:
        source = _strip_yaml_scalar(value)
        if not source:
            return []
        return [
            Snippet(
                path=path,
                start_line=line_number,
                source=source,
                context=cursor.context,
                kind="python",
            )
        ]
    return [
        Snippet(
            path=path,
            start_line=line_number,
            source=source,
            context=cursor.context,
            kind="argument",
        )
        for source in _python_c_sources(value)
    ]


def _block_run_snippets(  # noqa: PLR0913, PLR0917 - explicit scanner inputs
    lines: list[str],
    path: str,
    index: int,
    block: re.Match[str],
    cursor: WorkflowCursor,
    shell: str,
) -> tuple[list[Snippet], int]:
    """Extract snippets from one YAML block scalar and return the next index."""
    run_indent = len(block.group("indent"))
    body_start = index + 1
    end = _block_end(lines, body_start, run_indent)
    body = lines[body_start:end]
    if block.group("value") == ">":
        if shell in PYTHON_SHELLS or any(
            "python" in line or "<<" in line for line in body
        ):
            msg = (
                f"{path}:{index + 1}: folded run block contains Python; "
                "use a literal | block so line numbers stay exact, or move the "
                "code to a tracked .py helper"
            )
            raise SnippetError(msg)
        return [], end
    text = _dedent_block(body)
    if shell in PYTHON_SHELLS:
        if not text.strip():
            return [], end
        return [
            Snippet(
                path=path,
                start_line=body_start + 1,
                source=text,
                context=cursor.context,
                kind="python",
            )
        ], end
    return extract_snippets(
        text,
        path,
        cursor.context,
        line_offset=body_start,
    ), end


def workflow_snippets(path: str, text: str) -> list[Snippet]:
    """Extract Python snippets from the ``run:`` blocks of one workflow."""
    lines = text.splitlines(keepends=True)
    cursor = WorkflowCursor()
    snippets: list[Snippet] = []
    index = 0
    while index < len(lines):
        raw = lines[index].rstrip("\n")
        stripped = raw.strip()
        indent = len(raw) - len(raw.lstrip(" "))
        if indent == 0 and stripped and not stripped.startswith("#"):
            cursor.in_jobs = JOBS_KEY.match(stripped) is not None
            cursor.reset_job("<no job>")
            index += 1
            continue
        if not cursor.in_jobs:
            index += 1
            continue
        job = JOB_KEY.match(raw)
        if job:
            cursor.reset_job(job.group("name"))
            index += 1
            continue
        if STEPS_KEY.match(stripped):
            cursor.reset_job(cursor.job)
            index += 1
            continue
        _step_line(cursor, raw)
        shell = _effective_shell(lines, index, cursor)
        block = RUN_KEY.match(raw)
        if block:
            block_snippets, index = _block_run_snippets(
                lines,
                path,
                index,
                block,
                cursor,
                shell,
            )
            snippets.extend(block_snippets)
            continue
        inline = RUN_INLINE.match(raw)
        if inline:
            snippets.extend(
                _inline_run_snippets(
                    cursor, path, index + 1, inline.group("value"), shell
                )
            )
        index += 1
    return snippets


def action_snippets(path: str, text: str) -> list[Snippet]:
    """Extract Python snippets from a composite action's ``steps:`` list."""
    lines = text.splitlines(keepends=True)
    cursor = WorkflowCursor()
    snippets: list[Snippet] = []
    in_steps = False
    steps_indent = -1
    index = 0
    while index < len(lines):
        raw = lines[index].rstrip("\n")
        stripped = raw.strip()
        indent = len(raw) - len(raw.lstrip(" "))
        if not in_steps:
            if STEPS_KEY.match(stripped):
                in_steps = True
                steps_indent = indent
                cursor.reset_job("composite action")
            index += 1
            continue
        if stripped and not stripped.startswith("#") and indent <= steps_indent:
            in_steps = False
            index += 1
            continue
        _step_line(cursor, raw)
        shell = _effective_shell(lines, index, cursor)
        block = RUN_KEY.match(raw)
        if block:
            block_snippets, index = _block_run_snippets(
                lines,
                path,
                index,
                block,
                cursor,
                shell,
            )
            snippets.extend(block_snippets)
            continue
        inline = RUN_INLINE.match(raw)
        if inline:
            snippets.extend(
                _inline_run_snippets(
                    cursor, path, index + 1, inline.group("value"), shell
                )
            )
        index += 1
    return snippets


def syntax_error(snippet: Snippet) -> str | None:
    """Return a formatted Python syntax error, or ``None`` when it parses."""
    try:
        ast.parse(
            snippet.source,
            filename=snippet.location,
            feature_version=FEATURE_VERSION,
        )
    except SyntaxError as error:
        line = error.lineno if error.lineno is not None else 1
        return (
            f"{snippet.path}:{snippet.start_line + line}: python syntax error in "
            f"{snippet.kind} for {snippet.context} "
            f"(snippet at line {snippet.start_line}): {error.msg}"
        )
    return None


def _exemption_for(snippet: Snippet) -> RuffExemption | None:
    """Return the reviewed Ruff exemption for ``snippet``, if any."""
    for exemption in RUFF_EXEMPTIONS:
        if exemption.digest == snippet.digest:
            return exemption
    return None


def _ruff_command(ruff: str, ignored: frozenset[str]) -> list[str]:
    """Build the non-mutating Ruff command for one snippet."""
    command = [
        ruff,
        "check",
        "--no-cache",
        "--output-format",
        "concise",
        "--stdin-filename",
        "embedded_snippet.py",
    ]
    if ignored:
        command.extend(["--ignore", ",".join(sorted(ignored))])
    command.append("-")
    return command


def _ruff_messages(output: str) -> list[str]:
    """Return the Ruff diagnostic lines from concise output."""
    return [
        line for line in output.splitlines() if line.startswith("embedded_snippet.py:")
    ]


def _ruff_codes(output: str) -> set[str]:
    """Return the Ruff rule codes in concise diagnostic output."""
    codes: set[str] = set()
    for line in _ruff_messages(output):
        match = RUFF_CODE.match(line)
        if match is not None:
            codes.add(match.group("code"))
    return codes


def unused_fragment_ignore_errors(emitted: set[str]) -> list[str]:
    """Return one error for every fragment ignore no snippet exercises."""
    return [
        f"fragment Ruff ignore {code} is unused; remove it"
        for code in sorted(FRAGMENT_IGNORES)
        if code not in emitted
    ]


def _ruff_diagnostic(snippet: Snippet, message: str) -> str:
    """Translate one Ruff diagnostic into the host file's line numbering."""
    match = RUFF_MESSAGE.match(message)
    if match is None:
        return f"{snippet.location}: {message}"
    inner_line = int(match.group("line"))
    offset = inner_line - 1 if snippet.kind == "heredoc" else 0
    line = snippet.start_line + offset
    return (
        f"{snippet.path}:{line}:{match.group('column')} "
        f"({snippet.context}): {match.group('text')}"
    )


def lint_snippet(snippet: Snippet, ruff: str) -> list[str]:
    """Run the selected Ruff checks over one snippet without executing it."""
    exemption = _exemption_for(snippet)
    ignored = set(FRAGMENT_IGNORES)
    if exemption is not None:
        ignored.update(exemption.rules)
    result = subprocess.run(  # noqa: S603 - pinned Ruff path and fixed flags
        _ruff_command(ruff, frozenset(ignored)),
        cwd=ROOT,
        check=False,
        capture_output=True,
        input=snippet.source.encode("utf-8"),
    )
    if result.returncode == 0:
        return []
    messages = _ruff_messages(result.stdout.decode("utf-8", errors="replace"))
    if result.returncode == RUFF_VIOLATIONS and messages:
        return [_ruff_diagnostic(snippet, message) for message in messages]
    detail = result.stderr.decode("utf-8", errors="replace").strip()
    return [f"{snippet.location}: ruff failed with exit {result.returncode}: {detail}"]


def emitted_fragment_codes(snippets: list[Snippet], ruff: str) -> set[str]:
    """Return every rule code the raw snippets trigger without fragment ignores."""
    codes: set[str] = set()
    for snippet in snippets:
        result = subprocess.run(  # noqa: S603 - pinned Ruff path and fixed flags
            _ruff_command(ruff, frozenset()),
            cwd=ROOT,
            check=False,
            capture_output=True,
            input=snippet.source.encode("utf-8"),
        )
        if result.returncode in (0, RUFF_VIOLATIONS):
            codes.update(_ruff_codes(result.stdout.decode("utf-8", errors="replace")))
    return codes


def _read_text(path: Path) -> str | None:
    """Read one tracked UTF-8 file and return ``None`` when it is unreadable."""
    try:
        return path.read_text(encoding="utf-8")
    except (OSError, UnicodeDecodeError):
        return None


def _collect_snippets(
    shell_names: list[str],
    workflow_names: list[str],
    action_names: list[str],
) -> tuple[list[Snippet], list[str]]:
    """Extract snippets from every tracked shell, workflow, and action input."""
    snippets: list[Snippet] = []
    errors: list[str] = []
    for name in shell_names:
        text = _read_text(ROOT / name)
        if text is None:
            errors.append(f"{name}: cannot read")
            continue
        try:
            snippets.extend(extract_snippets(text, name, "shell"))
        except SnippetError as error:
            errors.append(str(error))
    for name in workflow_names:
        text = _read_text(ROOT / name)
        if text is None:
            errors.append(f"{name}: cannot read")
            continue
        try:
            snippets.extend(workflow_snippets(name, text))
        except SnippetError as error:
            errors.append(str(error))
    for name in action_names:
        text = _read_text(ROOT / name)
        if text is None:
            errors.append(f"{name}: cannot read")
            continue
        try:
            snippets.extend(action_snippets(name, text))
        except SnippetError as error:
            errors.append(str(error))
    return snippets, errors


def _snippet_errors(snippets: list[Snippet], ruff: str) -> list[str]:
    """Return the syntax and Ruff errors for every extracted snippet."""
    errors: list[str] = []
    for snippet in snippets:
        message = syntax_error(snippet)
        if message is not None:
            errors.append(message)
        errors.extend(lint_snippet(snippet, ruff))
    return errors


def _unused_exemption_errors(snippets: list[Snippet]) -> list[str]:
    """Return one error for every Ruff exemption no longer matching a snippet."""
    used_digests = {snippet.digest for snippet in snippets}
    return [
        f"ruff exemption for {exemption.label} is unused; remove or update it "
        "after reviewing the snippet"
        for exemption in RUFF_EXEMPTIONS
        if exemption.digest not in used_digests
    ]


def check_tracked_files() -> int:
    """Parse and lint every tracked embedded Python snippet."""
    ruff = shutil.which("ruff")
    if ruff is None:
        print(  # noqa: T201 - CLI output
            "embedded-python: ruff not found; run tools/quality/install_tools.sh",
            file=sys.stderr,
        )
        return 1
    names = tracked_names()
    shell_names = tracked_shell_names(names)
    workflow_names = tracked_workflow_names(names)
    action_names = tracked_action_names(names)
    errors: list[str] = []
    if not shell_names:
        errors.append("embedded-python: no tracked shell inputs found")
    if not workflow_names:
        errors.append("embedded-python: no tracked workflow files found")
    if not action_names:
        errors.append("embedded-python: no tracked composite actions found")
    snippets, extraction_errors = _collect_snippets(
        shell_names, workflow_names, action_names
    )
    errors.extend(extraction_errors)
    errors.extend(_snippet_errors(snippets, ruff))
    errors.extend(unused_fragment_ignore_errors(emitted_fragment_codes(snippets, ruff)))
    errors.extend(_unused_exemption_errors(snippets))
    if errors:
        print("\n".join(errors), file=sys.stderr)  # noqa: T201 - CLI output
        print(  # noqa: T201 - CLI output
            f"embedded-python: {len(errors)} error(s) in {len(snippets)} "
            f"snippet(s) across {len(shell_names)} shell input(s), "
            f"{len(workflow_names)} workflow file(s), and "
            f"{len(action_names)} composite action(s)",
            file=sys.stderr,
        )
        return 1
    print(  # noqa: T201 - CLI output
        f"embedded-python: parsed and linted {len(snippets)} snippet(s) across "
        f"{len(shell_names)} shell input(s), {len(workflow_names)} "
        f"workflow file(s), and {len(action_names)} composite action(s)"
    )
    return 0


def _selftest_shell() -> list[str]:
    """Return every failure of the shell extractor's self-test."""
    failures: list[str] = []
    good_shell = (
        "  python3 - <<'PY'\n"
        "print('single')\n"
        "PY\n"
        'cat <<"PY"\n'
        "print('double')\n"
        "PY\n"
        '\tcat <<-"PY"\n'
        "\tprint('stripped')\n"
        "\tPY\n"
        "python3 - <<PY 2>/dev/null\n"
        "print('bare')\n"
        "PY\n"
        "python3 -c 'import sys; print(\"arg\")' 2>/dev/null\n"
    )
    snippets = extract_snippets(good_shell, "selftest-good.sh", "shell")
    expected_shell_forms = SELFTEST_SNIPPET_FORMS["shell"]
    if len(snippets) != expected_shell_forms:
        failures.append(
            f"good fixture produced {len(snippets)} snippets, expected "
            f"{expected_shell_forms}"
        )
    for snippet in snippets:
        message = syntax_error(snippet)
        if message is not None:
            failures.append(f"good snippet rejected: {message}")
    ignored_shell = (
        'grep -q needle <<<"$haystack"\n'
        "cat <<'PYTHON'\n"
        "not_python = 1\n"
        "PYTHON\n"
        "echo \"<<'PY'\"\n"
        "# python3 -c 'print(1)'\n"
        "cat <<EOF\n"
        "python3 - <<'PY'\n"
        "print('not scanned')\n"
        "EOF\n"
    )
    if extract_snippets(ignored_shell, "selftest-ignored.sh", "shell"):
        failures.append("ignored shell text produced a snippet")
    bad_shell = "python3 - <<'PY'\ndef broken(:\nPY\n"
    bad_snippets = extract_snippets(bad_shell, "selftest-bad.sh", "shell")
    if not bad_snippets or syntax_error(bad_snippets[0]) is None:
        failures.append("bad snippet was accepted")
    try:
        extract_snippets("python3 - <<'PY'\nprint(1)\n", "selftest-open.sh", "shell")
    except SnippetError:
        pass
    else:
        failures.append("unterminated heredoc was accepted")
    for quoting in ("python3 -c print(1)\n", 'python3 -c "print(1)\n'):
        try:
            extract_snippets(quoting, "selftest-quoting.sh", "shell")
        except SnippetError:
            continue
        failures.append(f"unparsable python3 -c was accepted: {quoting!r}")
    return failures


def _selftest_shell_scalars() -> list[str]:
    """Return every failure of the commented-shell-value self-test."""
    failures: list[str] = []
    for raw, expected_shell in {
        "python # trailing": "python",
        "bash -c 'echo #'": "bash -c 'echo #'",
    }.items():
        parsed_shell = _shell_scalar(raw)
        if parsed_shell != expected_shell:
            failures.append(
                f"shell scalar {raw!r} parsed as {parsed_shell!r}, "
                f"expected {expected_shell!r}"
            )
    return failures


def _selftest_workflow() -> list[str]:
    """Return every failure of the workflow scanner's self-test."""
    failures: list[str] = []
    workflow = (
        "name: Selftest\n"
        "on:\n"
        "  push:\n"
        "jobs: # trailing jobs comment\n"
        "  sample:\n"
        "    steps:\n"
        "      - name: First step\n"
        "        run: |\n"
        "          python3 - <<'PY'\n"
        "          print('workflow heredoc')\n"
        "          PY\n"
        "\n"
        "          python3 -c 'print(\"workflow arg\")'\n"
        "      - uses: actions/checkout@v1\n"
        "      - name: Second step\n"
        "        run: python3 -c 'print(\"inline\")'\n"
        "      - run: python3 -c 'print(\"dash inline\")'\n"
        "      - name: Quoted inline\n"
        "        'run': python3 -c 'print(\"quoted inline\")'\n"
        "      - name: Quoted block\n"
        '        "run": |\n'
        "          python3 -c 'print(\"quoted block\")'\n"
        "      - name: Python comment\n"
        "        run: print('python comment')\n"
        "        shell: python # trailing shell comment\n"
    )
    snippets = workflow_snippets(".github/workflows/selftest.yml", workflow)
    if len(snippets) != SELFTEST_SNIPPET_FORMS["workflow"]:
        failures.append(
            f"workflow fixture produced {len(snippets)} snippets, expected "
            f"{SELFTEST_SNIPPET_FORMS['workflow']}"
        )
    kinds = [
        (snippet.start_line, snippet.kind, snippet.context) for snippet in snippets
    ]
    expected = [
        (9, "heredoc", 'job "sample", step "First step"'),
        (13, "argument", 'job "sample", step "First step"'),
        (16, "argument", 'job "sample", step "Second step"'),
        (17, "argument", 'job "sample", step "<unnamed step>"'),
        (19, "argument", 'job "sample", step "Quoted inline"'),
        (22, "argument", 'job "sample", step "Quoted block"'),
        (24, "python", 'job "sample", step "Python comment"'),
    ]
    if kinds != expected:
        failures.append(f"workflow fixture produced {kinds!r}, expected {expected!r}")
    failures.extend(
        f"valid workflow snippet rejected: {snippet.location}"
        for snippet in snippets
        if syntax_error(snippet) is not None
    )
    failures.extend(_selftest_shell_scalars())
    folded = (
        "jobs:\n"
        "  sample:\n"
        "    steps:\n"
        "      - name: Folded\n"
        "        run: >\n"
        "          python3 -c 'print(1)'\n"
    )
    try:
        workflow_snippets(".github/workflows/folded.yml", folded)
    except SnippetError:
        pass
    else:
        failures.append("folded run block containing Python was accepted")
    folded_python = (
        "jobs:\n"
        "  sample:\n"
        "    steps:\n"
        "      - name: Folded Python\n"
        "        shell: python\n"
        "        run: >\n"
        "          print(1)\n"
    )
    try:
        workflow_snippets(".github/workflows/folded-python.yml", folded_python)
    except SnippetError:
        pass
    else:
        failures.append("folded shell: python run block was accepted")
    broken = (
        "jobs:\n"
        "  sample:\n"
        "    steps:\n"
        "      - name: Broken step\n"
        "        run: |\n"
        "          python3 - <<'PY'\n"
        "          def broken(:\n"
        "          PY\n"
    )
    broken_snippets = workflow_snippets(".github/workflows/broken.yml", broken)
    message = syntax_error(broken_snippets[0]) if broken_snippets else None
    if message is None or 'step "Broken step"' not in message:
        failures.append("broken workflow snippet did not report its job and step")
    newer = "type Alias = int\n"
    snippet = Snippet(
        path="selftest.py",
        start_line=1,
        source=newer,
        context="selftest",
        kind="argument",
    )
    if syntax_error(snippet) is None:
        failures.append("Python 3.12 type statement was accepted by the 3.11 gate")
    return failures


def _selftest_action() -> list[str]:
    """Return every failure of the composite-action scanner's self-test."""
    failures: list[str] = []
    action = (
        "name: Selftest\n"
        "runs:\n"
        "  using: composite\n"
        "  steps: # trailing steps comment\n"
        "    - name: Heredoc\n"
        "      shell: bash\n"
        "      run: |\n"
        "        python3 - <<'PY'\n"
        "        print('action heredoc')\n"
        "        PY\n"
        "    - run: python3 -c 'print(\"dash\")'\n"
        "    - name: Python shell\n"
        "      shell: python\n"
        "      run: |\n"
        "        print('python shell')\n"
        "    - run: |\n"
        "        python3 -c 'print(\"dash block\")'\n"
        "    - run: |\n"
        "        print('python shell after run')\n"
        "      shell: python\n"
        "    - name: Quoted run\n"
        "      'run': python3 -c 'print(\"action quoted\")'\n"
        "    - name: Shell comment\n"
        "      run: print('shell comment')\n"
        "      shell: python # trailing shell comment\n"
    )
    snippets = action_snippets(".github/actions/selftest/action.yml", action)
    if len(snippets) != SELFTEST_SNIPPET_FORMS["action"]:
        failures.append(
            f"action fixture produced {len(snippets)} snippets, expected "
            f"{SELFTEST_SNIPPET_FORMS['action']}"
        )
    kinds = [
        (snippet.start_line, snippet.kind, snippet.context) for snippet in snippets
    ]
    expected = [
        (8, "heredoc", 'job "composite action", step "Heredoc"'),
        (11, "argument", 'job "composite action", step "<unnamed step>"'),
        (15, "python", 'job "composite action", step "Python shell"'),
        (17, "argument", 'job "composite action", step "<unnamed step>"'),
        (19, "python", 'job "composite action", step "<unnamed step>"'),
        (22, "argument", 'job "composite action", step "Quoted run"'),
        (24, "python", 'job "composite action", step "Shell comment"'),
    ]
    if kinds != expected:
        failures.append(f"action fixture produced {kinds!r}, expected {expected!r}")
    failures.extend(
        f"valid action snippet rejected: {snippet.location}"
        for snippet in snippets
        if syntax_error(snippet) is not None
    )
    if tracked_action_names(
        [
            ".github/actions/selftest/action.yml",
            ".github/actions/selftest/action.yaml",
            ".github/actions/selftest/README.md",
            ".github/workflows/action.yml",
        ]
    ) != [
        ".github/actions/selftest/action.yml",
        ".github/actions/selftest/action.yaml",
    ]:
        failures.append("composite-action file selection is incorrect")
    return failures


def _selftest_exemptions() -> list[str]:
    """Return every failure of the Ruff exemption table's self-test."""
    failures: list[str] = []
    for exemption in RUFF_EXEMPTIONS:
        if len(exemption.digest) != DIGEST_LENGTH or not all(
            char in "0123456789abcdef" for char in exemption.digest
        ):
            failures.append(f"exemption {exemption.label} has an invalid digest")
        if not exemption.rules:
            failures.append(f"exemption {exemption.label} names no rules")
        if not exemption.reason.strip():
            failures.append(f"exemption {exemption.label} has no reason")
    if unused_fragment_ignore_errors(set(FRAGMENT_IGNORES)):
        failures.append("the complete fragment ignore set was reported as unused")
    if not unused_fragment_ignore_errors(set(FRAGMENT_IGNORES) - {"D100"}):
        failures.append("an unused fragment ignore was accepted")
    sample = "embedded_snippet.py:1:1: CPY001 Missing copyright notice"
    if _ruff_codes(sample) != {"CPY001"}:
        failures.append(f"Ruff code parsing returned {_ruff_codes(sample)!r}")
    return failures


def _selftest_failures() -> list[str]:
    """Return every failure of the embedded-Python self-test."""
    return (
        _selftest_shell()
        + _selftest_workflow()
        + _selftest_action()
        + _selftest_exemptions()
    )


def selftest() -> int:
    """Run the offline extractor and policy self-test."""
    failures = _selftest_failures()
    if failures:
        for failure in failures:
            print(f"selftest: {failure}", file=sys.stderr)  # noqa: T201 - CLI output
        return 1
    print(  # noqa: T201 - CLI output
        "embedded-python selftest: ok (shell, workflow, and composite-action "
        "heredocs, python3 -c, inline - run, shell: python, folded blocks, "
        "commented jobs/steps, quoted run keys, commented shell values, "
        "ignored text, 3.11 grammar, and exemption policy)"
    )
    return 0


def main(argv: list[str] | None = None) -> int:
    """Parse and lint the tracked snippets or run the self-test."""
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument(
        "--selftest",
        action="store_true",
        help="run the offline extractor and policy self-test",
    )
    args = parser.parse_args(argv)
    if args.selftest:
        return selftest()
    failures = _selftest_failures()
    if failures:
        for failure in failures:
            print(f"embedded-python: selftest failed: {failure}", file=sys.stderr)  # noqa: T201 - CLI output
        return 1
    try:
        return check_tracked_files()
    except SnippetError as error:
        print(f"embedded-python: {error}", file=sys.stderr)  # noqa: T201 - CLI output
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
