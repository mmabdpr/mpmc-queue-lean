#!/usr/bin/env python3
# Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
# SPDX-License-Identifier: CPAL-1.0
"""Validate authored JSON, TOML, and MSBuild XML configuration files."""

from __future__ import annotations

import json
import subprocess
import sys
import tomllib
import xml.etree.ElementTree as ET
from pathlib import Path
from typing import Any

ROOT = Path(__file__).resolve().parents[1]
JSON_SUFFIXES = {".json"}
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


def check_json(path: Path) -> None:
    """Parse one JSON file strictly, rejecting duplicate keys and constants."""
    text = path.read_text(encoding="utf-8")
    json.loads(
        text,
        object_pairs_hook=reject_duplicates,
        parse_constant=reject_constant,
    )


def check_toml(path: Path) -> None:
    """Parse one TOML file with the standard library parser."""
    tomllib.loads(path.read_text(encoding="utf-8"))


def check_xml(path: Path) -> None:
    """Parse one tracked MSBuild XML/XML project file."""
    ET.parse(path)  # noqa: S314 - tracked project files, not untrusted XML


def main() -> int:
    """Validate every tracked configuration file and print per-type counts.

    Returns 1 after printing all violations to stderr, 0 when every tracked
    JSON, TOML, and MSBuild XML file parses.
    """
    errors: list[str] = []
    counts = {"json": 0, "toml": 0, "xml": 0}
    for path in tracked_files():
        suffix = path.suffix.lower()
        try:
            if suffix in JSON_SUFFIXES or path.name in JSON_FILENAMES:
                check_json(path)
                counts["json"] += 1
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
            errors.append(f"{path.relative_to(ROOT)}: {error}")

    if errors:
        print("\n".join(errors), file=sys.stderr)
        return 1

    print(
        "config: validated "
        f"{counts['json']} JSON, {counts['toml']} TOML, {counts['xml']} XML files"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
