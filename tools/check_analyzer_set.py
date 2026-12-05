#!/usr/bin/env python3
# Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
# SPDX-License-Identifier: CPAL-1.0
"""Validate the closed analyzer set manifest.

The manifest is the canonical list of blocking tools for every tracked
language and file class, plus the deliberate exclusions and their reasons.  This
checker enumerates the tracked tree with ``git ls-files`` and fails closed on a
Git error or an empty inventory.  Every tracked file must then map to exactly
one language class, every class must name at least one blocking tool, every
named tool must be known, and every exclusion must have a non-empty reason.

A file is mapped by its exact repository path first, then by its basename, then
by a suffix.  The precedence lets a shared name such as ``Cargo.toml`` or
``CMakeLists.txt`` belong to its ecosystem class without claiming every
``.toml`` or ``.txt`` file.  Duplicate class names and duplicate selectors are
rejected, so a file can never match two classes at the same precedence level.

``--selftest`` exercises the validator with in-memory fixtures for unmapped
files, duplicate languages, empty tool lists, unknown tools, and unreasoned
exclusions.  It does not read the real manifest or the working tree.
"""

from __future__ import annotations

import argparse
import copy
import subprocess
import sys
import tomllib
from dataclasses import dataclass
from pathlib import Path
from typing import Any

ROOT = Path(__file__).resolve().parents[1]
DEFAULT_MANIFEST = ROOT / "tools/quality/analyzer-set.toml"
SCHEMA_VERSION = 1
TOP_LEVEL_KEYS = frozenset({"schema_version", "language", "exclusion"})
LANGUAGE_KEYS = frozenset({"name", "kind", "extensions", "names", "paths", "tools"})
EXCLUSION_KEYS = frozenset({"name", "reason"})
KINDS = frozenset({"code", "config", "docs", "text"})
# Every blocking tool named by the manifest.  A typo or an unapproved tool is a
# manifest error, never a silently weaker gate.
KNOWN_TOOLS = frozenset(
    {
        "actionlint",
        "asan",
        "buildifier",
        "cargo-audit",
        "cbmc",
        "check-axioms",
        "check-config",
        "check-docs",
        "check-embedded-python",
        "clang-format",
        "clang-strict",
        "clang-tidy",
        "clippy",
        "codegen-drift",
        "codeql-actions",
        "codeql-c-cpp",
        "codeql-csharp",
        "codeql-python",
        "dotnet-analyzers",
        "dotnet-format",
        "editorconfig-checker",
        "gersemi",
        "gcc-strict",
        "lake-build",
        "lake-lint",
        "lean-fmt",
        "lychee",
        "markdownlint-cli2",
        "mypy",
        "npm-audit",
        "nuget-audit",
        "pip-audit",
        "prettier",
        "reuse",
        "ruff",
        "rustdoc",
        "rustfmt",
        "shellcheck",
        "shfmt",
        "taplo",
        "typos",
        "ubsan",
        "tsan",
        "yamllint",
        "zizmor",
    }
)


@dataclass(frozen=True)
class Language:
    """One manifest language class and its file selectors."""

    name: str
    kind: str
    extensions: tuple[str, ...]
    names: tuple[str, ...]
    paths: tuple[str, ...]


class ManifestError(ValueError):
    """The manifest is malformed or the tracked inventory is unreadable."""


def tracked_files() -> list[str]:
    """Return every tracked path, failing closed on a Git or decode error."""
    try:
        result = subprocess.run(
            ["git", "ls-files", "-z"],  # noqa: S607 - git is resolved from PATH
            cwd=ROOT,
            check=False,
            capture_output=True,
        )
    except OSError as error:
        msg = f"cannot run git ls-files: {error}"
        raise ManifestError(msg) from error
    if result.returncode != 0:
        detail = result.stderr.decode("utf-8", errors="replace").strip()
        msg = f"git ls-files failed ({result.returncode}): {detail}"
        raise ManifestError(msg)
    try:
        names = result.stdout.decode("utf-8").split("\0")
    except UnicodeDecodeError as error:
        msg = f"git ls-files returned a non-UTF-8 path: {error}"
        raise ManifestError(msg) from error
    files = [name for name in names if name]
    if not files:
        msg = "git ls-files returned no tracked files"
        raise ManifestError(msg)
    return files


