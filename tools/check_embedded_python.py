#!/usr/bin/env python3
# Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
# SPDX-License-Identifier: CPAL-1.0
"""Parse-check Python snippets embedded in tracked shell heredocs.

Ruff and mypy only inspect ``tools/*.py``, so a syntax error in a
``python3 - <<'PY'`` snippet would otherwise reach the quality gate unnoticed.
This tool extracts every ``PY`` heredoc from the tracked ``*.sh`` files,
parses the body with the CPython 3.11 grammar, and reports the shell file, the
heredoc start line, and the Python syntax error. It never executes a snippet,
never requires its runtime arguments, and never writes to the repository.
"""

from __future__ import annotations

import argparse
import ast
import re
import subprocess
import sys
from dataclasses import dataclass
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
FEATURE_VERSION = (3, 11)
PY_DELIMITER = "PY"
SELFTEST_SNIPPETS = 4
HEREDOC = re.compile(
    r"(?<!<)<<(?P<strip>-?)(?![<])[ \t]*"
    r"(?P<quote>['\"]?)(?P<word>[A-Za-z_][A-Za-z0-9_]*)(?P=quote)"
)


class SnippetError(ValueError):
    """An embedded Python heredoc is malformed or cannot be extracted."""


@dataclass(frozen=True)
class Snippet:
    """One Python heredoc extracted from a tracked shell file."""

    shell: str
    start_line: int
    source: str

    @property
    def location(self) -> str:
        """Return the shell path and the heredoc start line."""
        return f"{self.shell}:{self.start_line}"


def tracked_shell_names() -> list[str]:
    """Return every tracked shell path relative to the repository root."""
    result = subprocess.run(
        ["git", "ls-files", "-z", "*.sh"],  # noqa: S607 - git is resolved from PATH
        cwd=ROOT,
        check=True,
        capture_output=True,
    )
    names = result.stdout.decode("utf-8").split("\0")
    return [name for name in names if name]


def _advance_quote(char: str, quote: str, *, escaped: bool) -> tuple[str, bool]:
    """Return the shell quote state after consuming one character."""
    if quote == "'":
        return ("", False) if char == "'" else (quote, False)
    if quote == '"':
        if not escaped and char == '"':
            return "", False
        still_escaped = not escaped and char == "\\"
        return quote, still_escaped
    return (char, False) if char in "'\"" else ("", False)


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
        if char in "'\"":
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


def extract_snippets(text: str, shell: str) -> list[Snippet]:
    """Extract every ``PY`` heredoc body from one shell file's text.

    Other heredocs of the same command line are skipped as a block so their
    bodies cannot be mistaken for shell code.
    """
    lines = text.splitlines(keepends=True)
    snippets: list[Snippet] = []
    index = 0
    while index < len(lines):
        line = lines[index]
        starts = [
            match for match in HEREDOC.finditer(line) if _is_active(line, match.start())
        ]
        if not starts:
            index += 1
            continue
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
                msg = f"{shell}:{index + 1}: unterminated {delimiter} heredoc"
                raise SnippetError(msg)
            if delimiter == PY_DELIMITER:
                body = lines[body_start:end]
                if strip_tabs:
                    body = [text_line.lstrip("\t") for text_line in body]
                snippets.append(
                    Snippet(
                        shell=shell,
                        start_line=index + 1,
                        source="".join(body),
                    )
                )
            body_start = end + 1
        index = body_start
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
        shell_line = snippet.start_line + line
        return (
            f"{snippet.shell}:{shell_line}: python syntax error in "
            f"heredoc at line {snippet.start_line}: {error.msg}"
        )
    return None


def check_tracked_files() -> int:
    """Parse every embedded Python snippet and report the aggregate count."""
    names = tracked_shell_names()
    errors: list[str] = []
    snippet_count = 0
    for name in names:
        path = ROOT / name
        try:
            text = path.read_text(encoding="utf-8")
        except OSError as error:
            errors.append(f"{name}: {error}")
            continue
        try:
            snippets = extract_snippets(text, name)
        except SnippetError as error:
            errors.append(str(error))
            continue
        snippet_count += len(snippets)
        for snippet in snippets:
            message = syntax_error(snippet)
            if message is not None:
                errors.append(message)
    if errors:
        print("\n".join(errors), file=sys.stderr)
        print(
            f"embedded-python: {len(errors)} error(s) in {snippet_count} "
            f"snippet(s) across {len(names)} shell file(s)",
            file=sys.stderr,
        )
        return 1
    print(
        f"embedded-python: parsed {snippet_count} snippet(s) "
        f"from {len(names)} shell file(s)"
    )
    return 0


def _selftest_failures() -> list[str]:
    """Return every failure of the heredoc extractor's self-test."""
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
    )
    snippets = extract_snippets(good_shell, "selftest-good.sh")
    if len(snippets) != SELFTEST_SNIPPETS:
        failures.append(
            f"good fixture produced {len(snippets)} snippets, "
            f"expected {SELFTEST_SNIPPETS}"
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
        "cat <<EOF\n"
        "python3 - <<'PY'\n"
        "print('not scanned')\n"
        "EOF\n"
    )
    if extract_snippets(ignored_shell, "selftest-ignored.sh"):
        failures.append("ignored shell text produced a snippet")
    bad_shell = "python3 - <<'PY'\ndef broken(:\nPY\n"
    bad_snippets = extract_snippets(bad_shell, "selftest-bad.sh")
    if not bad_snippets or syntax_error(bad_snippets[0]) is None:
        failures.append("bad snippet was accepted")
    try:
        extract_snippets("python3 - <<'PY'\nprint(1)\n", "selftest-open.sh")
    except SnippetError:
        pass
    else:
        failures.append("unterminated heredoc was accepted")
    return failures


def selftest() -> int:
    """Run the heredoc extractor's offline self-test."""
    failures = _selftest_failures()
    if failures:
        for failure in failures:
            print(f"selftest: {failure}", file=sys.stderr)
        return 1
    print(
        "embedded-python selftest: ok (quoted, bare, tab-stripped, ignored, "
        "and rejected fixtures)"
    )
    return 0


def main(argv: list[str] | None = None) -> int:
    """Parse-check the tracked embedded snippets or run the self-test."""
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument(
        "--selftest",
        action="store_true",
        help="run the offline heredoc extractor self-test",
    )
    args = parser.parse_args(argv)
    if args.selftest:
        return selftest()
    failures = _selftest_failures()
    if failures:
        for failure in failures:
            print(f"embedded-python: selftest failed: {failure}", file=sys.stderr)
        return 1
    return check_tracked_files()


if __name__ == "__main__":
    raise SystemExit(main())
