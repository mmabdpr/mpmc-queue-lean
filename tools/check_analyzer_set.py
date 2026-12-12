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

A file is mapped by its exact repository path first, then by a directory
prefix, then by its basename, then by a suffix.  The precedence lets a shared
name such as ``Cargo.toml`` or ``CMakeLists.txt`` belong to its ecosystem class
without claiming every ``.toml`` or ``.txt`` file, and it lets a new workflow or
composite action inherit the workflow lanes without enumerating its path.
Duplicate class names and duplicate selectors are rejected, and same-priority
prefix or extension selectors that overlap are rejected, so a file cannot
match two classes at the same precedence level.

The configured gates are part of the contract.  The full CodeQL matrix in
``.github/workflows/codeql.yml`` must contain exactly one ``include:`` list and
the approved language and build-mode pairs; each include item must contain
exactly ``language`` and ``build-mode`` once each, and any other matrix key or
include-item field is rejected.  Matrix scalars are decoded with YAML's
comment, quote, and doubling rules, so a ``#`` that is part of a scalar (for
example ``python#not-a-comment``) is not treated as a comment and cannot be
certified as the approved value.  The executable tool lanes are read from
``tools/quality.sh`` after excluding the malformed-input probe region, and the
real npm and pip audit commands must be the exact tokenized production forms
with the committed lockfile and requirements path, in a blocking context:
errexit enabled, the npm subshell a plain ``( ... )`` that closes with a bare
``)``, the pip-audit lane at top level, and no shell function or alias
shadowing either command.  A probe, a trailing shell operator, a mask, a
non-blocking wrapper, or a different requirements
file cannot substitute for a deleted production lane.  The lanes are compared
in both directions with a fixed registry that is independent of the script's
own ``required`` block: the block cannot drop a lane by deleting it from both
places, an extra lane cannot widen the set, and an unrecognized executable
command fails closed.  The Python checker scripts that the script invokes are
parsed separately.  Every configured lane must have a matching blocking tool in
the manifest; a required script lane that is missing or unmapped fails closed.

``--selftest`` exercises the validator with in-memory fixtures for unmapped
files, duplicate languages, empty tool lists, unknown tools, unreasoned
exclusions, omitted and unknown gate bindings, coordinated lane removal,
CodeQL build-mode and matrix-key mutation, adjacent-``#`` and quoted matrix
scalars, extra and repeated include-item
keys, masked and renamed audit commands, disabled errexit, wrapped and
shadowed audit lanes, probe-aware audit parsing, selector
collisions, and directory-prefix path mapping.  It does not read the real
manifest or the working tree.
"""

from __future__ import annotations

import argparse
import contextlib
import copy
import functools
import io
import json
import re
import runpy
import shlex
import subprocess
import sys
import tempfile
import tomllib
from dataclasses import dataclass, replace
from pathlib import Path
from typing import TYPE_CHECKING, Any
from unittest import mock

if TYPE_CHECKING:
    from collections.abc import Callable

ROOT = Path(__file__).resolve().parents[1]
DEFAULT_MANIFEST = ROOT / "tools/quality/analyzer-set.toml"
CODEQL_WORKFLOW = ROOT / ".github/workflows/codeql.yml"
QUALITY_SCRIPT = ROOT / "tools/quality.sh"
SCHEMA_VERSION = 1
TOP_LEVEL_KEYS = frozenset({"schema_version", "language", "exclusion"})
LANGUAGE_KEYS = frozenset(
    {"name", "kind", "extensions", "names", "paths", "prefixes", "tools"}
)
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
        "check-yaml-shell",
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
    prefixes: tuple[str, ...]
    tools: tuple[str, ...]


@dataclass(frozen=True)
class CodeQLCell:
    """One approved CodeQL matrix entry."""

    language: str
    build_mode: str


@dataclass(frozen=True)
class ConfiguredGates:
    """The analyzer lanes declared by the executable CI configuration."""

    codeql_cells: tuple[CodeQLCell, ...]
    quality_tools: tuple[str, ...]
    quality_scripts: tuple[str, ...]
    quality_invocations: tuple[str, ...] = ()
    quality_shell_scripts: tuple[str, ...] = ()

    @property
    def codeql_languages(self) -> tuple[str, ...]:
        """Return the configured CodeQL matrix languages in order."""
        return tuple(cell.language for cell in self.codeql_cells)


# The CodeQL matrix must be exactly this mapping.  A removed cell is a silent
# coverage loss, an extra cell is an unapproved analyzer, and a build-mode
# change is a different analysis strategy; all fail closed.
EXPECTED_CODEQL_CELLS = {
    "c-cpp": "manual",
    "csharp": "manual",
    "python": "none",
    "actions": "none",
}
# A CodeQL matrix language is bound to the manifest class that owns its source
# tree.  The matrix entry must also name the matching ``codeql-*`` tool.
CODEQL_LANGUAGE_CLASSES = {
    "actions": "workflows",
    "c-cpp": "c-cpp",
    "csharp": "csharp",
    "python": "python",
}
# ``tools/quality.sh`` requires these command names; a manifest tool name can
# differ from the executable, but only through this explicit alias table.
QUALITY_TOOL_ALIASES = {"npm": "npm-audit"}
# The blocking quality lanes are fixed here, independently of the ``required``
# block in ``tools/quality.sh``.  The block and the executable commands must
# both match this registry, so a lane cannot be dropped from both places and an
# unknown lane or command cannot be added without this validator changing.
EXPECTED_QUALITY_LANES = {
    "actionlint": ("actionlint",),
    "buildifier": ("buildifier",),
    "cargo-audit": ("cargo-audit audit",),
    "editorconfig-checker": ("editorconfig-checker",),
    "gersemi": ("gersemi",),
    "lychee": ("lychee",),
    "markdownlint-cli2": ("markdownlint-cli2",),
    "mypy": ("mypy",),
    "npm": ("npm audit",),
    "pip-audit": ("pip-audit",),
    "prettier": ("prettier",),
    "reuse": ("reuse lint",),
    "ruff": ("ruff check", "ruff format"),
    "shellcheck": ("shellcheck",),
    "shfmt": ("shfmt",),
    "taplo": ("taplo fmt", "taplo lint"),
    "typos": ("typos",),
    "yamllint": ("yamllint",),
    "zizmor": ("zizmor",),
}
EXPECTED_QUALITY_TOOLS = tuple(EXPECTED_QUALITY_LANES)
# Shell syntax that surrounds the executable commands in ``tools/quality.sh``.
# These words are not analyzer lanes; anything else that looks like a command
# must be an expected lane and must be invoked through one of its own
# executable forms, or the invocation parser fails closed.
QUALITY_PLUMBING_COMMANDS = frozenset(
    {
        "awk",
        "case",
        "cat",
        "cd",
        "chmod",
        "command",
        "curl",
        "do",
        "done",
        "echo",
        "elif",
        "else",
        "esac",
        "exit",
        "export",
        "false",
        "fi",
        "for",
        "function",
        "git",
        "grep",
        "head",
        "if",
        "kill",
        "local",
        "mkdir",
        "mktemp",
        "printf",
        "pwd",
        "read",
        "require_input",
        "return",
        "rm",
        "sed",
        "set",
        "sha256sum",
        "shasum",
        "shift",
        "sleep",
        "test",
        "then",
        "trap",
        "true",
        "wait",
        "while",
        "xargs",
    }
)
# ``tools/quality.sh`` also runs Python checkers directly.  Every such script
# must be listed here with its manifest tool, or be the validator itself; a new
# unbound script lane fails closed instead of silently widening the gate.
QUALITY_SCRIPT_TOOLS = {
    "check_config": "check-config",
    "check_docs": "check-docs",
    "check_embedded_python": "check-embedded-python",
    "check_yaml_shell": "check-yaml-shell",
}
QUALITY_SCRIPT_VALIDATORS = frozenset({"check_analyzer_set"})
# ``tools/quality.sh`` also runs shell gate runners whose exit status it
# captures explicitly; the command parser skips those assignment lines.  The
# runners are fixed here so a dropped lane or an unknown new runner still fails
# closed instead of silently widening or shrinking the gate.
EXPECTED_QUALITY_SHELL_SCRIPTS = (
    "tools/quality/gcc_compile.sh",
    "tools/quality/lane_lock.sh",
    "tools/quality/linux_clang_tidy.sh",
    "tools/quality/linux_run.sh",
)
QUALITY_SHELL_SCRIPT = re.compile(
    r"\bbash[ \t]+(?P<path>tools/quality/[A-Za-z0-9_-]+\.sh)(?=[ \t]|$)"
)
CODEQL_JOBS = re.compile(r"^(?P<indent>[ \t]*)jobs:(?:[ \t]+#.*)?[ \t]*$")
CODEQL_ANALYZE = re.compile(r"^(?P<indent>[ \t]*)analyze:(?:[ \t]+#.*)?[ \t]*$")
CODEQL_STRATEGY = re.compile(r"^(?P<indent>[ \t]*)strategy:(?:[ \t]+#.*)?[ \t]*$")
CODEQL_MATRIX = re.compile(r"^(?P<indent>[ \t]*)matrix:(?:[ \t]+#.*)?[ \t]*$")
CODEQL_ITEM = re.compile(r"^(?P<indent>[ \t]*)-[ \t]*(?P<rest>.*)$")
CODEQL_CELL_KEY = re.compile(r"^(?P<key>[A-Za-z-]+):(?:[ \t]+(?P<value>.*))?$")
# Each matrix include item is exactly one CodeQL cell: language and build-mode,
# once each.  Any other key (or a repeated key) is an unapproved cell shape.
CODEQL_CELL_KEYS = frozenset({"language", "build-mode"})
YAML_QUOTES = "\"'"
QUALITY_PYTHON_SCRIPT = re.compile(
    r"^[ \t]*python3[ \t]+tools/(?P<name>[A-Za-z0-9_]+)\.py(?=[ \t]|$)"
)
QUALITY_COMMAND = re.compile(
    r"^[ \t]*(?P<command>[A-Za-z0-9][A-Za-z0-9_.-]*)"
    r"(?:[ \t]+(?P<subcommand>[A-Za-z0-9_.-]+))?"
)
QUALITY_ASSIGNMENT = re.compile(r"^[A-Za-z_][A-Za-z0-9_]*\+?=")
QUALITY_FUNCTION = re.compile(r"^[A-Za-z_][A-Za-z0-9_-]*\(\)[ \t]*\{")
QUALITY_TWO_WORD_COMMANDS = frozenset({"cargo-audit", "npm", "reuse", "ruff", "taplo"})
QUALITY_REQUIRED_BLOCK = re.compile(
    r"^required=\(\n(?P<body>.*?)^\)[ \t]*$",
    re.MULTILINE | re.DOTALL,
)
# ``tools/quality.sh`` runs malformed-input probes that deliberately invoke
# the audit commands with bad lockfiles.  The probe region is not a production
# lane: exclude it contextually so a probe can never stand in for a deleted
# real audit.
QUALITY_PROBE_START = re.compile(r"^(?:audit_selftest=|# Fail-closed probes)")
QUALITY_PROBE_END = re.compile(r"^printf[ \t]+['\"]== ")
QUALITY_PROBE_TOKENS = ("audit_selftest", "audit-selftest", "malformed-requirements")
QUALITY_NPM_AUDIT = re.compile(r"^npm[ \t]+audit(?=[ \t]|$)")
QUALITY_PIP_AUDIT = re.compile(r"^pip-audit(?=[ \t]|$)")
# The audit lanes are only blocking when their enclosing shell context keeps
# errexit effective.  A plain subshell propagates its status; an if/while/until
# condition, a negation, or a `|| true` close does not.
QUALITY_SET_OPTIONS = re.compile(
    r"^set[ \t]+(?P<sign>[-+])(?P<options>[A-Za-z]+)(?:[ \t]|$)"
)
QUALITY_BLOCK_OPENERS = frozenset({"if", "while", "until", "for", "case"})
QUALITY_BLOCK_CLOSERS = frozenset({"fi", "done", "esac"})
QUALITY_FUNCTION_DEFINITION = re.compile(r"^[A-Za-z_][A-Za-z0-9_-]*[ \t]*\(\)[ \t]*\{")
QUALITY_ARRAY_ASSIGNMENT = re.compile(r"^[A-Za-z_][A-Za-z0-9_]*=\($")
QUALITY_AUDIT_SHADOW = re.compile(
    r"^(?:alias[ \t]+|function[ \t]+)?(?:npm|pip-audit)[ \t]*(?:\(\)|=)"
)
QUALITY_EARLY_EXIT = re.compile(r"^(?:exit|return)(?:[ \t]|$)")
# The production lanes must be these exact tokenized commands.  A trailing
# shell operator, redirect, mask, non-blocking wrapper, reordered flag, or a
# different requirements file changes the token list and fails the gate.
EXPECTED_NPM_AUDIT = (
    "npm",
    "audit",
    "--audit-level=low",
    "--package-lock-only",
    "--ignore-scripts",
    "--no-fund",
)
EXPECTED_PIP_AUDIT = (
    "pip-audit",
    "--require-hashes",
    "--disable-pip",
    "--strict",
    "--progress-spinner",
    "off",
    "-r",
    "tools/quality/requirements.txt",
)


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
    selectors: tuple[
        tuple[str, ...], tuple[str, ...], tuple[str, ...], tuple[str, ...]
    ],
    seen: dict[str, str],
    errors: list[str],
) -> None:
    """Validate selector spelling and reject a selector owned twice."""
    extensions, names, paths, prefixes = selectors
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
    errors.extend(
        f"{label} prefix '{prefix}' is not a repository-relative directory prefix"
        for prefix in prefixes
        if not prefix.endswith("/") or "/" not in prefix or prefix.startswith("/")
    )
    if not (extensions or names or paths or prefixes):
        errors.append(f"{label} has no extensions, names, paths, or prefixes")
    for selector in (*extensions, *names, *paths, *prefixes):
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
    prefixes = _optional_list(entry.get("prefixes"), f"{label} prefixes", errors)
    selectors = (extensions, names, paths, prefixes)
    _validate_selectors(name, selectors, seen_selectors, errors)
    return Language(name, kind, extensions, names, paths, prefixes, tools)


def _selector_overlap_errors(languages: list[Language]) -> list[str]:
    """Reject same-priority selectors that can match one path twice."""
    errors: list[str] = []
    for index, left in enumerate(languages):
        for right in languages[index + 1 :]:
            errors.extend(
                f"prefix selector '{left_prefix}' in language '{left.name}' "
                f"overlaps prefix selector '{right_prefix}' in language "
                f"'{right.name}'"
                for left_prefix in left.prefixes
                for right_prefix in right.prefixes
                if left_prefix != right_prefix
                and (
                    left_prefix.startswith(right_prefix)
                    or right_prefix.startswith(left_prefix)
                )
            )
            errors.extend(
                f"extension selector '{left_extension}' in language '{left.name}' "
                f"overlaps extension selector '{right_extension}' in language "
                f"'{right.name}'"
                for left_extension in left.extensions
                for right_extension in right.extensions
                if left_extension != right_extension
                and (
                    left_extension.endswith(right_extension)
                    or right_extension.endswith(left_extension)
                )
            )
    return errors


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
    errors.extend(_selector_overlap_errors(languages))
    if not languages and not errors:
        errors.append("manifest has no language entries")
    return languages


def _parse_exclusions(raw: object, errors: list[str]) -> set[str]:
    """Validate exclusion entries and their reasons, returning their names."""
    names: set[str] = set()
    if raw is None:
        return names
    if not isinstance(raw, list):
        errors.append("exclusion must be an array of tables")
        return names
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
        if name in names:
            errors.append(f"duplicate exclusion name '{name}'")
        names.add(name)
        reason = entry.get("reason")
        if not isinstance(reason, str) or not reason.strip():
            errors.append(f"exclusion '{name}' has no reason")
    return names


def _read_gate_text(path: Path, label: str) -> str:
    """Read one configured gate source, failing closed when it is unavailable."""
    try:
        return path.read_text(encoding="utf-8")
    except (OSError, UnicodeDecodeError) as error:
        msg = f"cannot read {label}: {error}"
        raise ManifestError(msg) from error


def _find_dedented_line(lines: list[str], start: int, indent: int) -> int:
    """Return the first non-blank line at or left of ``indent``, else EOF."""
    for index in range(start, len(lines)):
        line = lines[index]
        if not line.strip():
            continue
        line_indent = len(line) - len(line.lstrip(" \t"))
        if line_indent <= indent:
            return index
    return len(lines)


def _find_regex_line(
    lines: list[str], start: int, end: int, pattern: re.Pattern[str]
) -> tuple[int, int] | None:
    """Return the first matching line index and its indentation."""
    for index in range(start, end):
        match = pattern.match(lines[index])
        if match is not None:
            return index, len(match.group("indent"))
    return None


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


def _yaml_trailer(text: str, label: str, original: str) -> None:
    """Require only separation and an optional comment after a closing quote."""
    if text and text[0] not in " \t":
        msg = f"{label} has unsupported YAML quoting {original!r}"
        raise ManifestError(msg)
    trailer = text.strip()
    if trailer and not trailer.startswith("#"):
        msg = f"{label} has unsupported YAML scalar {original!r}"
        raise ManifestError(msg)


def _yaml_single_quoted(text: str, label: str, original: str) -> str:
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
        _yaml_trailer(text[index + 1 :], label, original)
        return "".join(value)
    msg = f"{label} has an unterminated single-quoted YAML scalar {original!r}"
    raise ManifestError(msg)


def _yaml_double_quoted(text: str, label: str, original: str) -> str:
    """Decode one YAML double-quoted scalar with its quote and slash escapes."""
    value: list[str] = []
    index = 1
    while index < len(text):
        char = text[index]
        if char == '"':
            _yaml_trailer(text[index + 1 :], label, original)
            return "".join(value)
        if char == "\\":
            if index + 1 >= len(text) or text[index + 1] not in {'"', "\\"}:
                msg = f"{label} uses an unsupported YAML escape in {original!r}"
                raise ManifestError(msg)
            value.append(text[index + 1])
            index += 2
            continue
        value.append(char)
        index += 1
    msg = f"{label} has an unterminated double-quoted YAML scalar {original!r}"
    raise ManifestError(msg)


def _yaml_scalar_value(value: str, label: str) -> str:
    """Return one plain or quoted single-line YAML scalar's value."""
    text = _yaml_uncommented(value).strip()
    if not text:
        msg = f"{label} has no value"
        raise ManifestError(msg)
    if text[0] == "'":
        return _yaml_single_quoted(text, label, value.strip())
    if text[0] == '"':
        return _yaml_double_quoted(text, label, value.strip())
    if text[0] in "[]{}&*!|>":
        msg = f"{label} uses an unsupported YAML value {value.strip()!r}"
        raise ManifestError(msg)
    return text


