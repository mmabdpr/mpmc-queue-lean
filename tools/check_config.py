#!/usr/bin/env python3
# Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
# SPDX-License-Identifier: CPAL-1.0
"""Validate authored JSON, JSONC, TOML, and MSBuild XML configuration files."""

from __future__ import annotations

import argparse
import json
import subprocess
import sys
import tomllib
import xml.etree.ElementTree as ET
from pathlib import Path
from typing import Any

ROOT = Path(__file__).resolve().parents[1]
JSON_SUFFIXES = {".json"}
# JSONC adds comments and trailing commas; both are removed before strict JSON
# parsing, so duplicate keys and non-finite constants are still rejected.
JSONC_SUFFIXES = {".jsonc"}
# Bazel writes a JSON lockfile whose suffix is not `.json`.
JSON_FILENAMES = {"MODULE.bazel.lock"}
TOML_SUFFIXES = {".toml"}
XML_SUFFIXES = {".csproj", ".props", ".slnx", ".targets", ".xml"}


class ConfigError(ValueError):
    """A tracked configuration file is malformed or ambiguous."""


def tracked_files() -> list[Path]:
    """Return every tracked path as an absolute path under the repository root."""
    result = subprocess.run(
        ["git", "ls-files", "-z"],  # noqa: S607 - git is resolved from PATH
        cwd=ROOT,
        check=True,
        capture_output=True,
    )
    names = result.stdout.decode("utf-8").split("\0")
    return [ROOT / name for name in names if name]


def reject_constant(value: str) -> None:
    """Reject a non-finite JSON constant such as `NaN` or `Infinity`."""
    msg = f"non-finite JSON number: {value}"
    raise ConfigError(msg)


def reject_duplicates(pairs: list[tuple[str, Any]]) -> dict[str, Any]:
    """Build a JSON object while rejecting duplicate keys."""
    result: dict[str, Any] = {}
    for key, value in pairs:
        if key in result:
            msg = f"duplicate JSON key: {key}"
            raise ConfigError(msg)
        result[key] = value
    return result


def _load_json(text: str) -> None:
    """Parse strict JSON, rejecting duplicate keys and non-finite constants."""
    json.loads(
        text,
        object_pairs_hook=reject_duplicates,
        parse_constant=reject_constant,
    )


def _blank(chars: list[str], start: int, end: int) -> None:
    """Replace characters with spaces while preserving line breaks."""
    for index in range(start, end):
        if chars[index] not in "\r\n":
            chars[index] = " "


def _comment_end(text: str, start: int) -> int:
    """Return the offset just past the block comment starting at ``start``."""
    end = text.find("*/", start)
    if end < 0:
        msg = "unterminated JSONC block comment"
        raise ConfigError(msg)
    return end + 2


def _blank_comment(chars: list[str], text: str, start: int) -> int | None:
    """Blank a comment at ``start`` and return its end offset, if any."""
    if chars[start] != "/" or start + 1 >= len(chars):
        return None
    following = chars[start + 1]
    if following == "/":
        end = start + 2
        while end < len(chars) and chars[end] not in "\r\n":
            end += 1
    elif following == "*":
        end = _comment_end(text, start + 2)
    else:
        return None
    _blank(chars, start, end)
    return end


def _strip_comments(text: str) -> str:
    """Blank JSONC comments while preserving offsets and newlines."""
    chars = list(text)
    index = 0
    in_string = False
    escaped = False
    while index < len(chars):
        char = chars[index]
        if in_string:
            if escaped:
                escaped = False
            elif char == "\\":
                escaped = True
            elif char == '"':
                in_string = False
            index += 1
            continue
        if char == '"':
            in_string = True
        else:
            comment_end = _blank_comment(chars, text, index)
            if comment_end is not None:
                index = comment_end
                continue
        index += 1
    return "".join(chars)


def _next_significant(chars: list[str], start: int) -> int:
    """Return the index of the next non-whitespace character."""
    index = start
    while index < len(chars) and chars[index] in " \t\r\n":
        index += 1
    return index


def _previous_significant(chars: list[str], start: int) -> int:
    """Return the index of the previous non-whitespace character."""
    index = start - 1
    while index >= 0 and chars[index] in " \t\r\n":
        index -= 1
    return index


def _strip_trailing_commas(text: str) -> str:
    """Blank commas that follow a value and precede a closing token."""
    chars = list(text)
    in_string = False
    escaped = False
    for index, char in enumerate(chars):
        if in_string:
            if escaped:
                escaped = False
            elif char == "\\":
                escaped = True
            elif char == '"':
                in_string = False
            continue
        if char == '"':
            in_string = True
            continue
        if char != ",":
            continue
        following = _next_significant(chars, index + 1)
        previous = _previous_significant(chars, index)
        if (
            following < len(chars)
            and chars[following] in "}]"
            and previous >= 0
            and chars[previous] not in "[{,:"
        ):
            chars[index] = " "
    return "".join(chars)


