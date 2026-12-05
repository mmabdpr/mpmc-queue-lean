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
(``select = ["ALL"]``, Python 3.11, line length 88).  Every rule applies as it
does to a tracked ``.py`` file.  Three rules describe a standalone module rather
than a host-owned fragment; their exact first-line diagnostic in one named
fragment is suppressed only by a per-fragment entry below, with a reason.  A
new fragment or code without such an entry fails closed.  The tool never
executes a snippet, never requires its runtime arguments, and never writes to
the repository.

Workflow diagnostics name the file, job, step, and line.  Every other snippet
that cannot satisfy a rule because of its embedding form carries an exact
line-local ``# noqa`` comment with a concrete reason.
"""

from __future__ import annotations

import argparse
import ast
import re
import shutil
import subprocess
import sys
from dataclasses import dataclass
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
FEATURE_VERSION = (3, 11)
# Ruff reports these synthetic-module rules at line 1 of a stdin fragment
# because the fragment is not a standalone module file.  The enclosing shell
# script, workflow, or action owns the SPDX header, the public module
# docstring, and the importable package placement, so the rule cannot be
# satisfied inside the fragment.  Each exact fragment that triggers one of
# these rules carries a `FragmentSuppression` entry below; the entry covers
# only that fragment's first diagnostic line, never an unrelated fragment.
FRAGMENT_MODULE_RULES = frozenset({"CPY001", "D100", "INP001"})
PY_DELIMITER = "PY"
SHELL_SUFFIXES = (".sh", ".bash")
SHELL_DIRECTIVE = "# shellcheck shell="
WORKFLOW_PREFIX = ".github/workflows/"
WORKFLOW_SUFFIXES = (".yml", ".yaml")
ACTION_PREFIX = ".github/actions/"
ACTION_BASENAMES = ("action.yml", "action.yaml")
PYTHON_SHELLS = frozenset({"python", "python3"})
RUFF_VIOLATIONS = 1
MIN_QUOTED_LENGTH = 2
SELFTEST_SNIPPET_FORMS = {"shell": 5, "workflow": 9, "action": 7}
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
SHELL_KEY = re.compile(
    r"^(?P<indent>[ \t]*)(?P<quote>['\"]?)shell(?P=quote):[ \t]*"
    r"(?P<value>.+?)[ \t]*$"
)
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


@dataclass(frozen=True)
class FragmentSuppression:
    """One exact embedded fragment allowed to omit synthetic module shape.

    ``codes`` names the synthetic-module rules Ruff emits at the fragment's
    first line.  The suppression applies only to that fragment location and
    only to those codes on that first line; every other diagnostic is
    reported.  A missing entry fails the gate, and an entry whose codes or
    location no longer match fails as stale.
    """

    path: str
    start_line: int
    codes: frozenset[str]
    reason: str


_FRAGMENT_REASON = (
    "the enclosing shell command owns the SPDX header and documentation, "
    "and a stdin fragment is not part of an importable package"
)
FRAGMENT_SUPPRESSIONS = (
    FragmentSuppression(
        path="tools/bench_shm.sh",
        start_line=339,
        codes=frozenset({"CPY001", "D100", "INP001"}),
        reason=_FRAGMENT_REASON,
    ),
    FragmentSuppression(
        path="tools/bench_shm.sh",
        start_line=365,
        codes=frozenset({"CPY001", "D100", "INP001"}),
        reason=_FRAGMENT_REASON,
    ),
    FragmentSuppression(
        path="tools/test_csharp_static.sh",
        start_line=39,
        codes=frozenset({"CPY001", "D100", "INP001"}),
        reason=_FRAGMENT_REASON,
    ),
    FragmentSuppression(
        path=".github/workflows/ci.yml",
        start_line=287,
        codes=frozenset({"CPY001", "D100"}),
        reason=_FRAGMENT_REASON,
    ),
    FragmentSuppression(
        path=".github/workflows/ci.yml",
        start_line=331,
        codes=frozenset({"CPY001", "D100"}),
        reason=_FRAGMENT_REASON,
    ),
    FragmentSuppression(
        path=".github/workflows/ci.yml",
        start_line=764,
        codes=frozenset({"CPY001", "D100", "INP001"}),
        reason=_FRAGMENT_REASON,
    ),
    FragmentSuppression(
        path=".github/workflows/ci.yml",
        start_line=863,
        codes=frozenset({"CPY001", "D100", "INP001"}),
        reason=_FRAGMENT_REASON,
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


@dataclass(frozen=True)
class BlockRequest:
    """One YAML block scalar to scan for embedded Python."""

    lines: list[str]
    path: str
    index: int
    block: re.Match[str]
    cursor: WorkflowCursor
    shell: str


def _block_run_snippets(request: BlockRequest) -> tuple[list[Snippet], int]:
    """Extract snippets from one YAML block scalar and return the next index."""
    run_indent = len(request.block.group("indent"))
    body_start = request.index + 1
    end = _block_end(request.lines, body_start, run_indent)
    body = request.lines[body_start:end]
    if request.block.group("value") == ">":
        if request.shell in PYTHON_SHELLS or any(
            "python" in line or "<<" in line for line in body
        ):
            msg = (
                f"{request.path}:{request.index + 1}: folded run block contains "
                "Python; use a literal | block so line numbers stay exact, or "
                "move the code to a tracked .py helper"
            )
            raise SnippetError(msg)
        return [], end
    text = _dedent_block(body)
    if request.shell in PYTHON_SHELLS:
        if not text.strip():
            return [], end
        return [
            Snippet(
                path=request.path,
                start_line=body_start + 1,
                source=text,
                context=request.cursor.context,
                kind="python",
            )
        ], end
    return extract_snippets(
        text,
        request.path,
        request.cursor.context,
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
                BlockRequest(
                    lines=lines,
                    path=path,
                    index=index,
                    block=block,
                    cursor=cursor,
                    shell=shell,
                )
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
                BlockRequest(
                    lines=lines,
                    path=path,
                    index=index,
                    block=block,
                    cursor=cursor,
                    shell=shell,
                )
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


def _host_line(snippet: Snippet, inner_line: int) -> int:
    """Map a one-based snippet line to its one-based host-file line."""
    if snippet.kind == "heredoc":
        # ``start_line`` is the heredoc opener; its body begins on the next line.
        return snippet.start_line + inner_line
    # ``argument`` lines and ``python`` blocks start at their first source line.
    return snippet.start_line + inner_line - 1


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
            f"{snippet.path}:{_host_line(snippet, line)}: python syntax error in "
            f"{snippet.kind} for {snippet.context} "
            f"(snippet at line {snippet.start_line}): {error.msg}"
        )
    return None


def _ruff_command(ruff: str) -> list[str]:
    """Build the non-mutating Ruff command for one snippet."""
    return [
        ruff,
        "check",
        "--no-cache",
        "--output-format",
        "concise",
        "--stdin-filename",
        "embedded_snippet.py",
        "-",
    ]


def _ruff_messages(output: str) -> list[str]:
    """Return the Ruff diagnostic lines from concise output."""
    return [
        line for line in output.splitlines() if line.startswith("embedded_snippet.py:")
    ]


def _message_code(message: str) -> str | None:
    """Return the Ruff rule code in one concise diagnostic."""
    match = RUFF_CODE.match(message)
    return match.group("code") if match is not None else None


def _message_line(message: str) -> int | None:
    """Return the one-based snippet line in one concise diagnostic."""
    match = RUFF_MESSAGE.match(message)
    return int(match.group("line")) if match is not None else None


def _ruff_codes(output: str) -> set[str]:
    """Return the Ruff rule codes in concise diagnostic output."""
    return {
        code
        for message in _ruff_messages(output)
        if (code := _message_code(message)) is not None
    }


def _fragment_suppression(
    snippet: Snippet,
    suppressions: tuple[FragmentSuppression, ...] = FRAGMENT_SUPPRESSIONS,
) -> FragmentSuppression | None:
    """Return the exact suppression entry for one fragment, if any."""
    return next(
        (
            entry
            for entry in suppressions
            if entry.path == snippet.path and entry.start_line == snippet.start_line
        ),
        None,
    )


def _suppressed_diagnostic(
    snippet: Snippet,
    message: str,
    suppressions: tuple[FragmentSuppression, ...] = FRAGMENT_SUPPRESSIONS,
) -> bool:
    """Return whether a message is the exact suppressed first-line diagnostic."""
    suppression = _fragment_suppression(snippet, suppressions)
    return (
        suppression is not None
        and _message_line(message) == 1
        and _message_code(message) in suppression.codes
    )


def _fragment_entry_errors(
    entry: FragmentSuppression,
    emitted: list[str],
) -> list[str]:
    """Return the errors for one suppression entry against its fragment."""
    location = f"{entry.path}:{entry.start_line}"
    failures: list[str] = []
    if not entry.reason.strip():
        failures.append(f"fragment suppression at {location} has no reason")
    unknown = entry.codes - FRAGMENT_MODULE_RULES
    if unknown:
        failures.append(
            f"fragment suppression at {location} names non-module rule(s) "
            + ", ".join(sorted(unknown))
        )
    failures.extend(
        f"fragment suppression at {location} names unused {code}"
        for code in sorted(entry.codes)
        if not any(
            _message_code(message) == code and _message_line(message) == 1
            for message in emitted
        )
    )
    return failures


def _fragment_diagnostic_errors(
    snippet: Snippet,
    emitted: list[str],
    suppression: FragmentSuppression | None,
) -> list[str]:
    """Return errors for synthetic-module diagnostics without an exact entry."""
    return [
        f"{snippet.location}: {code} is a synthetic-module diagnostic; add an "
        "exact FragmentSuppression with a reason or fix the fragment"
        for message in emitted
        if (code := _message_code(message)) in FRAGMENT_MODULE_RULES
        and _message_line(message) == 1
        and (suppression is None or code not in suppression.codes)
    ]


def fragment_suppression_errors(
    snippets: list[Snippet],
    messages: dict[tuple[str, int], list[str]],
    suppressions: tuple[FragmentSuppression, ...] = FRAGMENT_SUPPRESSIONS,
) -> list[str]:
    """Validate exact fragment suppressions against the emitted diagnostics."""
    failures: list[str] = []
    locations: dict[tuple[str, int], Snippet] = {}
    for snippet in snippets:
        key = (snippet.path, snippet.start_line)
        if key in locations:
            failures.append(
                f"{snippet.location}: multiple fragments start on this line; "
                "an exact fragment suppression is ambiguous"
            )
        locations[key] = snippet
    by_location = {(entry.path, entry.start_line): entry for entry in suppressions}
    if len(by_location) != len(suppressions):
        failures.append("fragment suppressions contain duplicate locations")
    for key, entry in by_location.items():
        if key not in locations:
            failures.append(
                f"fragment suppression at {key[0]}:{key[1]} matches no "
                "extracted fragment"
            )
            continue
        failures.extend(_fragment_entry_errors(entry, messages.get(key, [])))
    for snippet in snippets:
        key = (snippet.path, snippet.start_line)
        failures.extend(
            _fragment_diagnostic_errors(
                snippet, messages.get(key, []), by_location.get(key)
            )
        )
    return failures


def _raw_ruff_messages(snippet: Snippet, ruff: str) -> tuple[list[str], str | None]:
    """Run Ruff once and return its diagnostic lines or a failure message."""
    result = subprocess.run(  # noqa: S603 - pinned Ruff path and fixed flags
        _ruff_command(ruff),
        cwd=ROOT,
        check=False,
        capture_output=True,
        input=snippet.source.encode("utf-8"),
    )
    if result.returncode == 0:
        return [], None
    messages = _ruff_messages(result.stdout.decode("utf-8", errors="replace"))
    if result.returncode == RUFF_VIOLATIONS and messages:
        return messages, None
    detail = result.stderr.decode("utf-8", errors="replace").strip()
    return (
        [],
        f"{snippet.location}: ruff failed with exit {result.returncode}: {detail}",
    )


def _ruff_diagnostic(snippet: Snippet, message: str) -> str:
    """Translate one Ruff diagnostic into the host file's line numbering."""
    match = RUFF_MESSAGE.match(message)
    if match is None:
        return f"{snippet.location}: {message}"
    line = _host_line(snippet, int(match.group("line")))
    return (
        f"{snippet.path}:{line}:{match.group('column')} "
        f"({snippet.context}): {match.group('text')}"
    )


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