def _store_cell_key(cell: dict[str, str], content: str, item: int) -> None:
    """Store one ``key: value`` entry, rejecting malformed or repeated keys."""
    match = CODEQL_CELL_KEY.match(content)
    if match is None:
        msg = f"malformed CodeQL matrix include item {item}: {content!r}"
        raise ManifestError(msg)
    key = match.group("key")
    if key in cell:
        msg = f"CodeQL matrix include item {item} repeats key '{key}'"
        raise ManifestError(msg)
    cell[key] = _yaml_scalar_value(
        match.group("value") or "",
        f"CodeQL matrix include item {item} key '{key}'",
    )


def _matrix_item_cells(
    lines: list[str], start: int, end: int, include_indent: int
) -> list[dict[str, str]]:
    """Collect each matrix include item's key/value entries."""
    cells: list[dict[str, str]] = []
    current: dict[str, str] | None = None
    for line in lines[start:end]:
        item = CODEQL_ITEM.match(line)
        if item is not None and len(item.group("indent")) > include_indent:
            current = {}
            cells.append(current)
            _store_cell_key(
                current,
                item.group("rest").strip(),
                len(cells),
            )
            continue
        content = _yaml_uncommented(line).strip()
        if not content:
            continue
        if len(line) - len(line.lstrip(" \t")) <= include_indent:
            break
        if current is None:
            msg = f"CodeQL matrix include value is not a list item: {content!r}"
            raise ManifestError(msg)
        _store_cell_key(current, content, len(cells))
    return cells


def _matrix_entry_key(content: str) -> str:
    """Return a matrix mapping key, rejecting a missing separator or space."""
    key, separator, remainder = content.partition(":")
    key = key.strip()
    if not separator or not key:
        msg = f"malformed CodeQL matrix entry: {content!r}"
        raise ManifestError(msg)
    if remainder and remainder[0] not in " \t":
        msg = (
            f"malformed CodeQL matrix entry {content!r}: a mapping value needs "
            "a space after the key separator"
        )
        raise ManifestError(msg)
    return key


def _matrix_include(lines: list[str], start: int, end: int) -> tuple[int, int] | None:
    """Return the matrix include line and child indent, rejecting other keys."""
    child_indent: int | None = None
    include_index: int | None = None
    for index in range(start, end):
        raw = lines[index]
        content = _yaml_uncommented(raw).strip()
        if not content:
            continue
        indent = len(raw) - len(raw.lstrip(" \t"))
        if child_indent is None:
            child_indent = indent
        if indent != child_indent:
            continue
        if content.startswith("-"):
            msg = "the CodeQL matrix must be a mapping with one include list"
            raise ManifestError(msg)
        key = _matrix_entry_key(content)
        if key != "include":
            msg = f"unsupported CodeQL matrix key '{key}'"
            raise ManifestError(msg)
        if include_index is not None:
            msg = "the CodeQL matrix repeats the include key"
            raise ManifestError(msg)
        include_index = index
    if include_index is None or child_indent is None:
        return None
    return include_index, child_indent


def _parse_codeql_cells(text: str) -> tuple[CodeQLCell, ...]:
    """Return the ``jobs.analyze.strategy.matrix`` language/build-mode pairs."""
    lines = text.splitlines()
    jobs = _find_regex_line(lines, 0, len(lines), CODEQL_JOBS)
    if jobs is None:
        return ()
    jobs_index, jobs_indent = jobs
    jobs_end = _find_dedented_line(lines, jobs_index + 1, jobs_indent)
    analyze = _find_regex_line(lines, jobs_index + 1, jobs_end, CODEQL_ANALYZE)
    if analyze is None:
        return ()
    analyze_index, analyze_indent = analyze
    analyze_end = _find_dedented_line(lines, analyze_index + 1, analyze_indent)
    strategy = _find_regex_line(lines, analyze_index + 1, analyze_end, CODEQL_STRATEGY)
    if strategy is None:
        return ()
    strategy_index, strategy_indent = strategy
    strategy_end = _find_dedented_line(lines, strategy_index + 1, strategy_indent)
    matrix = _find_regex_line(lines, strategy_index + 1, strategy_end, CODEQL_MATRIX)
    if matrix is None:
        return ()
    matrix_index, matrix_indent = matrix
    block_end = _find_dedented_line(lines, matrix_index + 1, matrix_indent)
    include = _matrix_include(lines, matrix_index + 1, block_end)
    if include is None:
        return ()
    include_index, include_indent = include
    cells = _matrix_item_cells(lines, include_index + 1, block_end, include_indent)
    for number, cell in enumerate(cells, start=1):
        keys = set(cell)
        extra = sorted(keys - CODEQL_CELL_KEYS)
        missing = sorted(CODEQL_CELL_KEYS - keys)
        if extra or missing:
            detail = []
            if extra:
                detail.append("unexpected keys: " + ", ".join(repr(k) for k in extra))
            if missing:
                detail.append("missing keys: " + ", ".join(repr(k) for k in missing))
            msg = (
                f"CodeQL matrix include item {number} must contain exactly "
                "language and build-mode; " + "; ".join(detail)
            )
            raise ManifestError(msg)
    return tuple(CodeQLCell(cell["language"], cell["build-mode"]) for cell in cells)


def _parse_quality_scripts(text: str) -> tuple[str, ...]:
    """Return every Python checker invoked by ``tools/quality.sh``."""
    names = [
        match.group("name")
        for line in text.splitlines()
        if (match := QUALITY_PYTHON_SCRIPT.match(line)) is not None
    ]
    return tuple(dict.fromkeys(names))