def _string_list(value: object, label: str, errors: list[str]) -> tuple[str, ...]:
    """Return a non-empty list of non-empty strings, recording a violation."""
    if not isinstance(value, list):
        errors.append(f"{label} must be a list of strings")
        return ()
    items: list[str] = []
    for item in value:
        if not isinstance(item, str) or not item:
            errors.append(f"{label} must contain only non-empty strings")
            return ()
        items.append(item)
    if not items:
        errors.append(f"{label} is an empty list")
    return tuple(items)


def _optional_list(value: object, label: str, errors: list[str]) -> tuple[str, ...]:
    """Return an optional selector list, accepting an absent field."""
    if value is None:
        return ()
    return _string_list(value, label, errors)


def _validate_selectors(
    name: str,
    selectors: tuple[tuple[str, ...], tuple[str, ...], tuple[str, ...]],
    seen: dict[str, str],
    errors: list[str],
) -> None:
    """Validate selector spelling and reject a selector owned twice."""
    extensions, names, paths = selectors
    label = f"language '{name}'"
    errors.extend(
        f"{label} has invalid extension '{extension}'"
        for extension in extensions
        if not extension.startswith(".") or "/" in extension
    )
    errors.extend(
        f"{label} name '{basename}' is not a basename"
        for basename in names
        if "/" in basename
    )
    errors.extend(
        f"{label} path '{path}' is not repository-relative"
        for path in paths
        if "/" not in path or path.startswith("/")
    )
    if not (extensions or names or paths):
        errors.append(f"{label} has no extensions, names, or paths")
    for selector in (*extensions, *names, *paths):
        owner = seen.get(selector)
        if owner is not None and owner != name:
            errors.append(
                f"selector '{selector}' is claimed by both '{owner}' and '{name}'"
            )
        seen[selector] = name


def _parse_language(
    entry: object,
    index: int,
    seen_names: set[str],
    seen_selectors: dict[str, str],
    errors: list[str],
) -> Language | None:
    """Parse one language entry, recording every structural violation."""
    label = f"language[{index}]"
    if not isinstance(entry, dict):
        errors.append(f"{label} must be a table")
        return None
    unknown = set(entry) - LANGUAGE_KEYS
    if unknown:
        errors.append(f"{label} has unknown keys: {sorted(unknown)}")
    name = entry.get("name")
    if not isinstance(name, str) or not name:
        errors.append(f"{label} has no name")
        return None
    label = f"language '{name}'"
    if name in seen_names:
        errors.append(f"duplicate language name '{name}'")
    seen_names.add(name)
    raw_kind = entry.get("kind")
    kind = raw_kind if isinstance(raw_kind, str) and raw_kind in KINDS else ""
    if not kind:
        errors.append(f"{label} has unknown kind {raw_kind!r}")
    tools = _string_list(entry.get("tools"), f"{label} tools", errors)
    errors.extend(
        f"{label} names unknown tool '{tool}'"
        for tool in tools
        if tool not in KNOWN_TOOLS
    )
    extensions = _optional_list(entry.get("extensions"), f"{label} extensions", errors)
    names = _optional_list(entry.get("names"), f"{label} names", errors)
    paths = _optional_list(entry.get("paths"), f"{label} paths", errors)
    selectors = (extensions, names, paths)
    _validate_selectors(name, selectors, seen_selectors, errors)
    return Language(name, kind, extensions, names, paths)