def _snippet_errors(
    snippets: list[Snippet], ruff: str
) -> tuple[list[str], dict[tuple[str, int], list[str]]]:
    """Return syntax/Ruff errors and the raw Ruff diagnostics per fragment."""
    errors: list[str] = []
    raw: dict[tuple[str, int], list[str]] = {}
    for snippet in snippets:
        message = syntax_error(snippet)
        if message is not None:
            errors.append(message)
        messages, failure = _raw_ruff_messages(snippet, ruff)
        if failure is not None:
            errors.append(failure)
            continue
        raw[(snippet.path, snippet.start_line)] = messages
        errors.extend(
            _ruff_diagnostic(snippet, message)
            for message in messages
            if not _suppressed_diagnostic(snippet, message)
        )
    return errors, raw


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
    snippet_errors, raw_diagnostics = _snippet_errors(snippets, ruff)
    errors.extend(snippet_errors)
    errors.extend(fragment_suppression_errors(snippets, raw_diagnostics))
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
        "      - name: Quoted shell\n"
        "        'shell': python\n"
        "        run: |\n"
        "          print('quoted shell')\n"
        "      - name: Multiline shell\n"
        "        shell: python\n"
        "        run: |\n"
        "          first = 1\n"
        "          print(first)\n"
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
        (29, "python", 'job "sample", step "Quoted shell"'),
        (33, "python", 'job "sample", step "Multiline shell"'),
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