def _shell_lane(content: str) -> str | None:
    """Return one executable lane named by a stripped shell line."""
    match = QUALITY_COMMAND.match(content)
    if match is None:
        return None
    command = match.group("command")
    if command == "python3":
        return None
    subcommand = match.group("subcommand")
    if command in QUALITY_TWO_WORD_COMMANDS and subcommand is not None:
        return f"{command} {subcommand}"
    return command


def _quality_filtered_lines(text: str) -> list[str]:
    """Drop comments, blanks, and the malformed-input probe region."""
    lines: list[str] = []
    in_probe = False
    for raw in text.splitlines():
        stripped = raw.strip()
        if in_probe:
            if QUALITY_PROBE_END.match(stripped):
                in_probe = False
            continue
        if QUALITY_PROBE_START.match(stripped):
            in_probe = True
            continue
        content = raw.split("#", 1)[0].strip()
        if content:
            lines.append(content)
    if in_probe:
        msg = "tools/quality.sh malformed-input probe region has no end marker"
        raise ManifestError(msg)
    return lines


def _quality_effective_lines(text: str) -> tuple[str, ...]:
    """Return executable lines with continuations folded, excluding probes."""
    block = QUALITY_REQUIRED_BLOCK.search(text)
    if block is not None:
        text = text[: block.start()] + text[block.end() :]
    lines: list[str] = []
    pending = ""
    for content in _quality_filtered_lines(text):
        if any(token in content for token in QUALITY_PROBE_TOKENS):
            msg = (
                "tools/quality.sh has a malformed-input probe command outside "
                f"its excluded region: {content!r}"
            )
            raise ManifestError(msg)
        if content.endswith("\\"):
            pending += content[:-1].rstrip() + " "
            continue
        joined = f"{pending}{content}".strip()
        pending = ""
        # ``content`` is non-empty after filtering, so ``joined`` is too.
        lines.append(joined)
    if pending.strip():
        lines.append(pending.strip())
    return tuple(lines)


def _parse_quality_shell_scripts(text: str) -> tuple[str, ...]:
    """Return every ``tools/quality/*.sh`` gate runner invoked by quality.sh."""
    scripts: list[str] = []
    for line in _quality_effective_lines(text):
        scripts.extend(
            match.group("path") for match in QUALITY_SHELL_SCRIPT.finditer(line)
        )
    return tuple(dict.fromkeys(scripts))


def _parse_quality_invocations(text: str) -> tuple[str, ...]:
    """Return every production shell command candidate in ``tools/quality.sh``."""
    lanes: list[str] = []
    in_array = False
    for content in _quality_effective_lines(text):
        if in_array:
            in_array = content != ")"
            continue
        if QUALITY_ASSIGNMENT.match(content):
            in_array = content.endswith("(")
            continue
        if QUALITY_FUNCTION.match(content) or ("|" in content and ")" in content):
            continue
        lane = _shell_lane(content)
        if lane is not None:
            lanes.append(lane)
    return tuple(dict.fromkeys(lanes))


def _exact_audit_tokens(line: str, expected: tuple[str, ...], label: str) -> list[str]:
    """Require one audit lane to be exactly the committed command form."""
    try:
        tokens = tuple(shlex.split(line))
    except ValueError as error:
        return [f"{label} is not a tokenizable shell command: {error}"]
    if tokens == expected:
        return []
    return [
        (
            f"{label} must be exactly {shlex.join(expected)!r} with the committed "
            f"lockfile path, found {line!r}"
        )
    ]


def _quality_block_depth(lines: tuple[str, ...], stop: int) -> int:
    """Return the shell block nesting depth before line ``stop``."""
    depth = 0
    for line in lines[:stop]:
        head = line.split()[0]
        if line in {")", "}"} or head in QUALITY_BLOCK_CLOSERS:
            depth -= 1
            if depth < 0:
                msg = (
                    f"tools/quality.sh shell nesting cannot be followed before {line!r}"
                )
                raise ManifestError(msg)
            continue
        if (
            line in {"(", "{"}
            or head in QUALITY_BLOCK_OPENERS
            or QUALITY_FUNCTION_DEFINITION.match(line) is not None
            or QUALITY_ARRAY_ASSIGNMENT.match(line) is not None
        ):
            depth += 1
    return depth


def _quality_errexit_errors(lines: tuple[str, ...], stop: int) -> list[str]:
    """Require errexit to be enabled and never disabled before an audit lane."""
    enabled = False
    errors: list[str] = []
    for index, line in enumerate(lines[:stop]):
        match = QUALITY_SET_OPTIONS.match(line)
        if match is None or "e" not in match.group("options"):
            continue
        if match.group("sign") == "+":
            errors.append("tools/quality.sh disables errexit before the audit lanes")
        elif _quality_block_depth(lines, index) == 0:
            enabled = True
    if not enabled:
        errors.append(
            "tools/quality.sh must enable errexit with set -e at top level "
            "before the audit lanes"
        )
    return errors


def _quality_audit_context_errors(
    lines: tuple[str, ...],
    npm_index: int | None,
    pip_index: int | None,
) -> list[str]:
    """Require each production audit lane's enclosing context to be blocking."""
    indexes = [index for index in (npm_index, pip_index) if index is not None]
    if not indexes:
        return []
    errors = _quality_errexit_errors(lines, min(indexes))
    for index, line in enumerate(lines[: min(indexes)]):
        if (
            QUALITY_EARLY_EXIT.match(line) is not None
            and _quality_block_depth(lines, index) == 0
        ):
            errors.append("tools/quality.sh exits before the audit lanes")
            break
    errors.extend(
        "tools/quality.sh shadows an audit command with " + repr(line)
        for line in lines
        if QUALITY_AUDIT_SHADOW.match(line)
    )
    if npm_index is not None:
        opener = npm_index - 2
        if opener < 0 or lines[opener] != "(":
            errors.append(
                "tools/quality.sh npm audit lane must run in a plain (...) "
                "subshell, not an if/while condition or another wrapper"
            )
        else:
            closing = npm_index + 1
            if closing >= len(lines) or lines[closing] != ")":
                errors.append(
                    "tools/quality.sh npm audit subshell must close with a bare "
                    "')' so a nonzero audit status propagates"
                )
            if _quality_block_depth(lines, opener) != 0:
                errors.append(
                    "tools/quality.sh npm audit subshell must not be nested in "
                    "a conditional, loop, function, or brace group"
                )
            if opener > 0 and (
                lines[opener - 1] in {"!", "if", "while", "until"}
                or lines[opener - 1].endswith(("&&", "||"))
            ):
                errors.append(
                    "tools/quality.sh npm audit subshell is used as a masked "
                    "shell condition"
                )
    if pip_index is not None and _quality_block_depth(lines, pip_index) != 0:
        errors.append(
            "tools/quality.sh pip-audit lane must run at the top level, not "
            "inside a conditional, loop, function, or brace group"
        )
    return errors


def _quality_audit_lane_errors(text: str) -> list[str]:
    """Require the real lockfile audit commands, not just any matching lane."""
    lines = _quality_effective_lines(text)
    npm = [index for index, line in enumerate(lines) if QUALITY_NPM_AUDIT.match(line)]
    pip = [index for index, line in enumerate(lines) if QUALITY_PIP_AUDIT.match(line)]
    errors: list[str] = []
    if len(npm) != 1:
        errors.append(
            "tools/quality.sh must run exactly one production npm audit lane, "
            f"found {len(npm)}"
        )
    else:
        index = npm[0]
        if index == 0 or lines[index - 1] != "cd tools/quality":
            errors.append(
                "tools/quality.sh npm audit lane does not run from "
                "tools/quality against the committed package-lock.json"
            )
        errors.extend(
            _exact_audit_tokens(
                lines[index],
                EXPECTED_NPM_AUDIT,
                "tools/quality.sh npm audit lane",
            )
        )
    if len(pip) != 1:
        errors.append(
            "tools/quality.sh must run exactly one production pip-audit lane, "
            f"found {len(pip)}"
        )
    else:
        errors.extend(
            _exact_audit_tokens(
                lines[pip[0]],
                EXPECTED_PIP_AUDIT,
                "tools/quality.sh pip-audit lane",
            )
        )
    errors.extend(
        _quality_audit_context_errors(
            lines,
            npm[0] if len(npm) == 1 else None,
            pip[0] if len(pip) == 1 else None,
        )
    )
    return errors


def configured_gates(
    codeql_workflow: Path = CODEQL_WORKFLOW,
    quality_script: Path = QUALITY_SCRIPT,
) -> ConfiguredGates:
    """Return the CodeQL cells and quality lanes from their real sources."""
    codeql_text = _read_gate_text(codeql_workflow, "the CodeQL workflow")
    cells = _parse_codeql_cells(codeql_text)
    if not cells:
        msg = "the CodeQL workflow declares no matrix cells"
        raise ManifestError(msg)
    quality_text = _read_gate_text(quality_script, "the quality lanes")
    block = QUALITY_REQUIRED_BLOCK.search(quality_text)
    if block is None:
        msg = "tools/quality.sh has no required-tool block"
        raise ManifestError(msg)
    tools: list[str] = []
    for line in block.group("body").splitlines():
        content = line.split("#", 1)[0].strip()
        if content:
            tools.extend(content.split())
    if not tools:
        msg = "tools/quality.sh requires no tools"
        raise ManifestError(msg)
    scripts = _parse_quality_scripts(quality_text)
    if not scripts:
        msg = "tools/quality.sh runs no Python checker lanes"
        raise ManifestError(msg)
    shell_scripts = _parse_quality_shell_scripts(quality_text)
    if not shell_scripts:
        msg = "tools/quality.sh runs no shell gate runners"
        raise ManifestError(msg)
    audit_errors = _quality_audit_lane_errors(quality_text)
    if audit_errors:
        raise ManifestError("; ".join(audit_errors))
    invocations = _parse_quality_invocations(quality_text)
    return ConfiguredGates(cells, tuple(tools), scripts, invocations, shell_scripts)


def _bound_quality_tool_errors(
    tool: str,
    label: str,
    languages: list[Language],
    exclusions: set[str],
) -> list[str]:
    """Require one executable lane's manifest tool to be a blocking binding."""
    if tool not in KNOWN_TOOLS:
        return [f"{label} maps to unknown analyzer tool '{tool}'"]
    if tool in exclusions:
        message = (
            f"{label} is excluded as '{tool}'; a blocking lane must be bound "
            "to a manifest language class"
        )
        return [message]
    if not any(tool in language.tools for language in languages):
        message = f"{label} is not bound to a manifest language class (tool '{tool}')"
        return [message]
    return []


def _codeql_binding_errors(
    languages: list[Language],
    exclusions: set[str],
    gates: ConfiguredGates,
) -> list[str]:
    """Require every configured CodeQL cell to name its manifest class tool."""
    errors: list[str] = []
    by_name = {language.name: language for language in languages}
    for language in gates.codeql_languages:
        class_name = CODEQL_LANGUAGE_CLASSES.get(language)
        if class_name is None:
            errors.append(
                f"configured CodeQL language '{language}' has no manifest class binding"
            )
            continue
        tool = f"codeql-{language}"
        if tool in exclusions:
            errors.append(
                f"configured CodeQL tool '{tool}' is excluded; a configured "
                "blocking tool cannot be excluded"
            )
        owner = by_name.get(class_name)
        if owner is None:
            errors.append(
                f"configured CodeQL language '{language}' requires missing "
                f"language class '{class_name}'"
            )
            continue
        if tool not in owner.tools:
            errors.append(
                f"configured CodeQL language '{language}' requires tool '{tool}' "
                f"in language '{class_name}'"
            )
    return errors


def _quality_required_errors(gates: ConfiguredGates) -> list[str]:
    """Require the script's required block to be exactly the fixed lane set."""
    configured = set(gates.quality_tools)
    expected = set(EXPECTED_QUALITY_TOOLS)
    errors: list[str] = []
    missing = sorted(expected - configured)
    unexpected = sorted(configured - expected)
    if missing:
        errors.append(
            "tools/quality.sh required block is missing: "
            + ", ".join(repr(tool) for tool in missing)
        )
    if unexpected:
        errors.append(
            "tools/quality.sh required block includes unexpected: "
            + ", ".join(repr(tool) for tool in unexpected)
        )
    return errors


