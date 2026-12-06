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
Duplicate class names and duplicate selectors are rejected, so a file can never
match two classes at the same precedence level.

The configured gates are part of the contract.  The CodeQL matrix in
``.github/workflows/codeql.yml`` must name exactly the approved language and
build-mode pairs.  The executable tool lanes are read from ``tools/quality.sh``
and compared in both directions with a fixed registry that is independent of
the script's own ``required`` block: the block cannot drop a lane by deleting
it from both places, an extra lane cannot widen the set, and an unrecognized
executable command fails closed.  The Python checker scripts that the script
invokes are parsed separately.  Every configured lane must have a matching
blocking tool in the manifest; a required script lane that is missing or
unmapped fails closed.

``--selftest`` exercises the validator with in-memory fixtures for unmapped
files, duplicate languages, empty tool lists, unknown tools, unreasoned
exclusions, omitted and unknown gate bindings, coordinated lane removal,
CodeQL build-mode mutation, and directory-prefix path mapping.  It does not
read the real manifest or the working tree.
"""

from __future__ import annotations

import argparse
import copy
import re
import subprocess
import sys
import tomllib
from dataclasses import dataclass, replace
from pathlib import Path
from typing import Any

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
}
QUALITY_SCRIPT_VALIDATORS = frozenset({"check_analyzer_set"})
CODEQL_JOBS = re.compile(r"^(?P<indent>[ \t]*)jobs:[ \t]*(?:#.*)?$")
CODEQL_ANALYZE = re.compile(r"^(?P<indent>[ \t]*)analyze:[ \t]*(?:#.*)?$")
CODEQL_STRATEGY = re.compile(r"^(?P<indent>[ \t]*)strategy:[ \t]*(?:#.*)?$")
CODEQL_MATRIX = re.compile(r"^(?P<indent>[ \t]*)matrix:[ \t]*(?:#.*)?$")
CODEQL_INCLUDE = re.compile(r"^(?P<indent>[ \t]*)include:[ \t]*(?:#.*)?$")
CODEQL_ITEM = re.compile(r"^(?P<indent>[ \t]*)-[ \t]*(?P<rest>.*)$")
CODEQL_CELL_KEY = re.compile(
    r"^(?P<key>[A-Za-z-]+):[ \t]*(?P<value>[^\s#]+)[ \t]*(?:#.*)?$"
)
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


def _store_cell_key(cell: dict[str, str], content: str) -> None:
    """Store one ``key: value`` matrix cell entry when it is well-formed."""
    match = CODEQL_CELL_KEY.match(content)
    if match is not None:
        cell[match.group("key")] = match.group("value")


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
            _store_cell_key(current, item.group("rest").split("#", 1)[0].strip())
            continue
        if current is None:
            continue
        content = line.split("#", 1)[0].strip()
        if not content:
            continue
        if len(line) - len(line.lstrip(" \t")) <= include_indent:
            break
        _store_cell_key(current, content)
    return cells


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
    include = _find_regex_line(lines, matrix_index + 1, block_end, CODEQL_INCLUDE)
    if include is None:
        return ()
    include_index, include_indent = include
    cells = _matrix_item_cells(lines, include_index + 1, block_end, include_indent)
    return tuple(
        CodeQLCell(cell.get("language", ""), cell.get("build-mode", ""))
        for cell in cells
    )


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


def _parse_quality_invocations(text: str) -> tuple[str, ...]:
    """Return every shell command candidate in ``tools/quality.sh``."""
    block = QUALITY_REQUIRED_BLOCK.search(text)
    if block is not None:
        text = text[: block.start()] + text[block.end() :]
    lanes: list[str] = []
    in_array = False
    for line in text.splitlines():
        content = line.split("#", 1)[0].strip()
        if not content:
            continue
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
    invocations = _parse_quality_invocations(quality_text)
    return ConfiguredGates(cells, tuple(tools), scripts, invocations)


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
                "tools": ["shellcheck", "check-embedded-python"],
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
        ),
        quality_invocations=tuple(
            lane for lanes in EXPECTED_QUALITY_LANES.values() for lane in lanes
        ),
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


def _selftest_parsers(failures: list[str]) -> None:
    """Exercise the CodeQL-cell, checker-script, and executable-lane parsers."""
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
    if matrix_cells != expected_cells:
        failures.append(
            f"matrix parsing returned {matrix_cells!r}, expected {expected_cells!r}"
        )
    foreign_cells = _parse_codeql_cells(
        "jobs:\n"
        "  build:\n"
        "    strategy:\n"
        "      matrix:\n"
        "        include:\n"
        "          - language: python\n"
        "            build-mode: none\n"
    )
    if foreign_cells:
        failures.append(
            f"a matrix outside jobs.analyze was accepted: {foreign_cells!r}"
        )
    parsed_scripts = _parse_quality_scripts(
        "# python3 tools/commented.py\npython3 tools/check_docs.py\n"
        "  python3 tools/check_docs.py --selftest\n"
    )
    if parsed_scripts != ("check_docs",):
        failures.append(
            f"quality script parsing returned {parsed_scripts!r}, expected "
            "('check_docs',)"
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
    if analyzer_invocations != expected_invocations:
        failures.append(
            f"quality invocation parsing returned {analyzer_invocations!r}, "
            f"expected {expected_invocations!r}"
        )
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
        selected = _selected_language(action_path, languages)
        if selected != "workflows":
            failures.append(
                f"prefix mapping returned {selected!r} for {action_path!r}, "
                "expected 'workflows'"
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
    if not any(
        "is not a repository-relative directory prefix" in error
        for error in prefix_errors
    ):
        failures.append(
            f"malformed prefix fixture produced {prefix_errors!r}, expected a "
            "directory-prefix error"
        )


def selftest() -> int:
    """Run the in-memory validator fixtures and report their status."""
    base, tracked = _selftest_fixture()
    gates = _selftest_gates()
    failures: list[str] = []

    valid_errors = validate(base, tracked, gates)
    if valid_errors:
        failures.append(f"valid fixture rejected: {valid_errors}")

    _selftest_gate_guards(base, tracked, gates, failures)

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

    if failures:
        for failure in failures:
            print(f"analyzer-set selftest: {failure}", file=sys.stderr)  # noqa: T201 - CLI output
        return 1
    print(  # noqa: T201 - CLI output
        "analyzer-set selftest: ok (mapping, duplicate languages and selectors, "
        "empty and unknown tools, unreasoned exclusions, omitted and excluded "
        "gate bindings, exact CodeQL language/build-mode cells, fixed quality "
        "lane registry both directions, unknown command rejection, coordinated "
        "lane removal, script lanes, directory-prefix mapping)"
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
