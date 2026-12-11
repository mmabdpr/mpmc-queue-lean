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
(``.github/actions/**/action.yml`` and ``action.yaml``).  It scans the heredoc
opener line for ``python3 -c`` as well as the heredoc body, understands inline
``- run:`` list items, indentless or quoted ``steps:``/``jobs:`` keys, quoted
``run:`` scalars decoded with YAML's doubling and escape rules (malformed or
ambiguous quoting fails closed), both ``shell: bash`` command snippets and
direct ``shell: python`` bodies, and accepts block scalar
indentation indicators such as ``|2`` or ``>-2`` instead of silently skipping
an unrecognized header.  Each body is parsed with the CPython 3.11 grammar and
linted with the repository's own Ruff configuration (``select = ["ALL"]``,
Python 3.11, line length 88).  Every rule applies as it does to a tracked
``.py`` file.  A fragment that cannot satisfy a rule because the host owns the
module shape carries an exact first-line ``# noqa`` comment for only the codes
it emits, with a concrete reason.  A bare ``# noqa``, a ``# ruff: noqa`` or
``# flake8: noqa`` file-wide directive, ``ALL``, the self-suppressing
``RUF100`` meta code,
unknown or extra codes, a code Ruff does not emit for that fragment, and a
missing or empty reason are rejected; synthetic-module codes are accepted only
in that first-line form and are still compared with the unsuppressed
diagnostics.  There is no path, line, or digest suppression table; a new
fragment or code without that comment fails closed.  The step ``shell`` key is
resolved from the full step mapping, including the ``- shell: python``
list-item spelling.  The tool never executes a snippet, never requires its
runtime arguments, and never writes to the repository.

Workflow diagnostics name the file, job, step, and line.
"""

from __future__ import annotations

import argparse
import ast
import contextlib
import functools
import io
import re
import shutil
import subprocess
import sys
import tempfile
import tokenize
from dataclasses import dataclass, replace
from pathlib import Path
from typing import TYPE_CHECKING
from unittest import mock

if TYPE_CHECKING:
    from collections.abc import Callable

ROOT = Path(__file__).resolve().parents[1]
FEATURE_VERSION = (3, 11)
PY_DELIMITER = "PY"
SHELL_SUFFIXES = (".sh", ".bash")
SHELL_DIRECTIVE = "# shellcheck shell="
WORKFLOW_PREFIX = ".github/workflows/"
WORKFLOW_SUFFIXES = (".yml", ".yaml")
ACTION_PREFIX = ".github/actions/"
ACTION_BASENAMES = ("action.yml", "action.yaml")
PYTHON_SHELLS = frozenset({"python", "python3"})
RUFF_VIOLATIONS = 1
SELFTEST_SNIPPET_FORMS = {"shell": 5, "workflow": 9, "action": 7}
HEREDOC = re.compile(
    r"(?<!<)<<(?P<strip>-?)(?![<])[ \t]*"
    r"(?P<quote>['\"]?)(?P<word>[A-Za-z_][A-Za-z0-9_]*)(?P=quote)"
)
PYTHON_C = re.compile(r"\bpython3(?:\.\d+)?[ \t]+-c(?=[ \t]|$)")
JOB_KEY = re.compile(
    r"^  (?P<quote>['\"]?)(?P<name>[A-Za-z0-9_-]+)(?P=quote):\s*(?:#.*)?$"
)
JOBS_KEY = re.compile(r"^(?P<quote>['\"]?)jobs(?P=quote):[ \t]*(?:#.*)?$")
STEPS_KEY = re.compile(r"^(?P<quote>['\"]?)steps(?P=quote):[ \t]*(?:#.*)?$")
RUN_KEY = re.compile(
    r"^(?P<indent>[ \t]*)(?:- +)?(?P<quote>['\"]?)run(?P=quote):[ \t]*"
    r"(?P<value>[|>])(?P<header>[-+0-9]*)[ \t]*(?:#.*)?$"
)
RUN_UNSUPPORTED = re.compile(
    r"^(?P<indent>[ \t]*)(?:- +)?(?P<quote>['\"]?)run(?P=quote):[ \t]*"
    r"(?P<value>[|>].*)$"
)
RUN_HEADER = re.compile(
    r"^(?:(?P<chomp>[-+])(?P<indicator>[1-9])?"
    r"|(?P<indicator_after>[1-9])(?P<chomp_after>[-+])?)?$"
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
NOQA_DIRECTIVE = re.compile(
    r"^#[ \t]*(?:(?P<prefix>ruff|flake8)[ \t]*:[ \t]*)?noqa\b(?P<rest>.*)$",
    re.IGNORECASE,
)
NOQA_BODY = re.compile(
    r"^[ \t]*:[ \t]*(?P<codes>[A-Za-z0-9_, \t]+?)[ \t]*-[ \t]*"
    r"(?P<reason>\S.*?)[ \t]*$"
)
NOQA_CODE = re.compile(r"^[A-Z]+[0-9]{3,4}$")
# The synthetic-module diagnostics a fragment cannot avoid because the YAML or
# shell host owns the SPDX header, module docstring, and package placement.
SYNTHETIC_NOQA_CODES = frozenset({"CPY001", "D100", "INP001"})
# RUF100 reports an unused noqa directive; naming it inside a directive makes
# the directive suppress the diagnostic that would expose it.
SELF_SUPPRESSING_NOQA_CODES = frozenset({"RUF100"})
YAML_QUOTES = "\"'"
# YAML 1.2 double-quoted escape set.  Escapes the workflow syntax does not
# define are rejected instead of being passed through as shell text.
YAML_DOUBLE_ESCAPES = {
    "0": "\0",
    "a": "\a",
    "b": "\b",
    "t": "\t",
    "\t": "\t",
    "n": "\n",
    "v": "\v",
    "f": "\f",
    "r": "\r",
    "e": "\x1b",
    " ": " ",
    '"': '"',
    "/": "/",
    "\\": "\\",
    "N": "\x85",
    "_": "\xa0",
    "L": "\u2028",
    "P": "\u2029",
}
YAML_HEX_ESCAPES = {"x": 2, "u": 4, "U": 8}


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
        if not source:
            # A quoted YAML scalar that decodes through a doubled quote can
            # leave an empty shell literal.  That would parse clean and skip
            # the real Python body, so an empty argument is never accepted.
            msg = f"{line!r}: python3 -c argument has an empty Python body"
            raise SnippetError(msg)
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
        index += 1
    return snippets


def _yaml_uncommented(value: str) -> str:
    """Remove a YAML comment, which starts only at a separation ``#``."""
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
            continue
        if quote == "'":
            if char == "'":
                quote = ""
            continue
        if char in YAML_QUOTES:
            quote = char
        elif char == "#" and (index == 0 or value[index - 1] in " \t"):
            return value[:index]
    return value


def _yaml_trailer(text: str, location: str, original: str) -> None:
    """Require only separation and an optional comment after a closing quote."""
    if text and text[0] not in " \t":
        msg = f"{location}: unsupported YAML quoting in {original!r}"
        raise SnippetError(msg)
    trailer = text.strip()
    if trailer and not trailer.startswith("#"):
        msg = f"{location}: unsupported YAML scalar {original!r}"
        raise SnippetError(msg)


def _yaml_single_quoted(text: str, location: str, original: str) -> str:
    """Decode one YAML single-quoted scalar with its doubled-quote escape."""
    value: list[str] = []
    index = 1
    while index < len(text):
        char = text[index]
        if char != "'":
            value.append(char)
            index += 1
            continue
        if text.startswith("''", index):
            value.append("'")
            index += 2
            continue
        _yaml_trailer(text[index + 1 :], location, original)
        return "".join(value)
    msg = f"{location}: unterminated single-quoted YAML scalar {original!r}"
    raise SnippetError(msg)


def _yaml_hex_escape(text: str, index: int, width: int, location: str) -> str:
    r"""Decode one YAML ``\\x``, ``\\u``, or ``\\U`` escape."""
    digits = text[index + 2 : index + 2 + width]
    if len(digits) != width or any(
        digit not in "0123456789abcdefABCDEF" for digit in digits
    ):
        msg = f"{location}: malformed YAML escape in {text!r}"
        raise SnippetError(msg)
    return chr(int(digits, 16))


def _yaml_double_quoted(text: str, location: str, original: str) -> str:
    """Decode one YAML double-quoted scalar with its language escapes."""
    value: list[str] = []
    index = 1
    while index < len(text):
        char = text[index]
        if char == '"':
            _yaml_trailer(text[index + 1 :], location, original)
            return "".join(value)
        if char == "\\":
            if index + 1 >= len(text):
                break
            escaped = text[index + 1]
            if escaped in YAML_DOUBLE_ESCAPES:
                value.append(YAML_DOUBLE_ESCAPES[escaped])
                index += 2
                continue
            width = YAML_HEX_ESCAPES.get(escaped)
            if width is None:
                msg = f"{location}: unsupported YAML escape \\{escaped} in {text!r}"
                raise SnippetError(msg)
            value.append(_yaml_hex_escape(text, index, width, location))
            index += 2 + width
            continue
        value.append(char)
        index += 1
    msg = f"{location}: unterminated double-quoted YAML scalar {original!r}"
    raise SnippetError(msg)