def _quality_lane_errors(
    languages: list[Language],
    exclusions: set[str],
) -> list[str]:
    """Require every fixed command lane to name a blocking manifest tool."""
    errors: list[str] = []
    for required in EXPECTED_QUALITY_TOOLS:
        tool = QUALITY_TOOL_ALIASES.get(required, required)
        if tool not in KNOWN_TOOLS:
            errors.append(
                f"quality lane '{required}' maps to unknown analyzer tool '{tool}'"
            )
            continue
        if tool in exclusions:
            errors.append(
                f"configured quality lane '{required}' is excluded as '{tool}'; "
                "a blocking lane must be bound to a manifest language class"
            )
            continue
        if not any(tool in language.tools for language in languages):
            errors.append(
                f"configured quality lane '{required}' is not bound to a "
                f"manifest language class (tool '{tool}')"
            )
    return errors


def _quality_script_errors(
    languages: list[Language],
    exclusions: set[str],
    gates: ConfiguredGates,
) -> list[str]:
    """Require every checker script lane to be present, mapped, and bound."""
    errors: list[str] = []
    scripts = set(gates.quality_scripts)
    errors.extend(
        (
            f"required quality script lane 'tools/{script}.py' is missing "
            "from tools/quality.sh"
        )
        for script in sorted(QUALITY_SCRIPT_TOOLS)
        if script not in scripts
    )
    unmapped = sorted(scripts - QUALITY_SCRIPT_VALIDATORS - set(QUALITY_SCRIPT_TOOLS))
    errors.extend(
        f"quality script lane 'tools/{script}.py' has no manifest tool binding"
        for script in unmapped
    )
    for script in sorted(scripts & set(QUALITY_SCRIPT_TOOLS)):
        errors.extend(
            _bound_quality_tool_errors(
                QUALITY_SCRIPT_TOOLS[script],
                f"quality script lane 'tools/{script}.py'",
                languages,
                exclusions,
            )
        )
    return errors


def _quality_shell_script_errors(gates: ConfiguredGates) -> list[str]:
    """Require the fixed shell gate runners to be present and nothing else."""
    scripts = set(gates.quality_shell_scripts)
    expected = set(EXPECTED_QUALITY_SHELL_SCRIPTS)
    return [
        f"tools/quality.sh does not run required shell gate runner '{path}'"
        for path in sorted(expected - scripts)
    ] + [
        f"tools/quality.sh runs unknown shell gate runner '{path}'"
        for path in sorted(scripts - expected)
    ]


def _codeql_set_errors(gates: ConfiguredGates) -> list[str]:
    """Require the CodeQL matrix to be exactly the approved cell mapping."""
    configured = list(gates.codeql_cells)
    languages = [cell.language for cell in configured]
    duplicates = sorted(
        {
            language
            for language in languages
            if language and languages.count(language) > 1
        }
    )
    missing = sorted(set(EXPECTED_CODEQL_CELLS) - set(languages))
    unexpected = sorted(
        {language for language in languages if language not in EXPECTED_CODEQL_CELLS}
    )
    errors: list[str] = []
    incomplete = [
        cell for cell in configured if not cell.language or not cell.build_mode
    ]
    if incomplete:
        errors.append(
            "configured CodeQL matrix has a cell without language or build-mode"
        )
    if duplicates:
        errors.append(
            "configured CodeQL languages contain duplicates: "
            + ", ".join(repr(language) for language in duplicates)
        )
    if missing:
        errors.append(
            "configured CodeQL languages are missing: "
            + ", ".join(repr(language) for language in missing)
        )
    if unexpected:
        errors.append(
            "configured CodeQL languages include unexpected: "
            + ", ".join(repr(language) for language in unexpected)
        )
    for cell in configured:
        expected_mode = EXPECTED_CODEQL_CELLS.get(cell.language)
        if expected_mode is not None and cell.build_mode != expected_mode:
            errors.append(
                f"configured CodeQL language '{cell.language}' has build-mode "
                f"'{cell.build_mode}', expected '{expected_mode}'"
            )
    return errors


def _quality_invocation_errors(gates: ConfiguredGates) -> list[str]:
    """Require every fixed executable lane to remain in the script."""
    forms = {
        lane: tool for tool, lanes in EXPECTED_QUALITY_LANES.items() for lane in lanes
    }
    actual = set(gates.quality_invocations)
    errors: list[str] = [
        f"tools/quality.sh runs unknown command lane '{lane}'"
        for lane in gates.quality_invocations
        if lane not in QUALITY_PLUMBING_COMMANDS and lane not in forms
    ]
    errors.extend(
        f"tools/quality.sh does not run required quality lane '{lane}'"
        for lane in sorted(set(forms) - actual)
    )
    return errors


def _binding_errors(
    languages: list[Language],
    exclusions: set[str],
    gates: ConfiguredGates,
) -> list[str]:
    """Require every configured gate lane to name a manifest tool."""
    return (
        _codeql_set_errors(gates)
        + _quality_required_errors(gates)
        + _quality_invocation_errors(gates)
        + _codeql_binding_errors(languages, exclusions, gates)
        + _quality_lane_errors(languages, exclusions)
        + _quality_script_errors(languages, exclusions, gates)
        + _quality_shell_script_errors(gates)
    )


def _selected_language(path: str, languages: list[Language]) -> str | None:
    """Return the language selected by path, prefix, basename, or suffix."""
    for language in languages:
        if path in language.paths:
            return language.name
    for language in languages:
        if any(path.startswith(prefix) for prefix in language.prefixes):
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


def validate(
    manifest: object,
    tracked: list[str],
    gates: ConfiguredGates | None = None,
) -> list[str]:
    """Return every manifest, coverage, or gate-binding violation."""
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
    exclusions = _parse_exclusions(manifest.get("exclusion"), errors)
    if errors:
        return errors
    if gates is None:
        gates = configured_gates()
    errors.extend(_binding_errors(languages, exclusions, gates))
    errors.extend(_coverage_errors(languages, tracked))
    return errors


def _selftest_fixture() -> tuple[dict[str, Any], list[str]]:
    """Return a valid fixture manifest and its tracked inventory."""
    manifest: dict[str, Any] = {
        "schema_version": 1,
        "language": [
            {
                "name": "c-cpp",
                "kind": "code",
                "extensions": [".c"],
                "tools": ["clang-tidy", "codeql-c-cpp"],
            },
            {
                "name": "markdown",
                "kind": "docs",
                "extensions": [".md"],
                "tools": ["markdownlint-cli2", "check-docs"],
            },
            {
                "name": "python",
                "kind": "code",
                "extensions": [".py"],
                "tools": ["ruff", "codeql-python"],
            },
            {
                "name": "rust",
                "kind": "code",
                "extensions": [".rs"],
                "tools": ["cargo-audit"],
            },
            {
                "name": "shell",
                "kind": "code",
                "extensions": [".sh"],
                "tools": ["shellcheck", "check-embedded-python", "check-yaml-shell"],
            },
            {
                "name": "text",
                "kind": "text",
                "names": ["LICENSE"],
                "tools": ["typos", "check-config"],
            },
            {
                "name": "workflows",
                "kind": "config",
                "prefixes": [".github/workflows/", ".github/actions/"],
                "tools": [
                    "actionlint",
                    "typos",
                    "check-embedded-python",
                    "check-yaml-shell",
                    "codeql-actions",
                ],
            },
            {
                "name": "csharp",
                "kind": "code",
                "extensions": [".cs"],
                "tools": ["codeql-csharp"],
            },
            {
                "name": "quality-tooling",
                "kind": "config",
                "paths": ["tools/quality.sh"],
                "tools": [
                    "actionlint",
                    "buildifier",
                    "cargo-audit",
                    "editorconfig-checker",
                    "gersemi",
                    "lychee",
                    "markdownlint-cli2",
                    "mypy",
                    "npm-audit",
                    "pip-audit",
                    "prettier",
                    "reuse",
                    "ruff",
                    "shellcheck",
                    "shfmt",
                    "taplo",
                    "typos",
                    "yamllint",
                    "zizmor",
                ],
            },
        ],
        "exclusion": [{"name": "cppcheck", "reason": "overlaps the pinned stack"}],
    }
    tracked = [
        "src/main.c",
        "README.md",
        "src/tool.py",
        "src/lib.rs",
        "tools/run.sh",
        "LICENSE",
        ".github/workflows/ci.yml",
        ".github/actions/selftest/action.yml",
        "src/app.cs",
        "tools/quality.sh",
    ]
    return manifest, tracked


def _selftest_gates() -> ConfiguredGates:
    """Return the configured lanes used by the self-test fixtures."""
    return ConfiguredGates(
        codeql_cells=(
            CodeQLCell("c-cpp", "manual"),
            CodeQLCell("csharp", "manual"),
            CodeQLCell("python", "none"),
            CodeQLCell("actions", "none"),
        ),
        quality_tools=EXPECTED_QUALITY_TOOLS,
        quality_scripts=(
            "check_analyzer_set",
            "check_config",
            "check_docs",
            "check_embedded_python",
            "check_yaml_shell",
        ),
        quality_invocations=tuple(
            lane for lanes in EXPECTED_QUALITY_LANES.values() for lane in lanes
        ),
        quality_shell_scripts=EXPECTED_QUALITY_SHELL_SCRIPTS,
    )


@dataclass(frozen=True)
class FixtureExpectation:
    """One invalid manifest fixture and the validator error it must produce."""

    name: str
    manifest: dict[str, Any]
    tracked: list[str]
    needle: str
    gates: ConfiguredGates | None = None


def _expect_error(expectation: FixtureExpectation, failures: list[str]) -> None:
    """Require one fixture to fail with the expected error text."""
    errors = validate(
        expectation.manifest,
        expectation.tracked,
        expectation.gates or _selftest_gates(),
    )
    if not any(expectation.needle in error for error in errors):
        failures.append(
            f"{expectation.name}: expected {expectation.needle!r}, observed {errors}"
        )


def _expect_value(
    failures: list[str], label: str, actual: object, expected: object
) -> None:
    """Record a failure when a self-test observation differs from its value."""
    if actual != expected:
        failures.append(f"{label} produced {actual!r}, expected {expected!r}")


def _expect_error_text(
    failures: list[str], label: str, errors: list[str], needle: str
) -> None:
    """Record a failure when no reported error contains the expected text."""
    if not any(needle in error for error in errors):
        failures.append(
            f"{label} produced {errors!r}, expected an error containing {needle!r}"
        )


def _raise_manifest_error(message: str) -> None:
    """Raise one manifest error from a self-test probe."""
    raise ManifestError(message)


def _expect_raises(
    failures: list[str],
    label: str,
    action: Callable[[], object],
    needle: str,
) -> None:
    """Require ``action`` to raise a ManifestError containing ``needle``."""
    try:
        action()
    except ManifestError as error:
        if needle not in str(error):
            failures.append(f"{label} produced {error!s}, expected {needle!r}")
    else:
        failures.append(f"{label} was accepted")


def _report_failures(failures: list[str]) -> int:
    """Print self-test failures or the success summary and return the status."""
    if failures:
        for failure in failures:
            print(f"analyzer-set selftest: {failure}", file=sys.stderr)  # noqa: T201 - CLI output
        return 1
    print(  # noqa: T201 - CLI output
        "analyzer-set selftest: ok (mapping, duplicate languages and selectors, "
        "empty and unknown tools, unreasoned exclusions, omitted and excluded "
        "gate bindings, exact CodeQL language/build-mode cells and matrix keys, "
        "adjacent-# and quoted matrix scalars, exact include-item key sets, fixed "
        "quality lane registry both "
        "directions, probe-excluded exact audit command forms, masked and "
        "renamed audit rejection, disabled errexit, wrapped and shadowed audit "
        "lanes, unknown command rejection, coordinated lane "
        "removal, script lanes, selector collisions, directory-prefix mapping)"
    )
    return 0


def _selftest_toml(value: object) -> str:
    """Encode one fixture value as inline TOML; JSON strings are valid TOML."""
    if isinstance(value, dict):
        fields = ", ".join(
            f"{key} = {_selftest_toml(item)}" for key, item in value.items()
        )
        return "{ " + fields + " }"
    if isinstance(value, list):
        return "[" + ", ".join(_selftest_toml(item) for item in value) + "]"
    if isinstance(value, int):
        return str(value)
    return json.dumps(value)