def _selftest_line_mapping() -> list[str]:
    """Return every failure of the host-line mapping self-test."""
    failures: list[str] = []
    cases = (
        (
            Snippet(
                path="selftest.sh",
                start_line=9,
                source="first = 1\nsecond = 2\n",
                context="selftest",
                kind="heredoc",
            ),
            2,
            11,
        ),
        (
            Snippet(
                path="selftest.yml",
                start_line=10,
                source="first = 1\nsecond = 2\nthird = 3\n",
                context="selftest",
                kind="python",
            ),
            3,
            12,
        ),
        (
            Snippet(
                path="selftest.sh",
                start_line=20,
                source="print(1)",
                context="selftest",
                kind="argument",
            ),
            1,
            20,
        ),
    )
    for snippet, inner_line, expected in cases:
        rendered = _ruff_diagnostic(
            snippet, f"embedded_snippet.py:{inner_line}:5: E501 line too long"
        )
        needle = f"{snippet.path}:{expected}:5"
        if needle not in rendered:
            failures.append(
                f"Ruff line mapping produced {rendered!r}, expected {needle!r}"
            )
    broken_python = Snippet(
        path="selftest.yml",
        start_line=10,
        source="first = 1\nsecond = 2\ndef broken(:\n",
        context="selftest",
        kind="python",
    )
    python_error = syntax_error(broken_python)
    if python_error is None or "selftest.yml:12:" not in python_error:
        failures.append(
            f"python syntax error line mapping produced {python_error!r}, "
            "expected selftest.yml:12"
        )
    broken_heredoc = Snippet(
        path="selftest.sh",
        start_line=9,
        source="first = 1\ndef broken(:\n",
        context="selftest",
        kind="heredoc",
    )
    heredoc_error = syntax_error(broken_heredoc)
    if heredoc_error is None or "selftest.sh:11:" not in heredoc_error:
        failures.append(
            f"heredoc syntax error line mapping produced {heredoc_error!r}, "
            "expected selftest.sh:11"
        )
    return failures