def _decode_yaml_scalar(value: str, location: str) -> str:
    """Decode one single-line YAML scalar, rejecting unsupported forms."""
    text = _yaml_uncommented(value).strip()
    if not text:
        return ""
    if text[0] == "'":
        return _yaml_single_quoted(text, location, value.strip())
    if text[0] == '"':
        return _yaml_double_quoted(text, location, value.strip())
    return text


def _strip_yaml_scalar(value: str) -> str:
    """Decode a YAML scalar used as a key value or step name."""
    return _decode_yaml_scalar(value, "YAML scalar")


def _shell_scalar(value: str) -> str:
    """Return the normalized shell name from a YAML scalar and its comment."""
    scalar = _decode_yaml_scalar(value, "YAML shell value")
    if "\n" in scalar or "\r" in scalar:
        msg = f"YAML shell value {value!r} decodes to a line break"
        raise SnippetError(msg)
    return scalar.lower()


def _block_indicator(header: str, location: str) -> int | None:
    """Return a block scalar's explicit indentation indicator, if any."""
    match = RUN_HEADER.match(header)
    if match is None:
        msg = f"{location}: unsupported run block header {header!r}"
        raise SnippetError(msg)
    indicator = match.group("indicator") or match.group("indicator_after")
    return int(indicator) if indicator is not None else None


def _dedent_block(body: list[str], content_indent: int | None = None) -> str:
    """Remove a YAML block scalar's content indentation, preserving line count."""
    if content_indent is None:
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