def _selftest_manifest_toml(manifest: dict[str, Any]) -> str:
    """Render the fixture manifest as TOML for the command-line tests."""
    return (
        f"schema_version = {_selftest_toml(manifest['schema_version'])}\n"
        f"language = {_selftest_toml(manifest['language'])}\n"
        f"exclusion = {_selftest_toml(manifest['exclusion'])}\n"
    )


def _quiet_main(argv: list[str]) -> int:
    """Run the checker command line while discarding its output."""
    with (
        contextlib.redirect_stdout(io.StringIO()),
        contextlib.redirect_stderr(io.StringIO()),
    ):
        return main(argv)


def _selftest_reporting_probes(failures: list[str]) -> None:
    """Prove the self-test reporters record mismatches instead of hiding them."""
    reported: list[str] = []
    _expect_value(reported, "value probe", "actual", "expected")
    _expect_error_text(reported, "error probe", ["unexpected"], "missing")
    _expect_raises(reported, "accepted probe", lambda: None, "missing")
    _expect_raises(
        reported,
        "raised probe",
        lambda: _raise_manifest_error("raised"),
        "missing",
    )
    _expect_error(
        FixtureExpectation("expectation probe", {}, [], "missing"),
        reported,
    )
    with contextlib.redirect_stderr(io.StringIO()):
        status = _report_failures(["reported probe"])
    _expect_value(failures, "reporting probe count", len(reported), 5)
    _expect_value(failures, "failure report status", status, 1)
    _expect_error_text(
        failures,
        "failure report output",
        reported,
        "value probe produced 'actual'",
    )


def _codeql_workflow(include_lines: str) -> str:
    """Wrap matrix include lines in the minimal CodeQL job skeleton."""
    return (
        "jobs:\n"
        "  analyze:\n"
        "    strategy:\n"
        "      matrix:\n"
        "        include:\n"
        f"{include_lines}"
    )


def _selftest_gate_guards(
    base: dict[str, Any],
    tracked: list[str],
    gates: ConfiguredGates,
    failures: list[str],
) -> None:
    """Exercise the exact CodeQL-cell and fixed-lane guard fixtures."""
    _expect_error(
        FixtureExpectation(
            "missing CodeQL cell",
            base,
            tracked,
            "configured CodeQL languages are missing: 'csharp'",
            replace(
                gates,
                codeql_cells=tuple(
                    cell for cell in gates.codeql_cells if cell.language != "csharp"
                ),
            ),
        ),
        failures,
    )
    _expect_error(
        FixtureExpectation(
            "extra CodeQL cell",
            base,
            tracked,
            "configured CodeQL languages include unexpected: 'ruby'",
            replace(
                gates,
                codeql_cells=(*gates.codeql_cells, CodeQLCell("ruby", "none")),
            ),
        ),
        failures,
    )
    _expect_error(
        FixtureExpectation(
            "duplicate CodeQL cell",
            base,
            tracked,
            "configured CodeQL languages contain duplicates: 'python'",
            replace(
                gates,
                codeql_cells=(*gates.codeql_cells, CodeQLCell("python", "none")),
            ),
        ),
        failures,
    )
    mutated_cells = tuple(
        CodeQLCell(cell.language, "autobuild") if cell.language == "python" else cell
        for cell in gates.codeql_cells
    )
    _expect_error(
        FixtureExpectation(
            "mutated CodeQL build-mode",
            base,
            tracked,
            "configured CodeQL language 'python' has build-mode 'autobuild', "
            "expected 'none'",
            replace(gates, codeql_cells=mutated_cells),
        ),
        failures,
    )
    _expect_error(
        FixtureExpectation(
            "incomplete CodeQL cell",
            base,
            tracked,
            "configured CodeQL matrix has a cell without language or build-mode",
            replace(
                gates,
                codeql_cells=(*gates.codeql_cells, CodeQLCell("", "")),
            ),
        ),
        failures,
    )
    missing_class = copy.deepcopy(base)
    missing_class["language"] = [
        language
        for language in missing_class["language"]
        if language["name"] != "python"
    ]
    _expect_error(
        FixtureExpectation(
            "missing CodeQL language class",
            missing_class,
            tracked,
            "requires missing language class 'python'",
        ),
        failures,
    )
    _expect_error(
        FixtureExpectation(
            "removed checker lane",
            base,
            tracked,
            "required quality script lane 'tools/check_docs.py' is missing",
            replace(
                gates,
                quality_scripts=(
                    "check_analyzer_set",
                    "check_config",
                    "check_embedded_python",
                ),
            ),
        ),
        failures,
    )
    _expect_error(
        FixtureExpectation(
            "removed shell gate runner",
            base,
            tracked,
            "tools/quality.sh does not run required shell gate runner "
            "'tools/quality/linux_run.sh'",
            replace(
                gates,
                quality_shell_scripts=tuple(
                    script
                    for script in gates.quality_shell_scripts
                    if script != "tools/quality/linux_run.sh"
                ),
            ),
        ),
        failures,
    )
    _expect_error(
        FixtureExpectation(
            "unknown shell gate runner",
            base,
            tracked,
            "tools/quality.sh runs unknown shell gate runner "
            "'tools/quality/mystery.sh'",
            replace(
                gates,
                quality_shell_scripts=(
                    *gates.quality_shell_scripts,
                    "tools/quality/mystery.sh",
                ),
            ),
        ),
        failures,
    )
    _expect_error(
        FixtureExpectation(
            "removed ruff check lane",
            base,
            tracked,
            "tools/quality.sh does not run required quality lane 'ruff check'",
            replace(
                gates,
                quality_invocations=tuple(
                    lane for lane in gates.quality_invocations if lane != "ruff check"
                ),
            ),
        ),
        failures,
    )
    _expect_error(
        FixtureExpectation(
            "removed required tool invocation",
            base,
            tracked,
            "tools/quality.sh does not run required quality lane 'actionlint'",
            replace(
                gates,
                quality_invocations=tuple(
                    lane for lane in gates.quality_invocations if lane != "actionlint"
                ),
            ),
        ),
        failures,
    )
    _expect_error(
        FixtureExpectation(
            "coordinated lane removal",
            base,
            tracked,
            "tools/quality.sh required block is missing: 'actionlint'",
            replace(
                gates,
                quality_tools=tuple(
                    tool for tool in gates.quality_tools if tool != "actionlint"
                ),
                quality_invocations=tuple(
                    lane for lane in gates.quality_invocations if lane != "actionlint"
                ),
            ),
        ),
        failures,
    )
    _expect_error(
        FixtureExpectation(
            "unknown required tool",
            base,
            tracked,
            "tools/quality.sh required block includes unexpected: 'mystery-linter'",
            replace(
                gates,
                quality_tools=(
                    *(tool for tool in gates.quality_tools if tool != "actionlint"),
                    "mystery-linter",
                ),
            ),
        ),
        failures,
    )
    _expect_error(
        FixtureExpectation(
            "unknown executable command",
            base,
            tracked,
            "tools/quality.sh runs unknown command lane 'mystery-linter'",
            replace(
                gates,
                quality_invocations=(*gates.quality_invocations, "mystery-linter"),
            ),
        ),
        failures,
    )


def _selftest_codeql_parsers(failures: list[str]) -> None:
    """Exercise the CodeQL-cell parser and full-matrix key rejection."""
    matrix_cells = _parse_codeql_cells(
        "name: CodeQL\n"
        "jobs:\n"
        "  analyze:\n"
        "    strategy:\n"
        "      matrix:\n"
        "        include:\n"
        "          - language: c-cpp # trailing matrix note\n"
        "            build-mode: manual\n"
        "          - language: csharp\n"
        "            build-mode: manual\n"
        "          - language: python\n"
        "            build-mode: none\n"
        "          - language: actions\n"
        "            build-mode: none\n"
    )
    expected_cells = (
        CodeQLCell("c-cpp", "manual"),
        CodeQLCell("csharp", "manual"),
        CodeQLCell("python", "none"),
        CodeQLCell("actions", "none"),
    )
    _expect_value(failures, "CodeQL matrix parsing", matrix_cells, expected_cells)
    _selftest_codeql_scalars(failures)
    foreign_cells = _parse_codeql_cells(
        "jobs:\n"
        "  build:\n"
        "    strategy:\n"
        "      matrix:\n"
        "        include:\n"
        "          - language: python\n"
        "            build-mode: none\n"
    )
    _expect_value(failures, "a matrix outside jobs.analyze", foreign_cells, ())
    for label, workflow_text, needle in (
        (
            "an unsupported matrix key before include",
            (
                "jobs:\n"
                "  analyze:\n"
                "    strategy:\n"
                "      matrix:\n"
                "        fail-fast: false\n"
                "        include:\n"
                "          - language: python\n"
                "            build-mode: none\n"
            ),
            "unsupported CodeQL matrix key 'fail-fast'",
        ),
        (
            "a matrix-level language key",
            (
                "jobs:\n"
                "  analyze:\n"
                "    strategy:\n"
                "      matrix:\n"
                "        language: python\n"
                "        include:\n"
                "          - language: python\n"
                "            build-mode: none\n"
            ),
            "unsupported CodeQL matrix key 'language'",
        ),
        (
            "an extra include-item key",
            (
                "jobs:\n"
                "  analyze:\n"
                "    strategy:\n"
                "      matrix:\n"
                "        include:\n"
                "          - language: python\n"
                "            build-mode: none\n"
                "            grant: write\n"
            ),
            "unexpected keys: 'grant'",
        ),
        (
            "a repeated include-item key",
            (
                "jobs:\n"
                "  analyze:\n"
                "    strategy:\n"
                "      matrix:\n"
                "        include:\n"
                "          - language: python\n"
                "            build-mode: none\n"
                "            build-mode: none\n"
            ),
            "repeats key 'build-mode'",
        ),
        (
            "an include mapping instead of a list",
            (
                "jobs:\n"
                "  analyze:\n"
                "    strategy:\n"
                "      matrix:\n"
                "        include:\n"
                "          language: python\n"
                "          build-mode: none\n"
            ),
            "include value is not a list item",
        ),
    ):
        _expect_raises(
            failures,
            label,
            functools.partial(_parse_codeql_cells, workflow_text),
            needle,
        )