def _selftest_policy() -> list[str]:
    """Return every failure of the exact fragment-suppression self-test."""
    failures: list[str] = []
    snippet = Snippet(
        path="selftest-fragment.py",
        start_line=7,
        source="value = 1\n",
        context="selftest",
        kind="argument",
    )
    first_line = "embedded_snippet.py:1:1: D100 Missing docstring in public module"
    emitted = {("selftest-fragment.py", 7): [first_line]}
    supplied = (
        FragmentSuppression(
            path="selftest-fragment.py",
            start_line=7,
            codes=frozenset({"D100"}),
            reason="fixture fragment",
        ),
    )
    if not fragment_suppression_errors([snippet], emitted, ()):
        failures.append(
            "a synthetic-module diagnostic without an exact suppression was accepted"
        )
    gaps = fragment_suppression_errors([snippet], emitted, supplied)
    if gaps:
        failures.append(f"an exact fragment suppression was rejected: {gaps}")
    if not _suppressed_diagnostic(snippet, first_line, supplied):
        failures.append("an exact first-line fragment suppression did not apply")
    second_line = "embedded_snippet.py:2:1: D100 Missing docstring in public module"
    if _suppressed_diagnostic(snippet, second_line, supplied):
        failures.append("a non-first-line synthetic-module diagnostic was suppressed")
    stale = FragmentSuppression(
        path="selftest-fragment.py",
        start_line=99,
        codes=frozenset({"D100"}),
        reason="stale fixture",
    )
    if not fragment_suppression_errors([snippet], emitted, (stale,)):
        failures.append("a stale fragment suppression was accepted")
    blank = FragmentSuppression(
        path="selftest-fragment.py",
        start_line=7,
        codes=frozenset({"D100"}),
        reason=" ",
    )
    if not any(
        "has no reason" in error
        for error in fragment_suppression_errors([snippet], emitted, (blank,))
    ):
        failures.append("a reasonless fragment suppression was accepted")
    if not any(
        "unused D100" in error
        for error in fragment_suppression_errors([snippet], {}, supplied)
    ):
        failures.append("an unused fragment suppression was accepted")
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
        + _selftest_line_mapping()
        + _selftest_policy()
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
        "heredocs, python3 -c, inline - run, shell: python, quoted shell keys, "
        "folded blocks, commented jobs/steps, quoted run keys, commented shell "
        "values, ignored text, 3.11 grammar, host line mapping, and exact "
        "fragment-suppression policy)"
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