def _parse_languages(raw: object, errors: list[str]) -> list[Language]:
    """Parse and validate the language table entries."""
    if not isinstance(raw, list):
        errors.append("language must be an array of tables")
        return []
    languages: list[Language] = []
    seen_names: set[str] = set()
    seen_selectors: dict[str, str] = {}
    for index, entry in enumerate(raw):
        language = _parse_language(entry, index, seen_names, seen_selectors, errors)
        if language is not None:
            languages.append(language)
    if not languages and not errors:
        errors.append("manifest has no language entries")
    return languages


def _parse_exclusions(raw: object, errors: list[str]) -> None:
    """Validate exclusion entries and their reasons."""
    if raw is None:
        return
    if not isinstance(raw, list):
        errors.append("exclusion must be an array of tables")
        return
    seen: set[str] = set()
    for index, entry in enumerate(raw):
        label = f"exclusion[{index}]"
        if not isinstance(entry, dict):
            errors.append(f"{label} must be a table")
            continue
        unknown = set(entry) - EXCLUSION_KEYS
        if unknown:
            errors.append(f"{label} has unknown keys: {sorted(unknown)}")
        name = entry.get("name")
        if not isinstance(name, str) or not name:
            errors.append(f"{label} has no name")
            continue
        if name in seen:
            errors.append(f"duplicate exclusion name '{name}'")
        seen.add(name)
        reason = entry.get("reason")
        if not isinstance(reason, str) or not reason.strip():
            errors.append(f"exclusion '{name}' has no reason")


def _selected_language(path: str, languages: list[Language]) -> str | None:
    """Return the language selected by path, basename, or suffix precedence."""
    for language in languages:
        if path in language.paths:
            return language.name
    basename = path.rsplit("/", 1)[-1]
    for language in languages:
        if basename in language.names:
            return language.name
    for language in languages:
        if any(path.endswith(extension) for extension in language.extensions):
            return language.name
    return None


def _coverage_errors(languages: list[Language], tracked: list[str]) -> list[str]:
    """Require every tracked file to map to exactly one language."""
    errors: list[str] = []
    for path in tracked:
        language = _selected_language(path, languages)
        if language is None:
            errors.append(f"unmapped tracked file: {path}")
    return errors


def validate(manifest: object, tracked: list[str]) -> list[str]:
    """Return every manifest or coverage violation for one tracked inventory."""
    errors: list[str] = []
    if not isinstance(manifest, dict):
        return ["manifest root must be a table"]
    unknown = set(manifest) - TOP_LEVEL_KEYS
    if unknown:
        errors.append(f"manifest has unknown keys: {sorted(unknown)}")
    version = manifest.get("schema_version")
    if version != SCHEMA_VERSION:
        errors.append(f"schema_version must be {SCHEMA_VERSION}, found {version!r}")
    if "language" not in manifest:
        errors.append("manifest has no language array")
        languages: list[Language] = []
    else:
        languages = _parse_languages(manifest["language"], errors)
    _parse_exclusions(manifest.get("exclusion"), errors)
    if errors:
        return errors
    return _coverage_errors(languages, tracked)


def _selftest_fixture() -> tuple[dict[str, Any], list[str]]:
    """Return a valid fixture manifest and its tracked inventory."""
    manifest: dict[str, Any] = {
        "schema_version": 1,
        "language": [
            {
                "name": "c-cpp",
                "kind": "code",
                "extensions": [".c"],
                "tools": ["clang-tidy"],
            },
            {
                "name": "markdown",
                "kind": "docs",
                "extensions": [".md"],
                "tools": ["markdownlint-cli2"],
            },
            {
                "name": "shell",
                "kind": "code",
                "extensions": [".sh"],
                "tools": ["shellcheck"],
            },
            {
                "name": "rust",
                "kind": "code",
                "names": ["Cargo.lock"],
                "tools": ["cargo-audit"],
            },
            {
                "name": "text",
                "kind": "text",
                "names": ["LICENSE"],
                "tools": ["typos"],
            },
            {
                "name": "workflows",
                "kind": "config",
                "paths": [".github/workflows/ci.yml"],
                "tools": ["actionlint"],
            },
        ],
        "exclusion": [{"name": "cppcheck", "reason": "overlaps the pinned stack"}],
    }
    tracked = [
        "src/main.c",
        "README.md",
        "tools/run.sh",
        "Cargo.lock",
        "LICENSE",
        ".github/workflows/ci.yml",
    ]
    return manifest, tracked