def _selftest_codeql_scalars(failures: list[str]) -> None:
    """Prove matrix scalars follow YAML comment and quote rules."""
    adjacent_cells = _parse_codeql_cells(
        _codeql_workflow(
            "          - language: python#not-a-comment\n            build-mode: none\n"
        )
    )
    _expect_value(
        failures,
        "adjacent-# matrix value",
        adjacent_cells,
        (CodeQLCell("python#not-a-comment", "none"),),
    )
    adjacent_errors = _codeql_set_errors(
        replace(_selftest_gates(), codeql_cells=adjacent_cells)
    )
    _expect_error_text(
        failures,
        "an adjacent-# language",
        adjacent_errors,
        "unexpected: 'python#not-a-comment'",
    )
    adjacent_mode_cells = _parse_codeql_cells(
        _codeql_workflow(
            "          - language: python\n            build-mode: none#not-a-comment\n"
        )
    )
    adjacent_mode_errors = _codeql_set_errors(
        replace(_selftest_gates(), codeql_cells=adjacent_mode_cells)
    )
    _expect_error_text(
        failures,
        "an adjacent-# build-mode",
        adjacent_mode_errors,
        "build-mode 'none#not-a-comment'",
    )
    quoted_cells = _parse_codeql_cells(
        _codeql_workflow(
            '          - language: "c-cpp" # trailing note\n'
            "            build-mode: 'manual'\n"
        )
    )
    _expect_value(
        failures,
        "quoted matrix scalars",
        quoted_cells,
        (CodeQLCell("c-cpp", "manual"),),
    )
    escaped_quote_cells = _parse_codeql_cells(
        _codeql_workflow(
            '          - language: "py\\"thon"\n            build-mode: none\n'
        )
    )
    _expect_value(
        failures,
        "escaped double-quoted matrix value",
        escaped_quote_cells,
        (CodeQLCell('py"thon', "none"),),
    )
    escaped_slash_cells = _parse_codeql_cells(
        _codeql_workflow(
            '          - language: "back\\\\slash"\n            build-mode: none\n'
        )
    )
    _expect_value(
        failures,
        "escaped backslash matrix value",
        escaped_slash_cells,
        (CodeQLCell("back\\slash", "none"),),
    )
    doubled_quote_cells = _parse_codeql_cells(
        _codeql_workflow(
            "          - language: 'c''-c'\n            build-mode: none\n"
        )
    )
    _expect_value(
        failures,
        "doubled single-quoted matrix value",
        doubled_quote_cells,
        (CodeQLCell("c'-c", "none"),),
    )
    for label, include_lines, needle in (
        (
            "a trailing character after a single-quoted scalar",
            "          - language: 'c-cpp'x\n            build-mode: none\n",
            "unsupported YAML quoting",
        ),
        (
            "a trailing plain token after a single-quoted scalar",
            ("          - language: 'c-cpp' trailing\n            build-mode: none\n"),
            "unsupported YAML scalar",
        ),
        (
            "a trailing character after a double-quoted scalar",
            '          - language: "c-cpp"x\n            build-mode: none\n',
            "unsupported YAML quoting",
        ),
        (
            "a trailing plain token after a double-quoted scalar",
            ('          - language: "c-cpp" trailing\n            build-mode: none\n'),
            "unsupported YAML scalar",
        ),
        (
            "an unterminated single-quoted scalar",
            "          - language: 'c-cpp\n            build-mode: none\n",
            "unterminated single-quoted",
        ),
        (
            "an unterminated double-quoted scalar",
            '          - language: "c-cpp\n            build-mode: none\n',
            "unterminated double-quoted",
        ),
        (
            "an unsupported double-quoted escape",
            '          - language: "c\\tcpp"\n            build-mode: none\n',
            "unsupported YAML escape",
        ),
        (
            "a missing scalar value",
            "          - language:\n            build-mode: none\n",
            "has no value",
        ),
        (
            "an unsupported flow scalar",
            "          - language: [python]\n            build-mode: none\n",
            "uses an unsupported YAML value",
        ),
        (
            "a malformed include item",
            "          - not-a-key-value\n",
            "malformed CodeQL matrix include item",
        ),
    ):
        _expect_raises(
            failures,
            label,
            functools.partial(_parse_codeql_cells, _codeql_workflow(include_lines)),
            needle,
        )


def _selftest_codeql_structure(failures: list[str]) -> None:
    """Exercise CodeQL job discovery, matrix shape, and include-list edges."""
    _expect_value(
        failures,
        "a workflow without jobs",
        _parse_codeql_cells("name: none\n"),
        (),
    )
    _expect_value(
        failures,
        "jobs without an analyze job",
        _parse_codeql_cells("jobs:\n  build:\n"),
        (),
    )
    _expect_value(
        failures,
        "an analyze job without a strategy",
        _parse_codeql_cells("jobs:\n  analyze:\n    steps:\n"),
        (),
    )
    _expect_value(
        failures,
        "a strategy without a matrix",
        _parse_codeql_cells(
            "jobs:\n  analyze:\n    strategy:\n      fail-fast: false\n"
        ),
        (),
    )
    _expect_value(
        failures,
        "a matrix block without an include list",
        _parse_codeql_cells(
            "jobs:\n  analyze:\n    strategy:\n      matrix:\nother:\n"
        ),
        (),
    )
    dedented_cells = _parse_codeql_cells(
        "jobs:\n"
        "  analyze:\n"
        "    strategy:\n"
        "      matrix:\n"
        "        include:\n"
        "          - language: python\n"
        "            build-mode: none\n"
        "\n"
        "other:\n"
    )
    _expect_value(
        failures,
        "matrix followed by a blank line and a dedented key",
        dedented_cells,
        (CodeQLCell("python", "none"),),
    )
    stray_cells = _parse_codeql_cells(
        "jobs:\n"
        "  analyze:\n"
        "    strategy:\n"
        "      matrix:\n"
        "        include:\n"
        "          - language: python\n"
        "            build-mode: none\n"
        "       stray: value\n"
        "other:\n"
    )
    _expect_value(
        failures,
        "a line at an intermediate matrix indent",
        stray_cells,
        (CodeQLCell("python", "none"),),
    )
    _expect_value(
        failures,
        "a matrix block with a leading blank line",
        _parse_codeql_cells(
            "jobs:\n  analyze:\n    strategy:\n      matrix:\n"
            "\n        include:\n          - language: python\n"
            "            build-mode: none\n"
        ),
        (CodeQLCell("python", "none"),),
    )
    for label, workflow_text, needle in (
        (
            "a matrix entry without a key separator",
            "jobs:\n  analyze:\n    strategy:\n      matrix:\n        failfast\n",
            "malformed CodeQL matrix entry",
        ),
        (
            "a matrix entry without a space after the key separator",
            ("jobs:\n  analyze:\n    strategy:\n      matrix:\n        include:[]\n"),
            "a mapping value needs a space after the key separator",
        ),
        (
            "a list item at the matrix mapping indent",
            (
                "jobs:\n  analyze:\n    strategy:\n      matrix:\n"
                "        - language: python\n"
            ),
            "the CodeQL matrix must be a mapping with one include list",
        ),
        (
            "a repeated include key",
            (
                "jobs:\n  analyze:\n    strategy:\n      matrix:\n"
                "        include:\n          - language: python\n"
                "            build-mode: none\n"
                "        include:\n          - language: python\n"
                "            build-mode: none\n"
            ),
            "repeats the include key",
        ),
        (
            "an include item missing build-mode",
            _codeql_workflow("          - language: python\n"),
            "missing keys: 'build-mode'",
        ),
    ):
        _expect_raises(
            failures,
            label,
            functools.partial(_parse_codeql_cells, workflow_text),
            needle,
        )


def _selftest_quality_parsers(failures: list[str]) -> None:
    """Exercise comment, probe, audit, and invocation lane parsing."""
    parsed_scripts = _parse_quality_scripts(
        "# python3 tools/commented.py\npython3 tools/check_docs.py\n"
        "  python3 tools/check_docs.py --selftest\n"
    )
    _expect_value(
        failures,
        "quality script parsing",
        parsed_scripts,
        ("check_docs",),
    )
    parsed_invocations = _parse_quality_invocations(
        "required=(\n"
        "  actionlint\n"
        "  ruff\n"
        ")\n"
        "array_values=(\n"
        "  'one'\n"
        "  'two'\n"
        ")\n"
        "helper() {\n"
        "  echo hi\n"
        "}\n"
        'case "$value" in\n'
        "  *.py | *.pyi)\n"
        "    echo python\n"
        "    ;;\n"
        "esac\n"
        "# ruff check commented.py\n"
        "  ruff check x.py\n"
        "ruff format --check x.py\n"
        "npm audit --audit-level=low\n"
        "cargo-audit audit --file x\n"
        "python3 tools/check_docs.py\n"
    )
    expected_invocations = (
        "ruff check",
        "ruff format",
        "npm audit",
        "cargo-audit audit",
    )
    analyzer_invocations = tuple(
        lane for lane in parsed_invocations if lane not in QUALITY_PLUMBING_COMMANDS
    )
    _expect_value(
        failures,
        "quality invocation parsing",
        analyzer_invocations,
        expected_invocations,
    )
    npm_lane = (
        "  cd tools/quality\n"
        "  npm audit --audit-level=low --package-lock-only --ignore-scripts "
        "--no-fund\n"
    )
    pip_lane = (
        "pip-audit --require-hashes --disable-pip --strict "
        "--progress-spinner off \\\n"
        "  -r tools/quality/requirements.txt\n"
    )
    probe = (
        'audit_selftest="$workdir/audit-selftest"\n'
        "if (\n"
        '  cd "$audit_selftest/npm"\n'
        "  npm audit --audit-level=low --package-lock-only --ignore-scripts "
        "--no-fund\n"
        "); then\n"
        "  exit 1\n"
        "fi\n"
        "if pip-audit --require-hashes --disable-pip --strict "
        "--progress-spinner off \\\n"
        '  -r "$audit_selftest/malformed-requirements.txt" >/dev/null 2>&1; '
        "then\n"
        "  exit 1\n"
        "fi\n"
    )
    audit_script = (
        "set -euo pipefail\n"
        "required=(\n  npm\n  pip-audit\n)\n"
        "(\n"
        f"{npm_lane}"
        ")\n"
        f"{pip_lane}"
        f"{probe}"
        "printf '== shell\\n'\n"
        "shellcheck -x tests/run.sh\n"
    )
    audit_errors = _quality_audit_lane_errors(audit_script)
    _expect_value(failures, "valid audit fixture", audit_errors, [])
    audit_invocations = tuple(
        lane
        for lane in _parse_quality_invocations(audit_script)
        if lane not in QUALITY_PLUMBING_COMMANDS
    )
    expected_audit_invocations = ("npm audit", "pip-audit", "shellcheck")
    _expect_value(
        failures,
        "probe-aware invocation parsing",
        audit_invocations,
        expected_audit_invocations,
    )
    mutations = (
        (
            "removed real npm audit lane",
            audit_script.replace(npm_lane, ""),
            "npm audit",
        ),
        (
            "removed real pip-audit lane",
            audit_script.replace(pip_lane, ""),
            "pip-audit",
        ),
        (
            "removed both real audit lanes",
            audit_script.replace(npm_lane, "").replace(pip_lane, ""),
            "exactly one production npm audit lane",
        ),
        (
            "masked npm audit failure",
            audit_script.replace(npm_lane, npm_lane.rstrip("\n") + " || true\n"),
            "must be exactly",
        ),
        (
            "masked pip-audit failure",
            audit_script.replace(
                pip_lane, pip_lane.rstrip("\n") + " >/dev/null 2>&1\n"
            ),
            "must be exactly",
        ),
        (
            "different requirements path",
            audit_script.replace(
                pip_lane,
                pip_lane.replace(
                    "tools/quality/requirements.txt",
                    "tools/quality/requirements-dev.txt",
                ),
            ),
            "must be exactly",
        ),
        (
            "nonzero npm audit masked by a subshell operator",
            audit_script.replace(
                f"{npm_lane})\n",
                f"{npm_lane}) || true\n",
            ),
            "must close with a bare ')'",
        ),
        (
            "nonzero pip-audit masked by an if condition",
            audit_script.replace(
                pip_lane,
                f"if true; then\n{pip_lane}fi\n",
            ),
            "pip-audit lane must run at the top level",
        ),
        (
            "nonzero audit masked by disabled errexit",
            audit_script.replace("set -euo pipefail\n", "set -euo pipefail\nset +e\n"),
            "disables errexit",
        ),
        (
            "npm audit nested in a conditional",
            audit_script.replace(f"(\n{npm_lane}", f"if\n(\n{npm_lane}"),
            "must not be nested in",
        ),
        (
            "audit command shadowed by a shell function",
            audit_script.replace(
                pip_lane,
                f"pip-audit() {{ return 0; }}\n{pip_lane}",
            ),
            "shadows an audit command",
        ),
        (
            "audit lanes skipped by an early exit",
            audit_script.replace(f"(\n{npm_lane}", f"exit 0\n(\n{npm_lane}"),
            "exits before the audit lanes",
        ),
        (
            "audit lanes run without errexit",
            audit_script.replace("set -euo pipefail\n", ""),
            "must enable errexit",
        ),
        (
            "npm audit outside its subshell",
            audit_script.replace(f"(\n{npm_lane})\n", npm_lane),
            "must run in a plain (...) subshell",
        ),
        (
            "npm audit not run from tools/quality",
            audit_script.replace("  cd tools/quality\n", "  cd tools\n"),
            "does not run from tools/quality",
        ),
        (
            "untokenizable npm audit lane",
            audit_script.replace("--no-fund", '--no-fund "'),
            "is not a tokenizable shell command",
        ),
        (
            "errexit only inside a conditional",
            audit_script.replace("set -euo pipefail\n", "if true; then\nset -e\nfi\n"),
            "must enable errexit",
        ),
    )
    for label, mutated, needle in mutations:
        _expect_error_text(
            failures,
            label,
            _quality_audit_lane_errors(mutated),
            needle,
        )
    _expect_raises(
        failures,
        "unterminated probe region",
        lambda: _quality_effective_lines("audit_selftest=x\nnpm audit\n"),
        "end marker",
    )
    _expect_raises(
        failures,
        "probe token outside its region",
        lambda: _quality_effective_lines("npm audit audit_selftest\n"),
        "outside its excluded region",
    )
    _expect_value(
        failures,
        "unterminated shell continuation",
        _quality_effective_lines("set -e \\\n"),
        ("set -e",),
    )
    _expect_raises(
        failures,
        "unmatched shell closer",
        lambda: _quality_block_depth((")",), 1),
        "cannot be followed",
    )