def strip_jsonc(text: str) -> str:
    """Blank JSONC comments and trailing commas, preserving line and column."""
    return _strip_trailing_commas(_strip_comments(text))


def parse_jsonc(text: str) -> None:
    """Parse JSONC after blanking its comments and trailing commas."""
    _load_json(strip_jsonc(text))


def check_json(path: Path) -> None:
    """Parse one JSON file strictly, rejecting duplicate keys and constants."""
    _load_json(path.read_text(encoding="utf-8"))


def check_jsonc(path: Path) -> None:
    """Parse one JSONC file with comments and trailing commas allowed."""
    parse_jsonc(path.read_text(encoding="utf-8"))


def check_toml(path: Path) -> None:
    """Parse one TOML file with the standard library parser."""
    tomllib.loads(path.read_text(encoding="utf-8"))


def check_xml(path: Path) -> None:
    """Parse one tracked MSBuild XML/XML project file."""
    ET.parse(path)  # noqa: S314 - tracked project files, not untrusted XML


_JSONC_VALID = """{
  // A line comment with braces {} and brackets [].
  "url": "https://example.invalid//path",
  /* A block comment
     spanning two lines. */
  "list": [1, 2, 3,],
  "object": {"key": "value",},
}
"""

_JSONC_INVALID = {
    "unterminated block comment": '{"key": /* open',
    "double comma": '{"key": 1,,}',
    "empty array element": "[,]",
    "missing object value": '{"key": ,}',
    "duplicate key": '{"key": 1, "key": 2}',
    "non-finite number": '{"key": NaN}',
}


def _selftest_failures() -> list[str]:
    """Return every failure of the JSONC parser's self-test."""
    failures: list[str] = []
    try:
        parse_jsonc(_JSONC_VALID)
        if "https://example.invalid//path" not in strip_jsonc(_JSONC_VALID):
            failures.append("comment stripping altered a JSON string")
    except ValueError as error:
        failures.append(f"valid JSONC rejected: {error}")
    for label, text in _JSONC_INVALID.items():
        try:
            parse_jsonc(text)
        except ValueError:
            continue
        failures.append(f"invalid JSONC accepted: {label}")
    return failures


def selftest() -> int:
    """Run the JSONC parser's offline self-test."""
    failures = _selftest_failures()
    if failures:
        for failure in failures:
            print(f"selftest: {failure}", file=sys.stderr)
        return 1
    print("config selftest: ok (JSONC comments, trailing commas, strict rejection)")
    return 0


def _check_file(path: Path, counts: dict[str, int]) -> str | None:
    """Validate one tracked file and return its violation, if any."""
    suffix = path.suffix.lower()
    try:
        if suffix in JSON_SUFFIXES or path.name in JSON_FILENAMES:
            check_json(path)
            counts["json"] += 1
        elif suffix in JSONC_SUFFIXES:
            check_jsonc(path)
            counts["jsonc"] += 1
        elif suffix in TOML_SUFFIXES:
            check_toml(path)
            counts["toml"] += 1
        elif suffix in XML_SUFFIXES:
            check_xml(path)
            counts["xml"] += 1
    except (
        OSError,
        ValueError,
        tomllib.TOMLDecodeError,
        ET.ParseError,
    ) as error:
        return f"{path.relative_to(ROOT)}: {error}"
    return None


def _validate_tracked_files() -> tuple[list[str], dict[str, int]]:
    """Validate every tracked input and return violations and type counts."""
    counts = {"json": 0, "jsonc": 0, "toml": 0, "xml": 0}
    errors: list[str] = []
    for path in tracked_files():
        error = _check_file(path, counts)
        if error is not None:
            errors.append(error)
    return errors, counts


def main(argv: list[str] | None = None) -> int:
    """Validate every tracked configuration file and print per-type counts.

    Returns 1 after printing all violations to stderr, 0 when every tracked
    JSON, JSONC, TOML, and MSBuild XML file parses.
    """
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument(
        "--selftest",
        action="store_true",
        help="run the offline JSONC parser self-test",
    )
    args = parser.parse_args(argv)
    if args.selftest:
        return selftest()
    failures = _selftest_failures()
    if failures:
        for failure in failures:
            print(f"config: selftest failed: {failure}", file=sys.stderr)
        return 1

    errors, counts = _validate_tracked_files()
    if errors:
        print("\n".join(errors), file=sys.stderr)
        return 1

    print(
        "config: validated "
        f"{counts['json']} JSON, {counts['jsonc']} JSONC, "
        f"{counts['toml']} TOML, {counts['xml']} XML files"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