def _expect_error(
    name: str,
    manifest: dict[str, Any],
    tracked: list[str],
    needle: str,
    failures: list[str],
) -> None:
    """Require one fixture to fail with the expected error text."""
    errors = validate(manifest, tracked)
    if not any(needle in error for error in errors):
        failures.append(f"{name}: expected {needle!r}, observed {errors}")


def selftest() -> int:
    """Run the in-memory validator fixtures and report their status."""
    base, tracked = _selftest_fixture()
    failures: list[str] = []

    valid_errors = validate(base, tracked)
    if valid_errors:
        failures.append(f"valid fixture rejected: {valid_errors}")

    _expect_error(
        "unmapped file",
        base,
        [*tracked, "src/extra.py"],
        "unmapped tracked file",
        failures,
    )

    duplicate = copy.deepcopy(base)
    duplicate["language"].append(
        {
            "name": "c-cpp",
            "kind": "code",
            "extensions": [".cc"],
            "tools": ["clang-tidy"],
        }
    )
    _expect_error(
        "duplicate language", duplicate, tracked, "duplicate language", failures
    )

    empty_tools = copy.deepcopy(base)
    empty_tools["language"][0]["tools"] = []
    _expect_error("empty tool list", empty_tools, tracked, "empty list", failures)

    unknown_tool = copy.deepcopy(base)
    unknown_tool["language"][0]["tools"] = ["not-a-real-tool"]
    _expect_error("unknown tool", unknown_tool, tracked, "unknown tool", failures)

    unreasoned = copy.deepcopy(base)
    unreasoned["exclusion"][0]["reason"] = "   "
    _expect_error(
        "unreasoned exclusion", unreasoned, tracked, "has no reason", failures
    )

    duplicate_selector = copy.deepcopy(base)
    duplicate_selector["language"].append(
        {
            "name": "other",
            "kind": "config",
            "extensions": [".c"],
            "tools": ["typos"],
        }
    )
    _expect_error(
        "duplicate selector",
        duplicate_selector,
        tracked,
        "is claimed by both",
        failures,
    )

    if failures:
        for failure in failures:
            print(f"analyzer-set selftest: {failure}", file=sys.stderr)
        return 1
    print(
        "analyzer-set selftest: ok (mapping, duplicate languages and selectors, "
        "empty and unknown tools, unreasoned exclusions)"
    )
    return 0


def main(argv: list[str] | None = None) -> int:
    """Validate the real manifest or run the self-test fixtures."""
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--selftest",
        action="store_true",
        help="run the validator fixtures instead of reading the manifest",
    )
    parser.add_argument(
        "--manifest",
        type=Path,
        default=DEFAULT_MANIFEST,
        help="manifest path (default: tools/quality/analyzer-set.toml)",
    )
    args = parser.parse_args(argv)
    if args.selftest:
        return selftest()
    try:
        text = args.manifest.read_text(encoding="utf-8")
        manifest = tomllib.loads(text)
        tracked = tracked_files()
    except (OSError, UnicodeDecodeError, tomllib.TOMLDecodeError) as error:
        print(
            f"analyzer-set: cannot read manifest or inventory: {error}",
            file=sys.stderr,
        )
        return 1
    except ManifestError as manifest_error:
        print(f"analyzer-set: {manifest_error}", file=sys.stderr)
        return 1
    errors = validate(manifest, tracked)
    if errors:
        for violation in errors:
            print(f"analyzer-set: {violation}", file=sys.stderr)
        return 1
    print(f"analyzer-set: {len(tracked)} tracked files covered by the closed manifest")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