def _selftest_selector_parsers(failures: list[str]) -> None:
    """Exercise prefix, representative-path, and selector-collision parsing."""
    languages = _parse_languages(
        [
            {
                "name": "workflows",
                "kind": "config",
                "prefixes": [".github/workflows/", ".github/actions/"],
                "tools": ["actionlint"],
            },
            {
                "name": "text",
                "kind": "text",
                "names": ["LICENSE"],
                "tools": ["typos"],
            },
        ],
        [],
    )
    for action_path in (
        ".github/actions/new/action.yml",
        ".github/workflows/new.yml",
    ):
        _expect_value(
            failures,
            f"prefix mapping for {action_path}",
            _selected_language(action_path, languages),
            "workflows",
        )
    malformed_prefix = copy.deepcopy(_selftest_fixture()[0])
    malformed_prefix["language"].append(
        {
            "name": "bad-prefix",
            "kind": "config",
            "prefixes": ["relative"],
            "tools": ["typos"],
        }
    )
    prefix_errors = validate(
        malformed_prefix, _selftest_fixture()[1], _selftest_gates()
    )
    _expect_error_text(
        failures,
        "malformed prefix fixture",
        prefix_errors,
        "is not a repository-relative directory prefix",
    )
    selector_errors: list[str] = []
    selectors = _parse_languages(
        [
            {
                "name": "starlark",
                "kind": "code",
                "extensions": [".bzl", ".bazel"],
                "names": ["BUILD", "WORKSPACE"],
                "tools": ["buildifier"],
            },
            {
                "name": "yaml",
                "kind": "config",
                "extensions": [".yml", ".yaml"],
                "names": [".yamllint", ".clang-format", ".clang-tidy"],
                "paths": ["cmake/.gersemirc"],
                "tools": ["yamllint"],
            },
            {
                "name": "cargo",
                "kind": "config",
                "names": ["Cargo.toml"],
                "tools": ["typos"],
            },
            {
                "name": "toml",
                "kind": "config",
                "extensions": [".toml"],
                "tools": ["typos"],
            },
        ],
        selector_errors,
    )
    _expect_value(failures, "selector fixture", selector_errors, [])
    for path, expected in {
        "BUILD": "starlark",
        "WORKSPACE": "starlark",
        "pkg/WORKSPACE": "starlark",
        "pkg/custom.bazel": "starlark",
        "cmake/.gersemirc": "yaml",
        ".clang-format": "yaml",
        "pkg/.clang-format": "yaml",
        "pkg/.yamllint": "yaml",
        "config.yml": "yaml",
        "nested/config.yml": "yaml",
        "Cargo.toml": "cargo",
        "pkg/Cargo.toml": "cargo",
        "pyproject.toml": "toml",
    }.items():
        _expect_value(
            failures,
            f"selector mapping for {path}",
            _selected_language(path, selectors),
            expected,
        )
    for label, fixture, needle in (
        (
            "overlapping same-priority prefixes",
            [
                {
                    "name": "narrow",
                    "kind": "config",
                    "prefixes": [".github/workflows/"],
                    "tools": ["typos"],
                },
                {
                    "name": "wide",
                    "kind": "config",
                    "prefixes": [".github/"],
                    "tools": ["typos"],
                },
            ],
            "overlaps prefix selector",
        ),
        (
            "overlapping same-priority extensions",
            [
                {
                    "name": "archive",
                    "kind": "text",
                    "extensions": [".tar.gz"],
                    "tools": ["typos"],
                },
                {
                    "name": "gzip",
                    "kind": "text",
                    "extensions": [".gz"],
                    "tools": ["typos"],
                },
            ],
            "overlaps extension selector",
        ),
    ):
        overlap_errors: list[str] = []
        _parse_languages(fixture, overlap_errors)
        _expect_error_text(failures, label, overlap_errors, needle)


def _selftest_manifest_errors(failures: list[str]) -> None:
    """Exercise manifest structure, selector, and exclusion violations."""
    base, tracked = _selftest_fixture()
    gates = _selftest_gates()
    _expect_error_text(
        failures,
        "a non-table manifest root",
        validate([], tracked, gates),
        "manifest root must be a table",
    )
    unknown_keys = copy.deepcopy(base)
    unknown_keys["mystery"] = True
    _expect_error(
        FixtureExpectation(
            "unknown top-level keys",
            unknown_keys,
            tracked,
            "manifest has unknown keys",
            gates,
        ),
        failures,
    )
    wrong_version = copy.deepcopy(base)
    wrong_version["schema_version"] = 2
    _expect_error(
        FixtureExpectation(
            "wrong schema version",
            wrong_version,
            tracked,
            "schema_version must be 1",
            gates,
        ),
        failures,
    )
    no_language: dict[str, Any] = {"schema_version": 1}
    _expect_error(
        FixtureExpectation(
            "missing language array",
            no_language,
            tracked,
            "manifest has no language array",
            gates,
        ),
        failures,
    )
    non_list_language = copy.deepcopy(base)
    non_list_language["language"] = "nope"
    _expect_error(
        FixtureExpectation(
            "language array is not a list",
            non_list_language,
            tracked,
            "language must be an array of tables",
            gates,
        ),
        failures,
    )
    empty_language: dict[str, Any] = {"schema_version": 1, "language": []}
    _expect_error(
        FixtureExpectation(
            "empty language array",
            empty_language,
            tracked,
            "manifest has no language entries",
            gates,
        ),
        failures,
    )
    non_table_language: dict[str, Any] = {
        "schema_version": 1,
        "language": [42],
    }
    _expect_error(
        FixtureExpectation(
            "language entry is not a table",
            non_table_language,
            tracked,
            "language[0] must be a table",
            gates,
        ),
        failures,
    )
    for label, entry, needle in (
        (
            "language entry without a name",
            {"kind": "code", "extensions": [".zzz"], "tools": ["typos"]},
            "has no name",
        ),
        (
            "language entry with unknown keys",
            {
                "name": "odd",
                "kind": "code",
                "extensions": [".zzz"],
                "tools": ["typos"],
                "mystery": 1,
            },
            "has unknown keys",
        ),
        (
            "language entry with an unknown kind",
            {
                "name": "odd",
                "kind": "binary",
                "extensions": [".zzz"],
                "tools": ["typos"],
            },
            "has unknown kind",
        ),
        (
            "language entry whose tools are not a list",
            {"name": "odd", "kind": "code", "extensions": [".zzz"], "tools": "typos"},
            "tools must be a list of strings",
        ),
        (
            "language entry whose tools contain an empty string",
            {
                "name": "odd",
                "kind": "code",
                "extensions": [".zzz"],
                "tools": ["typos", ""],
            },
            "must contain only non-empty strings",
        ),
        (
            "language entry without selectors",
            {"name": "odd", "kind": "code", "tools": ["typos"]},
            "has no extensions, names, paths, or prefixes",
        ),
        (
            "language entry with an invalid extension",
            {"name": "odd", "kind": "code", "extensions": ["txt"], "tools": ["typos"]},
            "has invalid extension",
        ),
        (
            "language entry with a non-basename selector",
            {
                "name": "odd",
                "kind": "code",
                "names": ["dir/LICENSE"],
                "tools": ["typos"],
            },
            "is not a basename",
        ),
        (
            "language entry with an absolute path selector",
            {
                "name": "odd",
                "kind": "code",
                "paths": ["LICENSE"],
                "tools": ["typos"],
            },
            "is not repository-relative",
        ),
    ):
        manifest = copy.deepcopy(base)
        manifest["language"].append(entry)
        _expect_error(
            FixtureExpectation(label, manifest, tracked, needle, gates),
            failures,
        )
    non_list_exclusion = copy.deepcopy(base)
    non_list_exclusion["exclusion"] = "because"
    _expect_error(
        FixtureExpectation(
            "exclusion array is not a list",
            non_list_exclusion,
            tracked,
            "exclusion must be an array of tables",
            gates,
        ),
        failures,
    )
    non_table_exclusion = copy.deepcopy(base)
    non_table_exclusion["exclusion"] = [42]
    _expect_error(
        FixtureExpectation(
            "exclusion entry is not a table",
            non_table_exclusion,
            tracked,
            "exclusion[0] must be a table",
            gates,
        ),
        failures,
    )
    for exclusion_label, exclusion_entry, exclusion_needle in (
        (
            "exclusion entry with unknown keys",
            {"name": "extra", "reason": "because", "mystery": 1},
            "has unknown keys",
        ),
        (
            "exclusion entry without a name",
            {"reason": "because"},
            "has no name",
        ),
        (
            "duplicate exclusion name",
            {"name": "cppcheck", "reason": "again"},
            "duplicate exclusion name",
        ),
    ):
        manifest = copy.deepcopy(base)
        manifest["exclusion"].append(exclusion_entry)
        _expect_error(
            FixtureExpectation(
                exclusion_label, manifest, tracked, exclusion_needle, gates
            ),
            failures,
        )
    no_exclusion = copy.deepcopy(base)
    del no_exclusion["exclusion"]
    _expect_value(
        failures,
        "an absent exclusion array",
        validate(no_exclusion, tracked, gates),
        [],
    )


def _fake_git(stdout: bytes, returncode: int = 0, stderr: bytes = b"") -> mock.Mock:
    """Return a completed-process stand-in for the git inventory."""
    return mock.Mock(returncode=returncode, stdout=stdout, stderr=stderr)


def _selftest_tracked_files(failures: list[str]) -> None:
    """Exercise the git inventory success and fail-closed paths."""
    with mock.patch.object(subprocess, "run", return_value=_fake_git(b"a\0b\0")):
        _expect_value(failures, "git inventory", tracked_files(), ["a", "b"])
    with mock.patch.object(subprocess, "run", side_effect=OSError("boom")):
        _expect_raises(
            failures,
            "a git inventory runtime error",
            tracked_files,
            "cannot run git ls-files",
        )
    with mock.patch.object(
        subprocess,
        "run",
        return_value=_fake_git(b"", returncode=3, stderr=b"fatal\n"),
    ):
        _expect_raises(
            failures,
            "a failing git inventory",
            tracked_files,
            "git ls-files failed (3): fatal",
        )
    with mock.patch.object(
        subprocess,
        "run",
        return_value=_fake_git(b"\xff\0"),
    ):
        _expect_raises(
            failures,
            "a non-UTF-8 git inventory",
            tracked_files,
            "non-UTF-8 path",
        )
    with mock.patch.object(subprocess, "run", return_value=_fake_git(b"\0\0")):
        _expect_raises(
            failures,
            "an empty git inventory",
            tracked_files,
            "returned no tracked files",
        )


def _selftest_gate_sources() -> tuple[str, str]:
    """Return a valid CodeQL workflow and quality script for gate fixtures."""
    workflow = (
        "name: CodeQL\n"
        "jobs:\n"
        "  analyze:\n"
        "    strategy:\n"
        "      matrix:\n"
        "        include:\n"
        "          - language: c-cpp\n"
        "            build-mode: manual\n"
        "          - language: csharp\n"
        "            build-mode: manual\n"
        "          - language: python\n"
        "            build-mode: none\n"
        "          - language: actions\n"
        "            build-mode: none\n"
    )
    quality = (
        "set -euo pipefail\n"
        "required=(\n"
        "  # blocking tools\n"
        "  npm\n"
        "  pip-audit\n"
        ")\n"
        "python3 tools/check_docs.py\n"
        "bash tools/quality/gcc_compile.sh\n"
        "(\n"
        "  cd tools/quality\n"
        "  npm audit --audit-level=low --package-lock-only --ignore-scripts "
        "--no-fund\n"
        ")\n"
        "pip-audit --require-hashes --disable-pip --strict "
        "--progress-spinner off \\\n"
        "  -r tools/quality/requirements.txt\n"
    )
    return workflow, quality