def _block_end(lines: list[str], start: int, key_indent: int) -> int:
    """Return the first line index after one YAML block scalar."""
    end = start
    while end < len(lines):
        line = lines[end].rstrip("\n")
        stripped = line.strip()
        indent = len(line) - len(line.lstrip(" "))
        if stripped and indent <= key_indent:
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
        shell = SHELL_KEY.match(rest)
        if shell:
            self.shell = _shell_scalar(shell.group("value"))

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
    # A quoted YAML scalar carries the shell text without its surrounding
    # quotes.  Decoding it here keeps a quoted ``run:`` body from being
    # mistaken for an already-quoted shell argument and silently skipped.
    value = _decode_yaml_scalar(value, f"{path}:{line_number}")
    if "\n" in value or "\r" in value:
        msg = (
            f"{path}:{line_number}: inline run scalar decodes to a line break; "
            "use a block scalar so diagnostics keep exact line numbers"
        )
        raise SnippetError(msg)
    if shell in PYTHON_SHELLS:
        if not value.strip():
            return []
        return [
            Snippet(
                path=path,
                start_line=line_number,
                source=value,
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
    key_indent = request.block.start("quote")
    indicator = _block_indicator(
        request.block.group("header"), f"{request.path}:{request.index + 1}"
    )
    body_start = request.index + 1
    end = _block_end(request.lines, body_start, key_indent)
    body = request.lines[body_start:end]
    content_indent = key_indent + indicator if indicator is not None else None
    if content_indent is not None:
        for offset, body_line in enumerate(body):
            if not body_line.strip():
                continue
            indent = len(body_line) - len(body_line.lstrip(" "))
            if indent < content_indent:
                msg = (
                    f"{request.path}:{body_start + offset + 1}: run block "
                    f"content is indented {indent} spaces, less than its "
                    f"{indicator}-space indentation indicator"
                )
                raise SnippetError(msg)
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
    text = _dedent_block(body, content_indent)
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
        if block is None:
            unsupported = RUN_UNSUPPORTED.match(raw)
            if unsupported is not None:
                msg = (
                    f"{path}:{index + 1}: unsupported run block header "
                    f"{unsupported.group('value')!r}"
                )
                raise SnippetError(msg)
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
            indentless_step = indent == steps_indent and STEP_ITEM.match(raw)
            if indentless_step is None:
                in_steps = False
                index += 1
                continue
        _step_line(cursor, raw)
        shell = _effective_shell(lines, index, cursor)
        block = RUN_KEY.match(raw)
        if block is None:
            unsupported = RUN_UNSUPPORTED.match(raw)
            if unsupported is not None:
                msg = (
                    f"{path}:{index + 1}: unsupported run block header "
                    f"{unsupported.group('value')!r}"
                )
                raise SnippetError(msg)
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


def _validated_noqa_codes(
    location: str,
    raw_codes: str,
    reason: str,
    codes: list[str],
) -> tuple[list[str], str | None]:
    """Return codes or the policy error for a parsed noqa body."""
    if not reason.strip():
        return [], f"{location}: noqa has an empty reason"
    if not codes or any(not code for code in codes):
        return [], f"{location}: noqa has an empty code"
    if any(not NOQA_CODE.match(code) for code in codes):
        return [], (
            f"{location}: noqa has an invalid or unsupported code "
            f"({raw_codes.strip()!r}); 'ALL' is not allowed"
        )
    if len(set(codes)) != len(codes):
        return [], f"{location}: noqa repeats a code"
    self_suppressing = sorted(set(codes) & SELF_SUPPRESSING_NOQA_CODES)
    if self_suppressing:
        return [], (
            f"{location}: noqa names the self-suppressing meta code "
            f"{self_suppressing}; it cannot validate its own suppression"
        )
    return codes, None


def _noqa_codes(location: str, rest: str) -> tuple[list[str], str | None]:
    """Return parsed codes or the exact policy error for one noqa body."""
    body = NOQA_BODY.match(rest)
    if body is None:
        return [], f"{location}: noqa must be '# noqa: <codes> - <non-empty reason>'"
    codes = [code.strip() for code in body.group("codes").split(",")]
    return _validated_noqa_codes(
        location, body.group("codes"), body.group("reason"), codes
    )


def _noqa_placement_error(
    location: str,
    codes: list[str],
    token_line: int,
    directive: str,
    snippet: Snippet,
) -> str | None:
    """Return the policy error for a directive's placement, if any."""
    source_lines = snippet.source.splitlines()
    synthetic_line = 2 if source_lines and source_lines[0].startswith("#!") else 1
    if (
        source_lines[token_line - 1].strip() == directive
        and token_line == synthetic_line
    ):
        unexpected = sorted(set(codes) - SYNTHETIC_NOQA_CODES)
        if unexpected:
            return (
                f"{location}: first-line noqa may suppress only the "
                f"synthetic-fragment codes {sorted(SYNTHETIC_NOQA_CODES)}, "
                f"not {unexpected}"
            )
        return None
    synthetic = sorted(set(codes) & SYNTHETIC_NOQA_CODES)
    if synthetic:
        return (
            f"{location}: synthetic-fragment codes {synthetic} may be "
            "suppressed only on the first source line"
        )
    return None


def _unsuppressed_ruff_codes(
    snippet: Snippet, ruff: str
) -> tuple[set[str], str | None]:
    """Return the diagnostic codes Ruff emits after all noqa comments are blanked."""
    try:
        tokens = tokenize.generate_tokens(io.StringIO(snippet.source).readline)
        comments = [
            token
            for token in tokens
            if token.type == tokenize.COMMENT and "noqa" in token.string.lower()
        ]
    except (tokenize.TokenError, IndentationError, SyntaxError):
        return set(), None
    lines = snippet.source.splitlines(keepends=True)
    for token in comments:
        row, column = token.start[0], token.start[1]
        line = lines[row - 1]
        newline = "\n" if line.endswith("\n") else ""
        content = line[:-1] if newline else line
        lines[row - 1] = content[:column] + " " * (len(content) - column) + newline
    stripped = replace(snippet, source="".join(lines))
    messages, failure = _raw_ruff_messages(stripped, ruff)
    if failure is not None:
        return set(), failure
    codes = {
        match.group("text").split(" ", 1)[0]
        for message in messages
        if (match := RUFF_MESSAGE.match(message)) is not None
    }
    return codes, None


def _noqa_errors(snippet: Snippet, ruff: str | None = None) -> list[str]:
    """Return every noqa directive that violates the documented exemption form."""
    errors: list[str] = []
    try:
        tokens = tokenize.generate_tokens(io.StringIO(snippet.source).readline)
        comments = [
            token
            for token in tokens
            if token.type == tokenize.COMMENT and "noqa" in token.string.lower()
        ]
    except (tokenize.TokenError, IndentationError, SyntaxError):
        # A fragment that does not tokenize is already reported as a syntax
        # error; the noqa policy cannot say anything reliable about it.
        return []
    for token in comments:
        directive = NOQA_DIRECTIVE.match(token.string.strip())
        if directive is None:
            continue
        location = (
            f"{snippet.path}:{_host_line(snippet, token.start[0])} ({snippet.context})"
        )
        if directive.group("prefix"):
            spelling = directive.group("prefix").lower()
            errors.append(
                f"{location}: '# {spelling}: noqa' is a file-wide suppression; "
                "a first-line '# noqa: <codes> - <reason>' is the only exemption"
            )
            continue
        codes, body_error = _noqa_codes(location, directive.group("rest"))
        if body_error is not None:
            errors.append(body_error)
            continue
        placement_error = _noqa_placement_error(
            location,
            codes,
            token.start[0],
            token.string.strip(),
            snippet,
        )
        if placement_error is not None:
            errors.append(placement_error)
        if ruff is not None:
            emitted, failure = _unsuppressed_ruff_codes(snippet, ruff)
            if failure is not None:
                errors.append(
                    f"{location}: cannot verify noqa codes against Ruff: {failure}"
                )
                continue
            unexpected = [code for code in codes if code not in emitted]
            if unexpected:
                errors.append(
                    f"{location}: noqa code(s) {unexpected} are not emitted by "
                    f"Ruff for this fragment (unsuppressed diagnostics: "
                    f"{sorted(emitted)})"
                )
    return errors


def _snippet_errors(snippets: list[Snippet], ruff: str) -> list[str]:
    """Return syntax, noqa-policy, and Ruff errors for every extracted fragment."""
    errors: list[str] = []
    for snippet in snippets:
        message = syntax_error(snippet)
        if message is not None:
            errors.append(message)
        errors.extend(_noqa_errors(snippet, ruff))
        messages, failure = _raw_ruff_messages(snippet, ruff)
        if failure is not None:
            errors.append(failure)
            continue
        errors.extend(_ruff_diagnostic(snippet, message) for message in messages)
    return errors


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
    snippet_errors = _snippet_errors(snippets, ruff)
    errors.extend(snippet_errors)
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


def _expect(
    condition: bool,  # noqa: FBT001 - the condition is the reported value
    message: str,
    failures: list[str],
) -> None:
    """Record one self-test failure unless ``condition`` holds."""
    if not condition:
        failures.append(message)


def _captured(action: Callable[[], int]) -> tuple[int, str, str]:
    """Run ``action`` while capturing its standard output and error."""
    out = io.StringIO()
    err = io.StringIO()
    with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
        code = action()
    return code, out.getvalue(), err.getvalue()


def _rejection(check: Callable[[], object]) -> str | None:
    """Return the error message from a check that must reject its fixture."""
    try:
        check()
    except SnippetError as error:
        return str(error)
    return None


def _syntax_messages(snippets: list[Snippet]) -> list[str]:
    """Return every syntax-error message for ``snippets``."""
    return [
        message
        for snippet in snippets
        if (message := syntax_error(snippet)) is not None
    ]


def _selftest_harness(failures: list[str]) -> None:
    """Prove that the self-test expectation helper records both outcomes."""
    probes: list[str] = []
    _expect(True, "an accepted probe failed", probes)  # noqa: FBT003 - probe literal
    _expect(not probes, "the harness recorded a passing probe", failures)
    _expect(False, "a rejected probe passed", probes)  # noqa: FBT003 - probe literal
    _expect(
        probes == ["a rejected probe passed"],
        f"the harness recorded {probes!r}",
        failures,
    )
    _expect(
        _rejection(
            lambda: extract_snippets("echo ok\n", "selftest-accepted.sh", "shell")
        )
        is None,
        "the rejection helper reported a false failure",
        failures,
    )


def _selftest_shell_mixed(failures: list[str]) -> None:
    """Require an opener line with both a heredoc and python3 -c to be scanned."""
    mixed = "python3 -c 'print(\"mixed\")' <<'EOF'\nnot_python = 1\nEOF\n"
    snippets = extract_snippets(mixed, "selftest-mixed.sh", "shell")
    _expect(
        [snippet.kind for snippet in snippets] == ["argument"],
        f"heredoc opener python3 -c produced {snippets!r}, expected one "
        "argument snippet",
        failures,
    )
    body_only = "cat <<'EOF'\npython3 -c 'print(\"body\")'\nEOF\n"
    body_snippets = extract_snippets(body_only, "selftest-body.sh", "shell")
    _expect(
        not body_snippets,
        f"a non-Python heredoc body produced {body_snippets!r}, expected "
        "no shell argument snippets",
        failures,
    )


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
    _expect(
        len(snippets) == expected_shell_forms,
        f"good fixture produced {len(snippets)} snippets, expected "
        f"{expected_shell_forms}",
        failures,
    )
    for snippet in snippets:
        message = syntax_error(snippet)
        _expect(
            message is None,
            f"good snippet rejected: {message}",
            failures,
        )
    _selftest_shell_mixed(failures)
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
    _expect(
        not extract_snippets(ignored_shell, "selftest-ignored.sh", "shell"),
        "ignored shell text produced a snippet",
        failures,
    )
    bad_shell = "python3 - <<'PY'\ndef broken(:\nPY\n"
    bad_snippets = extract_snippets(bad_shell, "selftest-bad.sh", "shell")
    _expect(
        bool(bad_snippets) and syntax_error(bad_snippets[0]) is not None,
        "bad snippet was accepted",
        failures,
    )
    message = _rejection(
        lambda: extract_snippets(
            "python3 - <<'PY'\nprint(1)\n", "selftest-open.sh", "shell"
        )
    )
    _expect(message is not None, "unterminated heredoc was accepted", failures)
    for quoting in ("python3 -c print(1)\n", 'python3 -c "print(1)\n'):
        rejected = _rejection(
            functools.partial(extract_snippets, quoting, "selftest-quoting.sh", "shell")
        )
        _expect(
            rejected is not None,
            f"unparsable python3 -c was accepted: {quoting!r}",
            failures,
        )
    return failures


def _selftest_empty_python_c_body() -> list[str]:
    """Require an empty ``python3 -c`` body to be rejected, never skipped."""
    failures: list[str] = []
    control = extract_snippets(
        'python3 -c "print(1)"\n', "selftest-empty-body.sh", "shell"
    )
    _expect(
        [snippet.source for snippet in control] == ["print(1)"],
        f"non-empty python3 -c control produced {control!r}, expected print(1)",
        failures,
    )
    for line in ('python3 -c ""\n', "python3 -c ''\n"):
        rejected = False
        detail = ""
        try:
            extract_snippets(line, "selftest-empty-body.sh", "shell")
        except SnippetError as error:
            rejected = True
            detail = str(error)
        _expect(
            rejected,
            f"empty python3 -c {line!r} was accepted instead of rejected",
            failures,
        )
        _expect(
            "empty Python body" in detail,
            f"empty python3 -c {line!r} raised {detail!r}, expected an "
            "empty Python body error",
            failures,
        )
    workflow = (
        "jobs:\n"
        "  sample:\n"
        "    steps:\n"
        "      - name: Empty body\n"
        '        run: "python3 -c \\"\\""\n'
    )
    rejected = False
    detail = ""
    try:
        workflow_snippets(".github/workflows/empty-body.yml", workflow)
    except SnippetError as error:
        rejected = True
        detail = str(error)
    _expect(
        rejected,
        'quoted YAML run: "python3 -c \\"\\"" was accepted instead of rejected',
        failures,
    )
    _expect(
        "empty Python body" in detail,
        "quoted YAML empty python3 -c raised "
        f"{detail!r}, expected an empty Python body error",
        failures,
    )
    return failures


def _selftest_shell_scalars() -> list[str]:
    """Return every failure of the commented-shell-value self-test."""
    failures: list[str] = []
    for raw, expected_shell in {
        "python # trailing": "python",
        "bash -c 'echo #'": "bash -c 'echo #'",
    }.items():
        parsed_shell = _shell_scalar(raw)
        _expect(
            parsed_shell == expected_shell,
            f"shell scalar {raw!r} parsed as {parsed_shell!r}, "
            f"expected {expected_shell!r}",
            failures,
        )
    return failures


def _selftest_workflow_folded(failures: list[str]) -> None:
    """Reject folded run blocks that would hide Python snippets."""
    folded = (
        "jobs:\n"
        "  sample:\n"
        "    steps:\n"
        "      - name: Folded\n"
        "        run: >\n"
        "          python3 -c 'print(1)'\n"
    )
    message = _rejection(
        lambda: workflow_snippets(".github/workflows/folded.yml", folded)
    )
    _expect(
        message is not None,
        "folded run block containing Python was accepted",
        failures,
    )
    folded_python = (
        "jobs:\n"
        "  sample:\n"
        "    steps:\n"
        "      - name: Folded Python\n"
        "        shell: python\n"
        "        run: >\n"
        "          print(1)\n"
    )
    message = _rejection(
        lambda: workflow_snippets(".github/workflows/folded-python.yml", folded_python)
    )
    _expect(
        message is not None,
        "folded shell: python run block was accepted",
        failures,
    )


def _selftest_workflow_indicators(failures: list[str]) -> None:
    """Exercise accepted explicit-indicator run headers."""
    explicit = (
        "jobs:\n"
        "  sample:\n"
        "    steps:\n"
        "      - name: Explicit indicator\n"
        "        run: |2\n"
        "          python3 -c 'print(\"explicit\")'\n"
    )
    explicit_snippets = workflow_snippets(
        ".github/workflows/explicit-indicator.yml", explicit
    )
    parsed_explicit = [
        (snippet.start_line, snippet.kind) for snippet in explicit_snippets
    ]
    _expect(
        parsed_explicit == [(6, "argument")],
        f"explicit |2 block produced {parsed_explicit!r}, expected [(6, 'argument')]",
        failures,
    )
    explicit_messages = _syntax_messages(explicit_snippets)
    _expect(
        not explicit_messages,
        f"explicit |2 block is not valid Python: {explicit_messages}",
        failures,
    )
    inline_indicator = (
        "jobs:\n"
        "  sample:\n"
        "    steps:\n"
        "      - run: |2\n"
        "          python3 -c 'print(\"inline explicit\")'\n"
    )
    inline_indicator_snippets = workflow_snippets(
        ".github/workflows/inline-explicit-indicator.yml", inline_indicator
    )
    parsed_inline_indicator = [
        (snippet.start_line, snippet.kind) for snippet in inline_indicator_snippets
    ]
    _expect(
        parsed_inline_indicator == [(5, "argument")],
        f"inline - run: |2 block produced {parsed_inline_indicator!r}, "
        "expected [(5, 'argument')]",
        failures,
    )
    inline_messages = _syntax_messages(inline_indicator_snippets)
    _expect(
        not inline_messages,
        f"inline - run: |2 block is not valid Python: {inline_messages}",
        failures,
    )
    explicit_chomp = (
        "jobs:\n"
        "  sample:\n"
        "    steps:\n"
        "      - name: Chomp before indicator\n"
        "        run: |-2\n"
        "          python3 -c 'print(\"chomp\")'\n"
    )
    chomp_snippets = workflow_snippets(
        ".github/workflows/explicit-chomp.yml", explicit_chomp
    )
    _expect(
        [snippet.kind for snippet in chomp_snippets] == ["argument"],
        "explicit |-2 chomp-and-indicator block was not parsed",
        failures,
    )


def _selftest_workflow_blocks(failures: list[str]) -> None:
    """Exercise folded and malformed run headers."""
    folded_indicator = (
        "jobs:\n"
        "  sample:\n"
        "    steps:\n"
        "      - name: Folded indicator\n"
        "        run: >-2\n"
        "          python3 -c 'print(1)'\n"
    )
    message = _rejection(
        lambda: workflow_snippets(
            ".github/workflows/folded-indicator.yml", folded_indicator
        )
    )
    _expect(
        message is not None,
        "folded >-2 run block containing Python was accepted",
        failures,
    )
    unsupported = (
        "jobs:\n"
        "  sample:\n"
        "    steps:\n"
        "      - name: Unsupported indicator\n"
        "        run: |0\n"
        "          python3 -c 'print(1)'\n"
    )
    message = _rejection(
        lambda: workflow_snippets(
            ".github/workflows/unsupported-indicator.yml", unsupported
        )
    )
    _expect(
        message is not None,
        "unsupported run block header was silently ignored",
        failures,
    )
    shallow = (
        "jobs:\n"
        "  sample:\n"
        "    steps:\n"
        "      - name: Shallow indicator\n"
        "        run: |2\n"
        "         python3 -c 'print(1)'\n"
    )
    message = _rejection(
        lambda: workflow_snippets(".github/workflows/shallow-indicator.yml", shallow)
    )
    _expect(
        message is not None,
        "block content shallower than its indicator was accepted",
        failures,
    )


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
    _expect(
        len(snippets) == SELFTEST_SNIPPET_FORMS["workflow"],
        f"workflow fixture produced {len(snippets)} snippets, expected "
        f"{SELFTEST_SNIPPET_FORMS['workflow']}",
        failures,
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
    _expect(
        kinds == expected,
        f"workflow fixture produced {kinds!r}, expected {expected!r}",
        failures,
    )
    for snippet in snippets:
        message = syntax_error(snippet)
        _expect(
            message is None,
            f"valid workflow snippet rejected: {snippet.location}: {message}",
            failures,
        )
    failures.extend(_selftest_shell_scalars())
    _selftest_workflow_folded(failures)
    _selftest_workflow_indicators(failures)
    _selftest_workflow_blocks(failures)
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
    _expect(
        message is not None and 'step "Broken step"' in message,
        "broken workflow snippet did not report its job and step",
        failures,
    )
    newer = "type Alias = int\n"
    snippet = Snippet(
        path="selftest.py",
        start_line=1,
        source=newer,
        context="selftest",
        kind="argument",
    )
    _expect(
        syntax_error(snippet) is not None,
        "Python 3.12 type statement was accepted by the 3.11 gate",
        failures,
    )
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
    _expect(
        len(snippets) == SELFTEST_SNIPPET_FORMS["action"],
        f"action fixture produced {len(snippets)} snippets, expected "
        f"{SELFTEST_SNIPPET_FORMS['action']}",
        failures,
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
    _expect(
        kinds == expected,
        f"action fixture produced {kinds!r}, expected {expected!r}",
        failures,
    )
    for snippet in snippets:
        message = syntax_error(snippet)
        _expect(
            message is None,
            f"valid action snippet rejected: {snippet.location}: {message}",
            failures,
        )
    indentless = (
        "name: Selftest\n"
        "runs:\n"
        "  using: composite\n"
        "  steps:\n"
        "  - run: python3 -c 'print(\"indentless\")'\n"
        "  - name: Second\n"
        "    run: |\n"
        "      python3 -c 'print(\"indentless block\")'\n"
    )
    indentless_snippets = action_snippets(
        ".github/actions/selftest-indentless/action.yml", indentless
    )
    indentless_kinds = [
        (snippet.start_line, snippet.kind, snippet.context)
        for snippet in indentless_snippets
    ]
    expected_indentless = [
        (5, "argument", 'job "composite action", step "<unnamed step>"'),
        (8, "argument", 'job "composite action", step "Second"'),
    ]
    _expect(
        indentless_kinds == expected_indentless,
        f"indentless steps produced {indentless_kinds!r}, expected "
        f"{expected_indentless!r}",
        failures,
    )
    sibling = (
        "name: Selftest\n"
        "runs:\n"
        "  using: composite\n"
        "  steps:\n"
        "  - run: python3 -c 'print(\"indentless\")'\n"
        "  outputs:\n"
        "    run: |\n"
        "      python3 -c 'print(\"not a step\")'\n"
    )
    sibling_kinds = [
        (snippet.start_line, snippet.kind)
        for snippet in action_snippets(
            ".github/actions/selftest-sibling/action.yml", sibling
        )
    ]
    _expect(
        sibling_kinds == [(5, "argument")],
        f"indentless steps sibling key produced {sibling_kinds!r}, "
        "expected [(5, 'argument')]",
        failures,
    )
    _expect(
        tracked_action_names(
            [
                ".github/actions/selftest/action.yml",
                ".github/actions/selftest/action.yaml",
                ".github/actions/selftest/README.md",
                ".github/workflows/action.yml",
            ]
        )
        == [
            ".github/actions/selftest/action.yml",
            ".github/actions/selftest/action.yaml",
        ],
        "composite-action file selection is incorrect",
        failures,
    )
    return failures


def _selftest_quoted_yaml_forms() -> list[str]:
    """Exercise quoted keys, quoted scalars, and fail-closed YAML quoting."""
    failures: list[str] = []
    workflow = (
        "'jobs':\n"
        "  sample:\n"
        "    'steps':\n"
        "      - name: Quoted steps\n"
        "        'run': 'python3 -c \"print(1)\"'\n"
        "      - name: Escaped double quote\n"
        '        run: "python3 -c \\"print(2)\\""\n'
        "      - name: Doubled single quote\n"
        "        run: 'python3 -c ''print(3)'''\n"
        "      - name: Quoted shell\n"
        '        shell: "python3"\n'
        "        run: \"print('escaped shell')\"\n"
    )
    workflow_found = workflow_snippets(".github/workflows/quoted.yml", workflow)
    workflow_kinds = [(snippet.start_line, snippet.kind) for snippet in workflow_found]
    expected_workflow = [
        (5, "argument"),
        (7, "argument"),
        (9, "argument"),
        (12, "python"),
    ]
    _expect(
        workflow_kinds == expected_workflow,
        f"quoted workflow keys and scalars produced {workflow_kinds!r}, "
        f"expected {expected_workflow!r}",
        failures,
    )
    workflow_sources = [snippet.source for snippet in workflow_found]
    expected_sources = ["print(1)", "print(2)", "print(3)", "print('escaped shell')"]
    _expect(
        workflow_sources == expected_sources,
        f"quoted workflow scalars decoded to {workflow_sources!r}, "
        f"expected {expected_sources!r}",
        failures,
    )
    for snippet in workflow_found:
        message = syntax_error(snippet)
        _expect(
            message is None,
            f"quoted workflow snippet rejected: {snippet.location}: {message}",
            failures,
        )
    bad_prefix = "jobs:\n  sample:\n    steps:\n      - name: Bad quoting\n"
    for label, body in (
        ("unterminated double quote", '        run: "print(1)\n'),
        ("adjacent quoting", "        run: 'python3 -c 'print(1)''\n"),
        ("scalar text after the closing quote", '        run: "print(1)" extra\n'),
        (
            "escaped line break in an inline scalar",
            '        run: "print(1)\\nprint(2)"\n',
        ),
    ):
        message = _rejection(
            functools.partial(
                workflow_snippets,
                ".github/workflows/bad-quoting.yml",
                bad_prefix + body,
            )
        )
        _expect(
            message is not None,
            f"{label} was accepted instead of failing closed",
            failures,
        )
    action = (
        "name: Quoted action\n"
        "runs:\n"
        "  using: composite\n"
        '  "steps":\n'
        "    - name: Quoted steps\n"
        "      run: 'python3 -c \"print(2)\"'\n"
        "    - name: Escaped double quote\n"
        '      run: "python3 -c \\"print(4)\\""\n'
        "    - name: Doubled single quote\n"
        "      run: 'python3 -c ''print(5)'''\n"
        "    - name: Quoted python shell\n"
        "      shell: 'python'\n"
        "      run: 'print(\"quoted python\")'\n"
        "    - name: Double-quoted python shell\n"
        '      shell: "python3"\n'
        "      run: \"print('double shell')\"\n"
    )
    action_found = action_snippets(".github/actions/quoted/action.yml", action)
    action_kinds = [(snippet.start_line, snippet.kind) for snippet in action_found]
    expected_action = [
        (6, "argument"),
        (8, "argument"),
        (10, "argument"),
        (13, "python"),
        (16, "python"),
    ]
    _expect(
        action_kinds == expected_action,
        f"quoted composite-action keys and scalars produced {action_kinds!r}, "
        f"expected {expected_action!r}",
        failures,
    )
    for snippet in action_found:
        message = syntax_error(snippet)
        _expect(
            message is None,
            f"quoted YAML snippet rejected: {snippet.location}: {message}",
            failures,
        )
    bad_action = (
        "name: Bad action\n"
        "runs:\n"
        "  using: composite\n"
        "  steps:\n"
        "    - name: Bad quoting\n"
        "      run: 'python3 -c 'print(1)''\n"
    )
    message = _rejection(
        lambda: action_snippets(".github/actions/bad-quoting/action.yml", bad_action)
    )
    _expect(
        message is not None,
        "adjacent quoting in a composite action was accepted",
        failures,
    )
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
        _expect(
            needle in rendered,
            f"Ruff line mapping produced {rendered!r}, expected {needle!r}",
            failures,
        )
    broken_python = Snippet(
        path="selftest.yml",
        start_line=10,
        source="first = 1\nsecond = 2\ndef broken(:\n",
        context="selftest",
        kind="python",
    )
    python_error = syntax_error(broken_python)
    _expect(
        python_error is not None and "selftest.yml:12:" in python_error,
        f"python syntax error line mapping produced {python_error!r}, "
        "expected selftest.yml:12",
        failures,
    )
    broken_heredoc = Snippet(
        path="selftest.sh",
        start_line=9,
        source="first = 1\ndef broken(:\n",
        context="selftest",
        kind="heredoc",
    )
    heredoc_error = syntax_error(broken_heredoc)
    _expect(
        heredoc_error is not None and "selftest.sh:11:" in heredoc_error,
        f"heredoc syntax error line mapping produced {heredoc_error!r}, "
        "expected selftest.sh:11",
        failures,
    )
    return failures


def _f821_host_line(
    snippet: Snippet, ruff: str, expected_line: int, label: str
) -> str | None:
    """Return a failure unless a snippet yields F821 at the expected host line."""
    messages, failure = _raw_ruff_messages(snippet, ruff)
    if failure is not None:
        return failure
    f821 = [
        message
        for message in messages
        if (match := RUFF_MESSAGE.match(message)) is not None
        and match.group("text").startswith("F821")
    ]
    if not f821:
        return f"{label} produced no F821 diagnostic: {messages}"
    formatted = _ruff_diagnostic(snippet, f821[0])
    if f":{expected_line}:" not in formatted:
        return (
            f"{label} F821 mapped to {formatted!r}, expected host line {expected_line}"
        )
    return None


def _selftest_shell_first() -> list[str]:
    """Return every failure of the shell-first workflow and action fixtures."""
    ruff = shutil.which("ruff")
    if ruff is None:
        return ["Ruff is required for the shell-first step self-test"]
    failures: list[str] = []
    workflow = (
        "name: shell-first\n"
        "on: push\n"
        "jobs:\n"
        "  probe:\n"
        "    runs-on: ubuntu-latest\n"
        "    steps:\n"
        "      - shell: python\n"
        "        run: |\n"
        "          first = 1\n"
        "          print(undefined_name)\n"
        "\n"
        "      - shell: bash\n"
        "        run: |\n"
        "          python3 - <<'PY'\n"
        "          print('heredoc')\n"
        "          PY\n"
    )
    snippets = workflow_snippets("selftest-shell-first.yml", workflow)
    python = [snippet for snippet in snippets if snippet.kind == "python"]
    heredocs = [snippet for snippet in snippets if snippet.kind == "heredoc"]
    _expect(
        len(python) == 1,
        f"shell-first workflow extracted {len(python)} python snippets, expected 1",
        failures,
    )
    python_failure = (
        _f821_host_line(python[0], ruff, 10, "shell-first workflow")
        if python
        else "shell-first workflow extracted no python snippet"
    )
    _expect(
        python_failure is None,
        python_failure or "",
        failures,
    )
    _expect(
        len(heredocs) == 1 and "print('heredoc')" in heredocs[0].source,
        f"shell-first bash heredoc extracted {heredocs!r}, expected one "
        "heredoc with the fixture body",
        failures,
    )
    action = (
        "name: shell-first-action\n"
        "description: selftest\n"
        "runs:\n"
        "  using: composite\n"
        "  steps:\n"
        "    - shell: python\n"
        "      run: |\n"
        "        first = 1\n"
        "        print(undefined_name)\n"
    )
    action_python = action_snippets("selftest-shell-first-action.yml", action)
    _expect(
        len(action_python) == 1,
        f"shell-first action extracted {len(action_python)} snippets, expected 1",
        failures,
    )
    action_failure = (
        _f821_host_line(action_python[0], ruff, 9, "shell-first action")
        if action_python
        else "shell-first action extracted no python snippet"
    )
    _expect(
        action_failure is None,
        action_failure or "",
        failures,
    )
    return failures


def _noqa_violations(source: str, ruff: str | None = None) -> list[str]:
    """Return the noqa-policy errors for one synthetic fragment."""
    return _noqa_errors(
        Snippet(
            path="selftest-noqa.py",
            start_line=1,
            source=source,
            context="selftest",
            kind="heredoc",
        ),
        ruff,
    )


def _selftest_noqa_rejections(ruff: str) -> list[str]:
    """Return failures for every noqa form the policy must reject."""
    failures: list[str] = []
    rejected = (
        ("bare noqa", "# noqa\nX = 1\n", "must be"),
        ("ruff file-wide noqa", "# ruff: noqa\nX = 1\n", "file-wide"),
        ("flake8 file-wide noqa", "# flake8: noqa\nX = 1\n", "file-wide"),
        ("ALL code", "# noqa: ALL - reason\nX = 1\n", "unsupported code"),
        ("unknown code", "# noqa: XYZZY - reason\nX = 1\n", "unsupported code"),
        (
            "well-formed unknown code",
            "X = 1  # noqa: XYZ123 - reason\n",
            "not emitted by Ruff",
        ),
        (
            "unused allowed synthetic code",
            '# noqa: D100 - reason\n"""module docstring"""\nX = 1\n',
            "not emitted by Ruff",
        ),
        (
            "self-suppressing meta code",
            "# noqa: RUF100 - reason\nX = 1\n",
            "self-suppressing meta code",
        ),
        (
            "extra first-line code",
            "# noqa: CPY001, T201 - reason\nX = 1\n",
            "first-line noqa may suppress only",
        ),
        ("missing reason", "# noqa: CPY001, D100, INP001\nX = 1\n", "must be"),
        ("empty reason", "# noqa: CPY001 - \nX = 1\n", "must be"),
        (
            "synthetic code below the first line",
            "X = 1\n# noqa: CPY001 - reason\n",
            "only on the first source line",
        ),
    )
    for name, source, needle in rejected:
        errors = _noqa_violations(source, ruff)
        _expect(
            any(needle in error for error in errors),
            f"{name} produced {errors!r}, expected an error containing {needle!r}",
            failures,
        )
    flake8_source = "# flake8: noqa\nX = 1\n"
    messages, failure = _raw_ruff_messages(
        Snippet(
            path="selftest-noqa.py",
            start_line=1,
            source=flake8_source,
            context="selftest",
            kind="heredoc",
        ),
        ruff,
    )
    codes = (
        {
            match.group("text").split(" ", 1)[0]
            for message in messages
            if (match := RUFF_MESSAGE.match(message)) is not None
        }
        if failure is None
        else set()
    )
    leaked = sorted(codes & SYNTHETIC_NOQA_CODES)
    _expect(
        failure is None,
        f"pinned Ruff could not evaluate '# flake8: noqa': {failure}",
        failures,
    )
    _expect(
        not leaked,
        "pinned Ruff did not treat '# flake8: noqa' as a file-wide "
        f"suppression: {sorted(codes)}",
        failures,
    )
    return failures


def _selftest_noqa_acceptance(ruff: str) -> list[str]:
    """Return failures for every noqa form the policy must accept."""
    failures: list[str] = []
    accepted = (
        ("line-local code", "print(1)  # noqa: T201 - reports to stdout\n"),
        ("shebang first line", "#!/usr/bin/env python3\n# noqa: D100 - reason\n"),
        ("first-line subset", "# noqa: CPY001, D100, INP001 - reason\nX = 1\n"),
    )
    for name, source in accepted:
        errors = _noqa_violations(source, ruff)
        _expect(not errors, f"{name} was rejected: {errors}", failures)
    return failures


def _selftest_noqa_policy() -> list[str]:
    """Return every failure of the exact noqa-policy self-test."""
    ruff = shutil.which("ruff")
    if ruff is None:
        return ["Ruff is required for the noqa-policy self-test"]
    failures: list[str] = []
    bare = Snippet(
        path="selftest-fragment.py",
        start_line=1,
        source="X = 1\n",
        context="selftest",
        kind="heredoc",
    )
    messages, failure = _raw_ruff_messages(bare, ruff)
    observed = (
        {
            match.group("text").split(" ", 1)[0]
            for message in messages
            if (match := RUFF_MESSAGE.match(message)) is not None
        }
        if failure is None
        else set()
    )
    expected = {"CPY001", "D100", "INP001"}
    _expect(
        failure is None,
        f"pinned Ruff failed the noqa-policy probe: {failure}",
        failures,
    )
    _expect(
        observed == expected,
        f"a fragment without noqa produced {sorted(observed)!r}, expected "
        f"{sorted(expected)!r}",
        failures,
    )
    noqa = (
        "# noqa: CPY001, D100, INP001 - synthetic fragment: the host owns "
        "the SPDX header, docstring, and package placement"
    )
    suppressed = Snippet(
        path="selftest-fragment.py",
        start_line=1,
        source=f"{noqa}\nX = 1\n",
        context="selftest",
        kind="heredoc",
    )
    messages, failure = _raw_ruff_messages(suppressed, ruff)
    _expect(failure is None, failure or "", failures)
    _expect(
        not messages,
        "an exact first-line noqa did not suppress the synthetic-module "
        f"diagnostics: {messages}",
        failures,
    )
    failures.extend(_selftest_noqa_rejections(ruff))
    failures.extend(_selftest_noqa_acceptance(ruff))
    return failures


def _selftest_git_and_selection() -> list[str]:
    """Exercise Git failures, tracked-file selection, and input reads."""
    failures: list[str] = []
    names = tracked_names()
    _expect(
        bool(names) and all(names),
        "git ls-files returned no usable names",
        failures,
    )
    with mock.patch.object(subprocess, "run", side_effect=OSError("probe")):
        message = _rejection(lambda: _run_git(["ls-files"]))
    _expect(
        message is not None and "cannot run git" in message,
        f"a missing Git executable produced {message!r}",
        failures,
    )
    with mock.patch.object(
        subprocess,
        "run",
        return_value=mock.Mock(returncode=1, stderr=b"probe failure"),
    ):
        message = _rejection(lambda: _run_git(["ls-files"]))
    _expect(
        message is not None and "failed (1): probe failure" in message,
        f"a failed Git command produced {message!r}",
        failures,
    )
    with tempfile.TemporaryDirectory() as directory:
        base = Path(directory)
        shell = base / "selftest.sh"
        shell.write_text("echo shell\n", encoding="utf-8")
        directive = base / "selftest-input"
        directive.write_text("# shellcheck shell=bash\necho input\n", encoding="utf-8")
        plain = base / "selftest.txt"
        plain.write_text("plain\n", encoding="utf-8")
        binary = base / "selftest-binary"
        binary.write_bytes(b"\xff\xfe\n")
        _expect(
            not _is_shell_input(str(shell)),
            "_is_shell_input accepted a suffixed shell path",
            failures,
        )
        _expect(
            _is_shell_input(str(directive)),
            "_is_shell_input rejected a sourced shell input",
            failures,
        )
        _expect(
            not _is_shell_input(str(plain)),
            "_is_shell_input accepted an ordinary file",
            failures,
        )
        _expect(
            not _is_shell_input(str(binary)),
            "_is_shell_input accepted undecodable bytes",
            failures,
        )
        message = _rejection(lambda: _is_shell_input(str(base / "selftest-missing")))
        _expect(
            message is not None and "cannot read" in message,
            f"_is_shell_input ignored a missing file: {message!r}",
            failures,
        )
        selected = tracked_shell_names([str(shell), str(directive), str(plain)])
        _expect(
            selected == [str(shell), str(directive)],
            f"tracked_shell_names selected {selected!r}",
            failures,
        )
    workflows = tracked_workflow_names(
        [
            ".github/workflows/a.yml",
            ".github/workflows/b.yaml",
            ".github/actions/action.yml",
            "docs/c.yml",
        ]
    )
    _expect(
        workflows == [".github/workflows/a.yml", ".github/workflows/b.yaml"],
        f"tracked_workflow_names selected {workflows!r}",
        failures,
    )
    return failures


def _selftest_quote_and_comment_parsing() -> list[str]:
    """Exercise shell quote state, activity, and literal readers."""
    failures: list[str] = []
    transitions = (
        ("'", "'", ("", False)),
        ("x", "'", ("'", False)),
        ('"', '"', ("", False)),
        ("\\", '"', ('"', True)),
        ("x", '"', ('"', False)),
        ('"', "", ('"', False)),
        ("x", "", ("", False)),
    )
    for char, quote, expected in transitions:
        observed = _advance_quote(char, quote, escaped=False)
        _expect(
            observed == expected,
            f"_advance_quote({char!r}, {quote!r}) produced {observed!r}, "
            f"expected {expected!r}",
            failures,
        )
    escaped = _advance_quote("x", '"', escaped=True)
    _expect(
        escaped == ('"', False),
        f"_advance_quote lost the escaped state: {escaped!r}",
        failures,
    )
    checks = (
        (_is_active("echo # comment", 5), "an unquoted word was inactive"),
        (not _is_active("echo # comment", 6), "a comment was active"),
        (_is_active("echo '# x' y", 12), "a quoted hash was a comment"),
        (not _is_active('echo "unterminated', 6), "an unterminated quote was active"),
        (_is_active("echo x", 9), "the end-of-line fallback was inactive"),
        (not _is_active("echo 'x", 7), "an unterminated trailing quote was active"),
        (_is_active("echo a#b", 7), "an embedded hash was a comment"),
        (not _is_active("; # comment", 4), "a separated comment was active"),
    )
    for condition, label in checks:
        _expect(condition, label, failures)
    _expect(
        _read_single_quoted("'abc'", 0) == ("abc", 5),
        "a single-quoted literal failed",
        failures,
    )
    _expect(
        _read_single_quoted("'it'\\''s'", 0) == ("it's", 9),
        "a single-quoted escape failed",
        failures,
    )
    _expect(
        _read_single_quoted("'abc", 0) is None,
        "an unterminated single-quoted literal was accepted",
        failures,
    )
    _expect(
        _read_double_quoted('"abc"', 0) == ("abc", 5),
        "a double-quoted literal failed",
        failures,
    )
    _expect(
        _read_double_quoted(r'"a\"b"', 0) == ('a"b', 6),
        "a double-quoted escape failed",
        failures,
    )
    _expect(
        _read_double_quoted(r'"a\qb"', 0) == (r"a\qb", 6),
        "an unknown double-quoted escape was dropped",
        failures,
    )
    _expect(
        _read_double_quoted('"unterminated', 0) is None,
        "an unterminated double-quoted literal was accepted",
        failures,
    )
    for label, line in (
        ("adjacent quoting", "\"a\"'b'"),
        ("adjacent backslash", '"a"\\b'),
        ("dollar expansion", '"$HOME"'),
        ("backtick expansion", '"`cmd`"'),
    ):
        message = _rejection(functools.partial(_read_double_quoted, line, 0))
        _expect(
            message is not None,
            f"{label} in a double-quoted literal was accepted",
            failures,
        )
    return failures


def _selftest_yaml_edges() -> list[str]:
    """Exercise YAML scalar decoding, escapes, and dedentation edges."""
    failures: list[str] = []
    valid_escapes = {
        r'"a\x41b"': "aAb",
        r'"a\u0041b"': "aAb",
        r'"a\U00000041b"': "aAb",
        r'"a\nb"': "a\nb",
        r'"a\tb"': "a\tb",
    }
    for text, expected in valid_escapes.items():
        decoded = _decode_yaml_scalar(text, "probe")
        _expect(
            decoded == expected,
            f"{text!r} decoded to {decoded!r}, expected {expected!r}",
            failures,
        )
    for text in (
        r'"a\qb"',
        r'"a\x4"',
        r'"a\xZZ"',
        '"abc\\',
        "'unterminated",
        '"unterminated',
    ):
        message = _rejection(functools.partial(_decode_yaml_scalar, text, "probe"))
        _expect(message is not None, f"{text!r} was accepted", failures)
    _expect(
        _decode_yaml_scalar(" # comment only", "probe") == "",
        "a comment-only scalar was not empty",
        failures,
    )
    message = _rejection(lambda: _shell_scalar(r'"a\nb"'))
    _expect(
        message is not None and "line break" in message,
        f"a line-breaking shell value was accepted: {message!r}",
        failures,
    )
    _expect(
        _dedent_block(["\n", " \n"]) == "\n \n",
        "an empty block was rewritten",
        failures,
    )
    _expect(
        _dedent_block(["\n", "  x\n"]) == "\nx\n",
        "a blank block line broke dedentation",
        failures,
    )
    _expect(
        _dedent_block([" x\n"], 2) == "x\n",
        "a shallow block line was not stripped",
        failures,
    )
    _expect(
        _dedent_block(["    x\n"], 2) == "  x\n",
        "a normal block line was over-stripped",
        failures,
    )
    return failures


def _selftest_block_edges() -> list[str]:
    """Exercise folded, empty, blank-line, and unsupported run blocks."""
    failures: list[str] = []
    cursor = WorkflowCursor(job="probe", step="probe")
    _expect(
        _inline_run_snippets(cursor, "probe.yml", 1, "''", "python") == [],
        "an empty inline shell: python body produced a snippet",
        failures,
    )
    cursor.start_step(4, "run: |")
    _step_line(cursor, "      name: Later")
    _expect(
        cursor.step == "Later",
        f"a late step name produced {cursor.step!r}",
        failures,
    )
    folded_plain = (
        "jobs:\n  sample:\n    steps:\n      - run: >\n          echo plain\n"
    )
    _expect(
        workflow_snippets("folded-plain.yml", folded_plain) == [],
        "a folded block without Python produced a snippet",
        failures,
    )
    empty_python = (
        "jobs:\n  sample:\n    steps:\n      - shell: python\n        run: |\n"
    )
    _expect(
        workflow_snippets("empty-python.yml", empty_python) == [],
        "an empty shell: python block produced a snippet",
        failures,
    )
    blank_indicator = (
        "jobs:\n"
        "  sample:\n"
        "    steps:\n"
        "      - run: |2\n"
        "          python3 -c 'print(1)'\n"
        "\n"
        "          python3 -c 'print(2)'\n"
    )
    blank_kinds = [
        snippet.kind
        for snippet in workflow_snippets("blank-indicator.yml", blank_indicator)
    ]
    _expect(
        blank_kinds == ["argument", "argument"],
        f"a blank line inside an explicit-indicator block produced {blank_kinds!r}",
        failures,
    )
    message = _rejection(
        lambda: workflow_snippets(
            "bad-header.yml",
            "jobs:\n  sample:\n    steps:\n      - run: |2x\n          print(1)\n",
        )
    )
    _expect(
        message is not None,
        "an unsupported workflow run header was accepted",
        failures,
    )
    message = _rejection(
        lambda: action_snippets(
            "bad-action-header.yml",
            "name: probe\nruns:\n  using: composite\n  steps:\n"
            "    - run: |2x\n        print(1)\n",
        )
    )
    _expect(
        message is not None,
        "an unsupported composite-action run header was accepted",
        failures,
    )
    return failures


def _selftest_ruff_helpers() -> list[str]:
    """Exercise Ruff failure, parsing, and host-line mapping paths."""
    ruff = shutil.which("ruff")
    if ruff is None:
        return ["Ruff is required for the Ruff helper self-test"]
    failures: list[str] = []
    clean = Snippet(
        path="selftest-clean.py",
        start_line=1,
        source=(
            "# noqa: CPY001, INP001 - reason\n"
            '"""Docstring."""\n'
            "print(1)  # noqa: T201 - reason\n"
        ),
        context="selftest",
        kind="heredoc",
    )
    messages, failure = _raw_ruff_messages(clean, ruff)
    _expect(
        failure is None and messages == [],
        f"a clean fragment produced {messages!r} or {failure!r}",
        failures,
    )
    broken = Snippet(
        path="selftest-broken.py",
        start_line=1,
        source="print(undefined_name)\n",
        context="selftest",
        kind="argument",
    )
    messages, failure = _raw_ruff_messages(broken, ruff)
    _expect(
        failure is None and any("F821" in message for message in messages),
        f"a bad fragment produced {messages!r} or {failure!r}",
        failures,
    )
    messages, failure = _raw_ruff_messages(broken, sys.executable)
    _expect(
        not messages and failure is not None and "ruff failed" in failure,
        f"a failing Ruff command produced {messages!r} or {failure!r}",
        failures,
    )
    rendered = _ruff_diagnostic(broken, "not a Ruff diagnostic")
    _expect(
        rendered.startswith(f"{broken.path}:{broken.start_line}"),
        f"a non-diagnostic message rendered as {rendered!r}",
        failures,
    )
    no_f821 = Snippet(
        path="selftest-no-f821.py",
        start_line=1,
        source="print(1)  # noqa: T201 - reason\n",
        context="selftest",
        kind="heredoc",
    )
    message = _f821_host_line(no_f821, ruff, 1, "clean probe")
    _expect(
        message is not None and "produced no F821" in message,
        f"a clean probe returned {message!r}",
        failures,
    )
    message = _f821_host_line(broken, ruff, 999, "wrong-line probe")
    _expect(
        message is not None and "expected host line 999" in message,
        f"a wrong-line probe returned {message!r}",
        failures,
    )
    message = _f821_host_line(broken, sys.executable, 1, "Ruff failure probe")
    _expect(
        message is not None and "ruff failed" in message,
        f"a Ruff failure probe returned {message!r}",
        failures,
    )
    errors = _snippet_errors([broken], sys.executable)
    _expect(
        any("ruff failed" in error for error in errors),
        f"the snippet error path produced {errors!r}",
        failures,
    )
    return failures


def _selftest_noqa_helpers() -> list[str]:
    """Exercise direct noqa policy rules and unverifiable directives."""
    ruff = shutil.which("ruff")
    if ruff is None:
        return ["Ruff is required for the noqa-helper self-test"]
    failures: list[str] = []
    codes, error = _validated_noqa_codes("probe", "CPY001", "   ", ["CPY001"])
    _expect(
        not codes and error is not None and "empty reason" in error,
        f"an empty noqa reason produced {codes!r} or {error!r}",
        failures,
    )
    codes, error = _noqa_codes("probe", ": , - reason")
    _expect(
        not codes and error is not None and "empty code" in error,
        f"an empty noqa code produced {codes!r} or {error!r}",
        failures,
    )
    codes, error = _noqa_codes("probe", ": CPY001, CPY001 - reason")
    _expect(
        not codes and error is not None and "repeats a code" in error,
        f"a repeated noqa code produced {codes!r} or {error!r}",
        failures,
    )
    codes, error = _noqa_codes("probe", ": CPY001, D100 - reason")
    _expect(
        codes == ["CPY001", "D100"] and error is None,
        f"a valid noqa body produced {codes!r} or {error!r}",
        failures,
    )
    broken = Snippet(
        path="selftest-broken.py",
        start_line=1,
        source="def broken(:\n# noqa: CPY001 - reason\n",
        context="selftest",
        kind="heredoc",
    )
    _expect(
        _noqa_errors(broken) == [],
        "a tokenize failure was reported as a noqa error",
        failures,
    )
    prose = Snippet(
        path="selftest-prose.py",
        start_line=1,
        source="X = 1  # mention noqa in prose\n",
        context="selftest",
        kind="heredoc",
    )
    _expect(
        _noqa_errors(prose) == [],
        "a prose noqa mention was treated as a directive",
        failures,
    )
    accepted = Snippet(
        path="selftest-accepted.py",
        start_line=1,
        source=("print(1)  # noqa: T201 - reason\nprint(2)  # noqa: T201 - reason\n"),
        context="selftest",
        kind="heredoc",
    )
    _expect(
        _noqa_errors(accepted) == [],
        "accepted directives were rejected without Ruff",
        failures,
    )
    errors = _noqa_errors(accepted, sys.executable)
    _expect(
        any("cannot verify noqa codes" in error for error in errors),
        f"an unverifiable directive produced {errors!r}",
        failures,
    )
    unsuppressed, failure = _unsuppressed_ruff_codes(broken, ruff)
    _expect(
        unsuppressed == set() and failure is None,
        f"a tokenize failure produced {unsuppressed!r} or {failure!r}",
        failures,
    )
    unsuppressed, failure = _unsuppressed_ruff_codes(accepted, sys.executable)
    _expect(
        unsuppressed == set() and failure is not None and "ruff failed" in failure,
        f"a Ruff failure produced {unsuppressed!r} or {failure!r}",
        failures,
    )
    return failures


def _selftest_files_and_check() -> list[str]:
    """Exercise file readers, collection errors, and the tracked-file gate."""
    failures: list[str] = []
    module = sys.modules[__name__]
    with tempfile.TemporaryDirectory() as directory:
        base = Path(directory)
        readable = base / "selftest-read.txt"
        readable.write_text("text\n", encoding="utf-8")
        _expect(
            _read_text(readable) == "text\n",
            "_read_text lost a valid file",
            failures,
        )
        _expect(
            _read_text(base / "selftest-missing.txt") is None,
            "_read_text returned content for a missing file",
            failures,
        )
        binary = base / "selftest-binary.bin"
        binary.write_bytes(b"\xff\xfe")
        _expect(
            _read_text(binary) is None,
            "_read_text decoded a non-UTF-8 file",
            failures,
        )
        heredoc_prefix = "python3 - <<'PY'\n"
        noqa_line = "# noqa: CPY001, D100, INP001 - selftest fragment\n"
        shell = base / "selftest.sh"
        shell.write_text(
            f"{heredoc_prefix}{noqa_line}print(1)  # noqa: T201 - reason\nPY\n",
            encoding="utf-8",
        )
        syntax_shell = base / "selftest-syntax.sh"
        syntax_shell.write_text(f"{heredoc_prefix}def broken(:\nPY\n", encoding="utf-8")
        unterminated_shell = base / "selftest-open.sh"
        unterminated_shell.write_text(heredoc_prefix, encoding="utf-8")
        workflow = base / "selftest-workflow.yml"
        workflow.write_text(
            "jobs:\n"
            "  sample:\n"
            "    steps:\n"
            "      - run: |\n"
            "          python3 - <<'PY'\n"
            "          # noqa: CPY001, D100, INP001 - selftest fragment\n"
            "          print(1)  # noqa: T201 - reason\n"
            "          PY\n",
            encoding="utf-8",
        )
        bad_workflow = base / "selftest-bad-workflow.yml"
        bad_workflow.write_text(
            "jobs:\n  sample:\n    steps:\n      - run: |2x\n          print(1)\n",
            encoding="utf-8",
        )
        action = base / "selftest-action.yml"
        action.write_text(
            "name: probe\n"
            "runs:\n"
            "  using: composite\n"
            "  steps:\n"
            "    - run: |\n"
            "        python3 - <<'PY'\n"
            "        # noqa: CPY001, D100, INP001 - selftest fragment\n"
            "        print(1)  # noqa: T201 - reason\n"
            "        PY\n",
            encoding="utf-8",
        )
        bad_action = base / "selftest-bad-action.yml"
        bad_action.write_text(
            "name: probe\nruns:\n  using: composite\n  steps:\n"
            "    - run: |2x\n        print(1)\n",
            encoding="utf-8",
        )
        missing = base / "selftest-missing.txt"
        snippets, errors = _collect_snippets(
            [str(shell), str(missing), str(unterminated_shell)],
            [str(workflow), str(missing), str(bad_workflow)],
            [str(action), str(missing), str(bad_action)],
        )
        kinds = [snippet.kind for snippet in snippets]
        _expect(
            kinds == ["heredoc", "heredoc", "heredoc"],
            f"collection produced {kinds!r}",
            failures,
        )
        expected_errors = 6
        _expect(
            len(errors) == expected_errors,
            f"collection produced {len(errors)} errors: {errors!r}",
            failures,
        )
        with (
            mock.patch.object(module, "tracked_shell_names", return_value=[str(shell)]),
            mock.patch.object(
                module, "tracked_workflow_names", return_value=[str(workflow)]
            ),
            mock.patch.object(
                module, "tracked_action_names", return_value=[str(action)]
            ),
        ):
            code, out, err = _captured(check_tracked_files)
        _expect(
            code == 0 and "parsed and linted 3 snippet(s)" in out,
            f"the tracked-file success path produced {code}, {out!r}, {err!r}",
            failures,
        )
        with (
            mock.patch.object(
                module, "tracked_shell_names", return_value=[str(syntax_shell)]
            ),
            mock.patch.object(
                module, "tracked_workflow_names", return_value=[str(workflow)]
            ),
            mock.patch.object(
                module, "tracked_action_names", return_value=[str(action)]
            ),
        ):
            code, _, err = _captured(check_tracked_files)
        _expect(
            code == 1 and "python syntax error" in err,
            f"the tracked-file failure path produced {code}, {err!r}",
            failures,
        )
        with (
            mock.patch.object(module, "tracked_names", return_value=[]),
            mock.patch.object(module, "tracked_shell_names", return_value=[]),
            mock.patch.object(module, "tracked_workflow_names", return_value=[]),
            mock.patch.object(module, "tracked_action_names", return_value=[]),
        ):
            code, _, err = _captured(check_tracked_files)
        _expect(
            code == 1
            and "no tracked shell inputs found" in err
            and "no tracked workflow files found" in err
            and "no tracked composite actions found" in err,
            f"the missing-input path produced {code}, {err!r}",
            failures,
        )
        with (
            mock.patch.object(module, "tracked_names", return_value=[]),
            mock.patch.object(module.shutil, "which", return_value=None),
        ):
            code, _, err = _captured(check_tracked_files)
        _expect(
            code == 1 and "ruff not found" in err,
            f"the missing-Ruff path produced {code}, {err!r}",
            failures,
        )
    return failures


def _selftest_cli() -> list[str]:
    """Exercise the command-line dispatch and reporting paths."""
    failures: list[str] = []
    module = sys.modules[__name__]
    with mock.patch.object(module, "_selftest_failures", return_value=[]):
        code, out, err = _captured(lambda: main(["--selftest"]))
    _expect(
        code == 0 and "embedded-python selftest: ok" in out and not err,
        f"the --selftest dispatch produced {code}, {out!r}, {err!r}",
        failures,
    )
    with mock.patch.object(module, "_selftest_failures", return_value=["probe"]):
        code, _, err = _captured(lambda: main(["--selftest"]))
    _expect(
        code == 1 and "selftest: probe" in err,
        f"the --selftest failure path produced {code}, {err!r}",
        failures,
    )
    with (
        mock.patch.object(module, "_selftest_failures", return_value=[]),
        mock.patch.object(module, "check_tracked_files", return_value=0),
    ):
        code, out, err = _captured(lambda: main([]))
    _expect(
        code == 0 and not out and not err,
        f"the successful full run produced {code}, {out!r}, {err!r}",
        failures,
    )
    with (
        mock.patch.object(module, "_selftest_failures", return_value=[]),
        mock.patch.object(
            module, "check_tracked_files", side_effect=SnippetError("probe")
        ),
    ):
        code, _, err = _captured(lambda: main([]))
    _expect(
        code == 1 and "embedded-python: probe" in err,
        f"the tracked-file error path produced {code}, {err!r}",
        failures,
    )
    with mock.patch.object(module, "_selftest_failures", return_value=["probe"]):
        code, _, err = _captured(lambda: main([]))
    _expect(
        code == 1 and "embedded-python: selftest failed: probe" in err,
        f"the full-run self-test failure path produced {code}, {err!r}",
        failures,
    )
    return failures


def _selftest_ruff_guard() -> list[str]:
    """Require every Ruff-dependent self-test to fail closed without Ruff."""
    failures: list[str] = []
    module = sys.modules[__name__]
    with mock.patch.object(module.shutil, "which", return_value=None):
        shell_first = _selftest_shell_first()
        noqa_policy = _selftest_noqa_policy()
        ruff_helpers = _selftest_ruff_helpers()
        noqa_helpers = _selftest_noqa_helpers()
    _expect(
        shell_first == ["Ruff is required for the shell-first step self-test"],
        f"the shell-first guard produced {shell_first!r}",
        failures,
    )
    _expect(
        noqa_policy == ["Ruff is required for the noqa-policy self-test"],
        f"the noqa-policy guard produced {noqa_policy!r}",
        failures,
    )
    _expect(
        ruff_helpers == ["Ruff is required for the Ruff helper self-test"],
        f"the Ruff helper guard produced {ruff_helpers!r}",
        failures,
    )
    _expect(
        noqa_helpers == ["Ruff is required for the noqa-helper self-test"],
        f"the noqa helper guard produced {noqa_helpers!r}",
        failures,
    )
    return failures


def _selftest_failures() -> list[str]:
    """Return every failure of the embedded-Python self-test."""
    failures: list[str] = []
    _selftest_harness(failures)
    failures.extend(_selftest_shell())
    failures.extend(_selftest_empty_python_c_body())
    failures.extend(_selftest_workflow())
    failures.extend(_selftest_action())
    failures.extend(_selftest_quoted_yaml_forms())
    failures.extend(_selftest_shell_first())
    failures.extend(_selftest_line_mapping())
    failures.extend(_selftest_noqa_policy())
    failures.extend(_selftest_ruff_guard())
    failures.extend(_selftest_git_and_selection())
    failures.extend(_selftest_quote_and_comment_parsing())
    failures.extend(_selftest_yaml_edges())
    failures.extend(_selftest_block_edges())
    failures.extend(_selftest_ruff_helpers())
    failures.extend(_selftest_noqa_helpers())
    failures.extend(_selftest_files_and_check())
    failures.extend(_selftest_cli())
    return failures


def selftest() -> int:
    """Run the local extractor and noqa-policy self-test."""
    failures = _selftest_failures()
    if failures:
        for failure in failures:
            print(f"selftest: {failure}", file=sys.stderr)  # noqa: T201 - CLI output
        return 1
    print(  # noqa: T201 - CLI output
        "embedded-python selftest: ok (shell, workflow, and composite-action "
        "heredocs, opener-line python3 -c, rejected empty python3 -c bodies, "
        "inline - run, indentless steps, "
        "quoted jobs/steps keys, quoted inline scalars with doubled single "
        "quotes and double-quote escapes, rejected malformed and adjacent "
        "quoting, shell: python, shell-first "
        "steps, quoted shell keys, folded and explicit-indicator blocks, "
        "commented jobs/steps, quoted run keys, commented shell values, ignored "
        "text, 3.11 grammar, host line mapping, exact first-line synthetic noqa "
        "policy verified against Ruff diagnostics, and rejected bare, ruff and "
        "flake8 file-wide, ALL, self-suppressing, unknown, unused, extra, and "
        "unreasoned noqa directives)"
    )
    return 0


def main(argv: list[str] | None = None) -> int:
    """Parse and lint the tracked snippets or run the self-test."""
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument(
        "--selftest",
        action="store_true",
        help="run the local extractor and noqa-policy self-test",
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


# The measured gate runs this file as a script, so the import-only arc of the
# entry guard cannot be exercised; the guard line itself is covered.
if __name__ == "__main__":  # pragma: no branch
    raise SystemExit(main())