def _selftest_configured_gates(failures: list[str]) -> None:
    """Exercise configured gate discovery from files and its failures."""
    workflow, quality = _selftest_gate_sources()
    with tempfile.TemporaryDirectory() as directory:
        root = Path(directory)
        workflow_path = root / "codeql.yml"
        quality_path = root / "quality.sh"
        workflow_path.write_text(workflow, encoding="utf-8")
        quality_path.write_text(quality, encoding="utf-8")
        gates = configured_gates(workflow_path, quality_path)
        _expect_value(
            failures,
            "configured CodeQL languages",
            gates.codeql_languages,
            ("c-cpp", "csharp", "python", "actions"),
        )
        _expect_value(
            failures,
            "configured quality tools",
            gates.quality_tools,
            ("npm", "pip-audit"),
        )
        _expect_value(
            failures,
            "configured quality scripts",
            gates.quality_scripts,
            ("check_docs",),
        )
        _expect_value(
            failures,
            "configured shell gate runners",
            gates.quality_shell_scripts,
            ("tools/quality/gcc_compile.sh",),
        )
        no_jobs = root / "no-jobs.yml"
        no_jobs.write_text("name: empty\n", encoding="utf-8")
        _expect_raises(
            failures,
            "a workflow without matrix cells",
            lambda: configured_gates(no_jobs, quality_path),
            "declares no matrix cells",
        )
        no_block = root / "no-block.sh"
        no_block.write_text("set -euo pipefail\n", encoding="utf-8")
        _expect_raises(
            failures,
            "a quality script without a required block",
            lambda: configured_gates(workflow_path, no_block),
            "no required-tool block",
        )
        empty_block = root / "empty-block.sh"
        empty_block.write_text("required=(\n)\n", encoding="utf-8")
        _expect_raises(
            failures,
            "a quality script with an empty required block",
            lambda: configured_gates(workflow_path, empty_block),
            "requires no tools",
        )
        no_scripts = root / "no-scripts.sh"
        no_scripts.write_text(
            quality.replace("python3 tools/check_docs.py\n", ""),
            encoding="utf-8",
        )
        _expect_raises(
            failures,
            "a quality script without Python checker lanes",
            lambda: configured_gates(workflow_path, no_scripts),
            "runs no Python checker lanes",
        )
        no_shell_scripts = root / "no-shell-scripts.sh"
        no_shell_scripts.write_text(
            quality.replace("bash tools/quality/gcc_compile.sh\n", ""),
            encoding="utf-8",
        )
        _expect_raises(
            failures,
            "a quality script without shell gate runners",
            lambda: configured_gates(workflow_path, no_shell_scripts),
            "runs no shell gate runners",
        )
        bad_audit = root / "bad-audit.sh"
        bad_audit.write_text(
            quality.replace("--audit-level=low", "--audit-level=high"),
            encoding="utf-8",
        )
        _expect_raises(
            failures,
            "a quality script with a weakened audit lane",
            lambda: configured_gates(workflow_path, bad_audit),
            "must be exactly",
        )
        _expect_raises(
            failures,
            "a missing CodeQL workflow",
            lambda: configured_gates(root / "missing.yml", quality_path),
            "cannot read the CodeQL workflow",
        )
        _expect_raises(
            failures,
            "a missing quality script",
            lambda: configured_gates(workflow_path, root / "missing.sh"),
            "cannot read the quality lanes",
        )


def _selftest_binding_helpers(failures: list[str]) -> None:
    """Exercise direct analyzer-binding helper edges and alias guards."""
    _expect_error_text(
        failures,
        "an unknown analyzer tool",
        _bound_quality_tool_errors("mystery-tool", "probe lane", [], set()),
        "maps to unknown analyzer tool",
    )
    _expect_error_text(
        failures,
        "an excluded analyzer tool",
        _bound_quality_tool_errors("ruff", "probe lane", [], {"ruff"}),
        "is excluded as 'ruff'",
    )
    _expect_error_text(
        failures,
        "an unbound analyzer tool",
        _bound_quality_tool_errors("ruff", "probe lane", [], set()),
        "is not bound to a manifest language class",
    )
    aliases = QUALITY_TOOL_ALIASES
    try:
        aliases["actionlint"] = "mystery-lane"
        lane_errors = _quality_lane_errors([], set())
    finally:
        del aliases["actionlint"]
    _expect_error_text(
        failures,
        "an aliased quality lane mapping to an unknown tool",
        lane_errors,
        "maps to unknown analyzer tool 'mystery-lane'",
    )


def _selftest_main(failures: list[str]) -> None:
    """Exercise the command-line paths without touching the real manifest."""
    base, tracked = _selftest_fixture()
    saved = {
        name: globals()[name]
        for name in ("configured_gates", "selftest", "tracked_files")
    }
    try:
        globals()["configured_gates"] = _selftest_gates
        globals()["selftest"] = lambda: 0
        globals()["tracked_files"] = lambda: list(tracked)
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            valid = root / "valid.toml"
            valid.write_text(_selftest_manifest_toml(base), encoding="utf-8")
            _expect_value(
                failures,
                "a valid manifest command",
                _quiet_main(["--manifest", str(valid)]),
                0,
            )
            malformed = root / "malformed.toml"
            malformed.write_text("not = toml [\n", encoding="utf-8")
            _expect_value(
                failures,
                "a malformed TOML command",
                _quiet_main(["--manifest", str(malformed)]),
                1,
            )
            _expect_value(
                failures,
                "a missing manifest command",
                _quiet_main(["--manifest", str(root / "missing.toml")]),
                1,
            )
            invalid = copy.deepcopy(base)
            invalid["language"][0]["tools"] = []
            invalid_path = root / "invalid.toml"
            invalid_path.write_text(_selftest_manifest_toml(invalid), encoding="utf-8")
            _expect_value(
                failures,
                "an invalid manifest command",
                _quiet_main(["--manifest", str(invalid_path)]),
                1,
            )
            _expect_value(
                failures,
                "the self-test command switch",
                _quiet_main(["--selftest"]),
                0,
            )
            globals()["tracked_files"] = lambda: _raise_manifest_error("inventory")
            _expect_value(
                failures,
                "an unreadable inventory command",
                _quiet_main(["--manifest", str(valid)]),
                1,
            )
    finally:
        globals().update(saved)
    runpy.run_path(
        str(Path(__file__)),
        run_name="check_analyzer_set_import_probe",
    )


def _selftest_parsers(failures: list[str]) -> None:
    """Exercise every configured-source and selector parser fixture."""
    _selftest_codeql_parsers(failures)
    _selftest_codeql_structure(failures)
    _selftest_quality_parsers(failures)
    _selftest_selector_parsers(failures)


def selftest() -> int:
    """Run the in-memory validator fixtures and report their status."""
    base, tracked = _selftest_fixture()
    gates = _selftest_gates()
    failures: list[str] = []

    valid_errors = validate(base, tracked, gates)
    _expect_value(failures, "valid fixture", valid_errors, [])

    _selftest_gate_guards(base, tracked, gates, failures)
    _selftest_manifest_errors(failures)
    _selftest_tracked_files(failures)
    _selftest_configured_gates(failures)
    _selftest_binding_helpers(failures)

    _expect_error(
        FixtureExpectation(
            "unmapped file",
            base,
            [*tracked, "src/extra.go"],
            "unmapped tracked file",
        ),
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
        FixtureExpectation(
            "duplicate language", duplicate, tracked, "duplicate language"
        ),
        failures,
    )

    empty_tools = copy.deepcopy(base)
    empty_tools["language"][0]["tools"] = []
    _expect_error(
        FixtureExpectation("empty tool list", empty_tools, tracked, "empty list"),
        failures,
    )

    unknown_tool = copy.deepcopy(base)
    unknown_tool["language"][0]["tools"] = ["not-a-real-tool"]
    _expect_error(
        FixtureExpectation("unknown tool", unknown_tool, tracked, "unknown tool"),
        failures,
    )

    unreasoned = copy.deepcopy(base)
    unreasoned["exclusion"][0]["reason"] = "   "
    _expect_error(
        FixtureExpectation(
            "unreasoned exclusion", unreasoned, tracked, "has no reason"
        ),
        failures,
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
        FixtureExpectation(
            "duplicate selector",
            duplicate_selector,
            tracked,
            "is claimed by both",
        ),
        failures,
    )

    omitted_codeql = copy.deepcopy(base)
    omitted_codeql["language"][2]["tools"].remove("codeql-python")
    _expect_error(
        FixtureExpectation(
            "omitted CodeQL binding",
            omitted_codeql,
            tracked,
            "configured CodeQL language 'python' requires tool 'codeql-python'",
        ),
        failures,
    )

    omitted_quality = copy.deepcopy(base)
    for language in omitted_quality["language"]:
        language["tools"] = [tool for tool in language["tools"] if tool != "actionlint"]
    _expect_error(
        FixtureExpectation(
            "omitted quality binding",
            omitted_quality,
            tracked,
            "configured quality lane 'actionlint'",
        ),
        failures,
    )

    excluded_quality = copy.deepcopy(base)
    excluded_quality["language"][6]["tools"].remove("actionlint")
    excluded_quality["exclusion"].append(
        {"name": "actionlint", "reason": "fixture exclusion"}
    )
    _expect_error(
        FixtureExpectation(
            "excluded quality lane",
            excluded_quality,
            tracked,
            "configured quality lane 'actionlint' is excluded",
        ),
        failures,
    )

    excluded_codeql = copy.deepcopy(base)
    excluded_codeql["exclusion"].append(
        {"name": "codeql-c-cpp", "reason": "fixture exclusion"}
    )
    _expect_error(
        FixtureExpectation(
            "excluded CodeQL tool",
            excluded_codeql,
            tracked,
            "configured CodeQL tool 'codeql-c-cpp' is excluded",
        ),
        failures,
    )

    for script, needle in (
        (
            "check_config",
            "quality script lane 'tools/check_config.py' is not bound",
        ),
        (
            "check_docs",
            "quality script lane 'tools/check_docs.py' is not bound",
        ),
        (
            "check_embedded_python",
            "quality script lane 'tools/check_embedded_python.py' is not bound",
        ),
        (
            "check_yaml_shell",
            "quality script lane 'tools/check_yaml_shell.py' is not bound",
        ),
    ):
        omitted_script = copy.deepcopy(base)
        for language in omitted_script["language"]:
            language["tools"] = [
                tool
                for tool in language["tools"]
                if tool != QUALITY_SCRIPT_TOOLS[script]
            ]
        _expect_error(
            FixtureExpectation(
                f"omitted script lane {script}",
                omitted_script,
                tracked,
                needle,
            ),
            failures,
        )

    _expect_error(
        FixtureExpectation(
            "missing script lane",
            base,
            tracked,
            "required quality script lane 'tools/check_embedded_python.py' is missing",
            ConfiguredGates(
                codeql_cells=gates.codeql_cells,
                quality_tools=gates.quality_tools,
                quality_scripts=("check_analyzer_set", "check_config", "check_docs"),
            ),
        ),
        failures,
    )
    _expect_error(
        FixtureExpectation(
            "unmapped script lane",
            base,
            tracked,
            "quality script lane 'tools/new_check.py' has no manifest tool binding",
            ConfiguredGates(
                codeql_cells=gates.codeql_cells,
                quality_tools=gates.quality_tools,
                quality_scripts=(*gates.quality_scripts, "new_check"),
            ),
        ),
        failures,
    )

    _selftest_parsers(failures)
    _selftest_reporting_probes(failures)
    _selftest_main(failures)

    return _report_failures(failures)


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
        print(  # noqa: T201 - CLI output
            f"analyzer-set: cannot read manifest or inventory: {error}",
            file=sys.stderr,
        )
        return 1
    except ManifestError as manifest_error:
        print(f"analyzer-set: {manifest_error}", file=sys.stderr)  # noqa: T201 - CLI output
        return 1
    errors = validate(manifest, tracked)
    if errors:
        for violation in errors:
            print(f"analyzer-set: {violation}", file=sys.stderr)  # noqa: T201 - CLI output
        return 1
    print(f"analyzer-set: {len(tracked)} tracked files covered by the closed manifest")  # noqa: T201 - CLI output
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
