#!/usr/bin/env python3
# Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
# SPDX-License-Identifier: CPAL-1.0
"""Validate authored JSON, JSONC, TOML, and MSBuild XML configuration files.

Parsing is strict where the format allows it: JSON rejects duplicate keys and
non-finite constants, JSONC blanks comments and trailing commas before the same
strict parse, and TOML uses the standard library's strict parser.  Targeted
checks then cover the authored configuration this repository relies on:
Markdownlint `default`/MD060, the exact .NET SDK pin in every `global.json`, the
Markdownlint and Prettier pins shared by `tools/quality/package.json` and its
lockfile, targeted schemas for `pyproject.toml`, `clippy.toml`, the analyzer
manifest, `.csproj`, `.props`, `.targets`, `.slnx`, and `NuGet.config`, and the
root element of every tracked MSBuild project.  Other authored TOML
(`Cargo.toml`, `lakefile.toml`, `REUSE.toml`, `typos.toml`) is parse-checked
only because its schema belongs to an external tool; a tracked `.taplo.toml`
is rejected until a reviewed validator exists; generic XML and other
`.config` files are well-formedness and root element checked only.  No general
JSON, TOML, or XML schema is enforced.
"""

from __future__ import annotations

import argparse
import contextlib
import functools
import io
import json
import runpy
import subprocess
import sys
import tempfile
import tomllib
import xml.etree.ElementTree as ET
from pathlib import Path
from typing import TYPE_CHECKING, Any
from unittest import mock

if TYPE_CHECKING:
    from collections.abc import Callable

ROOT = Path(__file__).resolve().parents[1]
JSON_SUFFIXES = {".json"}
MARKDOWNLINT_CONFIG = ".markdownlint-cli2.jsonc"
# Markdownlint 0.42.2 accepts only these MD060 styles.  `consistent`, used by
# earlier revisions of the config, is not a rule value: the rule then disables
# all three table checks while the quality gate still reports success.
MD060_STYLES = frozenset({"any", "aligned", "compact", "tight"})
# JSONC adds comments and trailing commas; both are removed before strict JSON
# parsing, so duplicate keys and non-finite constants are still rejected.
JSONC_SUFFIXES = {".jsonc"}
# Bazel writes a JSON lockfile whose suffix is not `.json`.
JSON_FILENAMES = {"MODULE.bazel.lock"}
TOML_SUFFIXES = {".toml"}
XML_SUFFIXES = {".csproj", ".props", ".slnx", ".targets", ".xml", ".config"}
GLOBAL_JSON = "global.json"
GLOBAL_SDK_VERSION = "11.0.100"
GLOBAL_ROLL_FORWARD = "disable"
QUALITY_PACKAGE = "tools/quality/package.json"
QUALITY_LOCKFILE = "package-lock.json"
QUALITY_PACKAGE_NAME = "mpmc-quality-tools"
MARKDOWNLINT_PACKAGE = "markdownlint-cli2"
PRETTIER_PACKAGE = "prettier"
NPM_FORMATTER_PACKAGES = (MARKDOWNLINT_PACKAGE, PRETTIER_PACKAGE)
XML_ROOT_ELEMENTS = {
    ".csproj": "Project",
    ".props": "Project",
    ".slnx": "Solution",
    ".targets": "Project",
    ".config": "configuration",
}
# Targeted TOML schemas cover the first-party gate configuration whose values
# are claims in the docs.  `tools/quality/analyzer-set.toml` is the closed
# analyzer manifest, and `pyproject.toml`/`clippy.toml` carry the Ruff, mypy,
# and Clippy pins.
PYPROJECT = "pyproject.toml"
PYPROJECT_TARGET_VERSION = "py311"
PYPROJECT_PYTHON_VERSION = "3.11"
PYPROJECT_LINE_LENGTH = 88
PYPROJECT_EXCLUDES = (
    ".bench",
    ".lake",
    "bazel-*",
    "build-*",
    "stage*",
    "target",
)
PYPROJECT_SELECT = "ALL"
PYPROJECT_IGNORES = ("COM812", "ISC001")
# Any other suppression surface is a policy revision.  Ruff honors these keys
# directly under [tool.ruff] (including deprecated aliases) and under
# [tool.ruff.lint]; the keys are rejected by presence in both tables, even with
# an empty value, so a later edit cannot fill them quietly.
PYPROJECT_FORBIDDEN = ("extend-ignore", "per-file-ignores", "extend-per-file-ignores")
CLIPPY_CONFIG = "clippy.toml"
CLIPPY_MSRV = "1.74"
ANALYZER_SET = "tools/quality/analyzer-set.toml"
ANALYZER_SET_SCHEMA = 1
ANALYZER_KINDS = frozenset({"code", "config", "docs", "text"})
ANALYZER_LANGUAGES = frozenset(
    {
        "c-cpp",
        "rust",
        "csharp",
        "python",
        "lean",
        "shell",
        "starlark",
        "yaml",
        "workflows",
        "markdown",
        "json",
        "toml",
        "cmake",
        "text",
        "repository-config",
    }
)
DOTNET_TARGET_FRAMEWORK = "net11.0"
DOTNET_LANG_VERSION = "15.0"
DOTNET_OUTPUT_TYPES = frozenset({"Exe", "Library", "WinExe"})
NUGET_AUDIT_CODES = ("NU1900", "NU1901", "NU1902", "NU1903", "NU1904", "NU1905")
# `.taplo.toml` is intentionally not tracked: `tools/quality.sh` runs
# `taplo lint --no-schema` over the TOML inputs, so the formatter/linter uses
# its built-in defaults.  A tracked `.taplo.toml` would be a reviewed policy
# change and must add a targeted validator here rather than bypassing the gate.
TAPLO_CONFIG = ".taplo.toml"


class ConfigError(ValueError):
    """A tracked configuration file is malformed or ambiguous."""


def tracked_files() -> list[Path]:
    """Return every tracked path as an absolute path under the repository root.

    A failed or empty enumeration is fatal: silently validating fewer files
    would let an unreadable or unlisted configuration escape the gate.
    """
    try:
        result = subprocess.run(
            ["git", "ls-files", "-z"],  # noqa: S607 - git is resolved from PATH
            cwd=ROOT,
            check=False,
            capture_output=True,
        )
    except OSError as error:
        msg = f"cannot run git ls-files: {error}"
        raise ConfigError(msg) from error
    if result.returncode != 0:
        detail = result.stderr.decode("utf-8", errors="replace").strip()
        msg = f"git ls-files failed ({result.returncode}): {detail}"
        raise ConfigError(msg)
    names = result.stdout.decode("utf-8").split("\0")
    paths = [ROOT / name for name in names if name]
    if not paths:
        msg = "git ls-files returned no tracked files"
        raise ConfigError(msg)
    return paths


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


def _load_json(text: str) -> object:
    """Parse strict JSON, rejecting duplicate keys and non-finite constants."""
    return json.loads(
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


def parse_jsonc(text: str) -> object:
    """Parse JSONC after blanking its comments and trailing commas."""
    return _load_json(strip_jsonc(text))


def _object(value: object, label: str) -> dict[str, Any]:
    """Return ``value`` as a JSON object or fail with the field label."""
    if not isinstance(value, dict):
        msg = f"{label} must be a JSON object"
        raise ConfigError(msg)
    return value


def validate_markdownlint_config(data: object) -> None:
    """Reject a Markdownlint config that disables or misconfigures MD060.

    The gate cannot treat an unknown style name as "no findings": Markdownlint
    0.42.2 turns every table check off for a value outside its accepted set.
    Requiring an explicit valid style makes that failure visible.
    """
    root = _object(data, MARKDOWNLINT_CONFIG)
    config = _object(root.get("config"), f"{MARKDOWNLINT_CONFIG} config")
    if config.get("default") is not True:
        msg = f"{MARKDOWNLINT_CONFIG} must keep default: true"
        raise ConfigError(msg)
    rule = config.get("MD060")
    if not isinstance(rule, dict):
        msg = f"{MARKDOWNLINT_CONFIG} must enable MD060 as an object"
        raise ConfigError(msg)
    style = rule.get("style")
    if style not in MD060_STYLES:
        options = ", ".join(sorted(MD060_STYLES))
        msg = (
            f"{MARKDOWNLINT_CONFIG} MD060.style must be one of {options}; got {style!r}"
        )
        raise ConfigError(msg)


def validate_global_json(data: object, label: str) -> None:
    """Require the exact .NET SDK pin documented for every `global.json`."""
    root = _object(data, label)
    sdk = _object(root.get("sdk"), f"{label} sdk")
    version = sdk.get("version")
    if version != GLOBAL_SDK_VERSION:
        msg = f"{label} sdk.version must be {GLOBAL_SDK_VERSION}; got {version!r}"
        raise ConfigError(msg)
    roll_forward = sdk.get("rollForward")
    if roll_forward != GLOBAL_ROLL_FORWARD:
        msg = (
            f"{label} sdk.rollForward must be {GLOBAL_ROLL_FORWARD}; "
            f"got {roll_forward!r}"
        )
        raise ConfigError(msg)


def _npm_pin(dependencies: object, package: str, label: str) -> str:
    """Return one formatter pin from a devDependencies object."""
    deps = _object(dependencies, label)
    pin = deps.get(package)
    if not isinstance(pin, str) or not pin:
        msg = f"{label} must pin {package}"
        raise ConfigError(msg)
    return pin


def _lock_packages(lock: object) -> dict[str, Any]:
    """Return the `packages` object of one npm lockfile."""
    root = _object(lock, QUALITY_LOCKFILE)
    return _object(root.get("packages"), f"{QUALITY_LOCKFILE} packages")


def validate_quality_package(data: object, lock: object) -> None:
    """Require the quality package and its lockfile to agree on the pin."""
    root = _object(data, QUALITY_PACKAGE)
    if root.get("name") != QUALITY_PACKAGE_NAME:
        msg = f"{QUALITY_PACKAGE} name must be {QUALITY_PACKAGE_NAME}"
        raise ConfigError(msg)
    if root.get("private") is not True:
        msg = f"{QUALITY_PACKAGE} must stay private"
        raise ConfigError(msg)
    packages = _lock_packages(lock)
    lock_root = _object(packages.get(""), f"{QUALITY_LOCKFILE} root package")
    for package in NPM_FORMATTER_PACKAGES:
        pin = _npm_pin(
            root.get("devDependencies"),
            package,
            f"{QUALITY_PACKAGE} devDependencies",
        )
        lock_pin = _npm_pin(
            lock_root.get("devDependencies"),
            package,
            f"{QUALITY_LOCKFILE} root devDependencies",
        )
        if lock_pin != pin:
            msg = (
                f"{QUALITY_LOCKFILE} pins {package} {lock_pin}, "
                f"but {QUALITY_PACKAGE} pins {pin}"
            )
            raise ConfigError(msg)
        installed = _object(
            packages.get(f"node_modules/{package}"),
            f"{QUALITY_LOCKFILE} {package} entry",
        )
        installed_version = installed.get("version")
        if installed_version != pin:
            msg = (
                f"{QUALITY_LOCKFILE} installs {package} "
                f"{installed_version!r}, but the pin is {pin}"
            )
            raise ConfigError(msg)


def validate_xml_root(root: ET.Element, label: str, suffix: str) -> None:
    """Require the known root element for an authored MSBuild file."""
    expected = XML_ROOT_ELEMENTS.get(suffix)
    if expected is None:
        return
    tag = root.tag.rsplit("}", 1)[-1]
    if tag != expected:
        msg = f"{label} root element must be {expected}; got {tag}"
        raise ConfigError(msg)


def _table(value: object, label: str) -> dict[str, Any]:
    """Return ``value`` as a TOML table or fail with its field label."""
    if not isinstance(value, dict):
        msg = f"{label} must be a TOML table"
        raise ConfigError(msg)
    return value


def _string(value: object, label: str) -> str:
    """Require a non-empty TOML string."""
    if not isinstance(value, str) or not value:
        msg = f"{label} must be a non-empty string"
        raise ConfigError(msg)
    return value


def _integer(value: object, label: str) -> int:
    """Require a TOML integer, rejecting booleans."""
    if isinstance(value, bool) or not isinstance(value, int):
        msg = f"{label} must be an integer"
        raise ConfigError(msg)
    return value


def _boolean(value: object, label: str) -> bool:
    """Require a TOML boolean."""
    if not isinstance(value, bool):
        msg = f"{label} must be a boolean"
        raise ConfigError(msg)
    return value


def _string_list(value: object, label: str) -> list[str]:
    """Require a list of non-empty TOML strings."""
    if not isinstance(value, list):
        msg = f"{label} must be a list of strings"
        raise ConfigError(msg)
    for item in value:
        _string(item, f"{label} entry")
    return value


def _required(table: dict[str, Any], key: str, label: str) -> object:
    """Return one required key from a TOML table."""
    if key not in table:
        msg = f"{label} must define {key}"
        raise ConfigError(msg)
    return table[key]


def _reject_ruff_suppressions(table: dict[str, Any], label: str) -> None:
    """Reject any Ruff suppression key by presence, even with an empty value."""
    for key in PYPROJECT_FORBIDDEN:
        if key in table:
            msg = (
                f"{PYPROJECT} {label}.{key} is not permitted; a suppression "
                "outside the two approved ignores is a policy revision"
            )
            raise ConfigError(msg)


def _validate_ruff_lint(lint: dict[str, Any]) -> None:
    """Assert the reviewed Ruff selection, ignores, and suppression keys."""
    selectors = _string_list(
        _required(lint, "select", f"{PYPROJECT} tool.ruff.lint"),
        f"{PYPROJECT} tool.ruff.lint.select",
    )
    if selectors != [PYPROJECT_SELECT]:
        msg = (
            f"{PYPROJECT} tool.ruff.lint.select must be [{PYPROJECT_SELECT!r}]; "
            f"got {selectors}"
        )
        raise ConfigError(msg)
    ignores = _string_list(
        _required(lint, "ignore", f"{PYPROJECT} tool.ruff.lint"),
        f"{PYPROJECT} tool.ruff.lint.ignore",
    )
    if set(ignores) != set(PYPROJECT_IGNORES):
        msg = (
            f"{PYPROJECT} tool.ruff.lint.ignore must be exactly "
            f"{list(PYPROJECT_IGNORES)}; got {ignores}"
        )
        raise ConfigError(msg)
    _reject_ruff_suppressions(lint, "tool.ruff.lint")


def validate_pyproject(data: object) -> None:
    """Assert the reviewed Ruff and mypy options in ``pyproject.toml``.

    These values are gate claims rather than a general schema: Ruff must select
    every rule and run with the Python 3.11 grammar and the documented 88-column
    limit, the two approved global ignores stay the reviewed exceptions, and no
    suppression key -- ``extend-ignore``, ``per-file-ignores``, or
    ``extend-per-file-ignores`` -- may appear under ``[tool.ruff]`` or
    ``[tool.ruff.lint]``.  mypy stays strict over the same grammar.  A new
    ignore, suppression key, or selector is a policy revision and must update
    this validator with its reason.
    """
    root = _table(data, PYPROJECT)
    tool = _table(_required(root, "tool", PYPROJECT), f"{PYPROJECT} tool")
    ruff = _table(
        _required(tool, "ruff", f"{PYPROJECT} tool"), f"{PYPROJECT} tool.ruff"
    )
    _reject_ruff_suppressions(ruff, "tool.ruff")
    target = _required(ruff, "target-version", f"{PYPROJECT} tool.ruff")
    if target != PYPROJECT_TARGET_VERSION:
        msg = (
            f"{PYPROJECT} tool.ruff.target-version must be "
            f"{PYPROJECT_TARGET_VERSION}; got {target!r}"
        )
        raise ConfigError(msg)
    line_length = _integer(
        _required(ruff, "line-length", f"{PYPROJECT} tool.ruff"),
        f"{PYPROJECT} tool.ruff.line-length",
    )
    if line_length != PYPROJECT_LINE_LENGTH:
        msg = (
            f"{PYPROJECT} tool.ruff.line-length must be "
            f"{PYPROJECT_LINE_LENGTH}; got {line_length}"
        )
        raise ConfigError(msg)
    excludes = _string_list(
        _required(ruff, "extend-exclude", f"{PYPROJECT} tool.ruff"),
        f"{PYPROJECT} tool.ruff.extend-exclude",
    )
    if set(excludes) != set(PYPROJECT_EXCLUDES):
        msg = (
            f"{PYPROJECT} tool.ruff.extend-exclude must be "
            f"{list(PYPROJECT_EXCLUDES)}; got {excludes}"
        )
        raise ConfigError(msg)
    lint = _table(
        _required(ruff, "lint", f"{PYPROJECT} tool.ruff"),
        f"{PYPROJECT} tool.ruff.lint",
    )
    _validate_ruff_lint(lint)
    formatter = _table(
        _required(ruff, "format", f"{PYPROJECT} tool.ruff"),
        f"{PYPROJECT} tool.ruff.format",
    )
    quote_style = _required(formatter, "quote-style", f"{PYPROJECT} tool.ruff.format")
    if quote_style != "double":
        msg = f'{PYPROJECT} tool.ruff.format.quote-style must be "double"'
        raise ConfigError(msg)
    mypy = _table(
        _required(tool, "mypy", f"{PYPROJECT} tool"), f"{PYPROJECT} tool.mypy"
    )
    files = _string_list(
        _required(mypy, "files", f"{PYPROJECT} tool.mypy"),
        f"{PYPROJECT} tool.mypy.files",
    )
    if files != ["tools"]:
        msg = f'{PYPROJECT} tool.mypy.files must be ["tools"]; got {files}'
        raise ConfigError(msg)
    python_version = _required(mypy, "python_version", f"{PYPROJECT} tool.mypy")
    if python_version != PYPROJECT_PYTHON_VERSION:
        msg = (
            f"{PYPROJECT} tool.mypy.python_version must be "
            f"{PYPROJECT_PYTHON_VERSION}; got {python_version!r}"
        )
        raise ConfigError(msg)
    if not _boolean(
        _required(mypy, "strict", f"{PYPROJECT} tool.mypy"),
        f"{PYPROJECT} tool.mypy.strict",
    ):
        msg = f"{PYPROJECT} tool.mypy.strict must be true"
        raise ConfigError(msg)


def validate_clippy(data: object) -> None:
    """Assert the Clippy MSRV claim in ``clippy.toml``.

    Clippy reads this file directly.  The one reviewed key is the minimum
    supported Rust version; an empty or non-string value would silently move the
    lint target.
    """
    root = _table(data, CLIPPY_CONFIG)
    msrv = _required(root, "msrv", CLIPPY_CONFIG)
    if msrv != CLIPPY_MSRV:
        msg = f"{CLIPPY_CONFIG} msrv must be {CLIPPY_MSRV}; got {msrv!r}"
        raise ConfigError(msg)


def _validate_language_entry(entry: object, lang_label: str) -> str:
    """Validate one analyzer language class and return its name."""
    lang = _table(entry, lang_label)
    name = _string(_required(lang, "name", lang_label), f"{lang_label} name")
    kind = _required(lang, "kind", lang_label)
    if kind not in ANALYZER_KINDS:
        msg = f"{lang_label} kind must be one of {sorted(ANALYZER_KINDS)}; got {kind!r}"
        raise ConfigError(msg)
    selectors = [
        key for key in ("extensions", "names", "paths", "prefixes") if key in lang
    ]
    if not selectors:
        msg = f"{lang_label} must define extensions, names, paths, or prefixes"
        raise ConfigError(msg)
    for key in selectors:
        _string_list(lang[key], f"{lang_label} {key}")
    tools = _string_list(_required(lang, "tools", lang_label), f"{lang_label} tools")
    if not tools:
        msg = f"{lang_label} tools must not be empty"
        raise ConfigError(msg)
    return name


def _validate_exclusion_entry(entry: object, exclusion_label: str) -> str:
    """Validate one analyzer exclusion and return its name."""
    exclusion = _table(entry, exclusion_label)
    name = _string(
        _required(exclusion, "name", exclusion_label),
        f"{exclusion_label} name",
    )
    _string(
        _required(exclusion, "reason", exclusion_label),
        f"{exclusion_label} reason",
    )
    return name


def validate_analyzer_set(data: object, label: str) -> None:
    """Assert the closed analyzer manifest's reviewed shape.

    The manifest is policy: every language class must name a unique language,
    a kind, a selector, and a blocking tool list, and every exclusion must carry
    a reason.  An unknown shape or a removed class would otherwise narrow the
    gate without a reviewed manifest change.
    """
    root = _table(data, label)
    version = _integer(
        _required(root, "schema_version", label), f"{label} schema_version"
    )
    if version != ANALYZER_SET_SCHEMA:
        msg = f"{label} schema_version must be {ANALYZER_SET_SCHEMA}; got {version}"
        raise ConfigError(msg)
    languages = _required(root, "language", label)
    if not isinstance(languages, list) or not languages:
        msg = f"{label} language must be a non-empty array of tables"
        raise ConfigError(msg)
    names = [
        _validate_language_entry(entry, f"{label} language[{index}]")
        for index, entry in enumerate(languages)
    ]
    if len(set(names)) != len(names):
        msg = f"{label} language names must be unique"
        raise ConfigError(msg)
    if set(names) != set(ANALYZER_LANGUAGES):
        msg = (
            f"{label} language names must be exactly {sorted(ANALYZER_LANGUAGES)}; "
            f"got {sorted(names)}"
        )
        raise ConfigError(msg)
    exclusions = _required(root, "exclusion", label)
    if not isinstance(exclusions, list) or not exclusions:
        msg = f"{label} exclusion must be a non-empty array of tables"
        raise ConfigError(msg)
    excluded = [
        _validate_exclusion_entry(entry, f"{label} exclusion[{index}]")
        for index, entry in enumerate(exclusions)
    ]
    if len(set(excluded)) != len(excluded):
        msg = f"{label} exclusion names must be unique"
        raise ConfigError(msg)


def _local_name(tag: str) -> str:
    """Return an XML tag without its namespace."""
    return tag.rsplit("}", 1)[-1]


def _xml_children(element: ET.Element, name: str) -> list[ET.Element]:
    """Return the direct children with the local tag ``name``."""
    return [child for child in element if _local_name(child.tag) == name]


def _xml_descendants(element: ET.Element, name: str) -> list[ET.Element]:
    """Return every descendant with the local tag ``name``."""
    return [child for child in element.iter() if _local_name(child.tag) == name]


def _xml_text(element: ET.Element, label: str) -> str:
    """Return one element's non-empty text."""
    text = (element.text or "").strip()
    if not text:
        msg = f"{label} must not be empty"
        raise ConfigError(msg)
    return text


def _xml_attribute(element: ET.Element, attribute: str, label: str) -> str:
    """Return one element's non-empty attribute."""
    value = (element.get(attribute) or "").strip()
    if not value:
        msg = f"{label} must have a non-empty {attribute} attribute"
        raise ConfigError(msg)
    return value


def _require_xml_child(element: ET.Element, name: str, label: str) -> ET.Element:
    """Return the single required direct child with the local tag ``name``."""
    children = _xml_children(element, name)
    if len(children) != 1:
        msg = f"{label} must contain exactly one <{name}> child"
        raise ConfigError(msg)
    return children[0]


def _require_single_xml_text(root: ET.Element, name: str, label: str) -> str:
    """Return the text of the single required descendant ``name``."""
    elements = _xml_descendants(root, name)
    if len(elements) != 1:
        msg = f"{label} must contain exactly one <{name}> element"
        raise ConfigError(msg)
    return _xml_text(elements[0], f"{label} <{name}>")


def validate_csproj(root: ET.Element, label: str) -> None:
    """Assert the reviewed SDK, target framework, and reference shapes."""
    sdk = _xml_attribute(root, "Sdk", label)
    if not sdk.startswith("Microsoft.NET.Sdk"):
        msg = f"{label} Sdk must be a Microsoft.NET.Sdk family; got {sdk}"
        raise ConfigError(msg)
    framework = _require_single_xml_text(root, "TargetFramework", label)
    if framework != DOTNET_TARGET_FRAMEWORK:
        msg = (
            f"{label} TargetFramework must be {DOTNET_TARGET_FRAMEWORK}; "
            f"got {framework}"
        )
        raise ConfigError(msg)
    for element in _xml_descendants(root, "OutputType"):
        value = _xml_text(element, f"{label} <OutputType>")
        if value not in DOTNET_OUTPUT_TYPES:
            msg = f"{label} <OutputType> must be one of {sorted(DOTNET_OUTPUT_TYPES)}"
            raise ConfigError(msg)
    for element in _xml_descendants(root, "IsPackable"):
        value = _xml_text(element, f"{label} <IsPackable>")
        if value not in {"true", "false"}:
            msg = f"{label} <IsPackable> must be true or false; got {value}"
            raise ConfigError(msg)
    for element in _xml_descendants(root, "ProjectReference"):
        include = _xml_attribute(element, "Include", f"{label} <ProjectReference>")
        if not include.endswith(".csproj"):
            msg = f"{label} <ProjectReference> Include must end in .csproj"
            raise ConfigError(msg)
    for element in _xml_descendants(root, "PackageReference"):
        reference = f"{label} <PackageReference>"
        _xml_attribute(element, "Include", reference)
        _xml_attribute(element, "Version", reference)


def validate_directory_build_props(root: ET.Element, label: str) -> None:
    """Assert the shared .NET build policy in ``Directory.Build.props``."""
    groups = _xml_children(root, "PropertyGroup")
    if not groups:
        msg = f"{label} must contain a <PropertyGroup> child"
        raise ConfigError(msg)
    values: dict[str, list[str]] = {}
    for group in groups:
        for child in group:
            values.setdefault(_local_name(child.tag), []).append(
                _xml_text(child, f"{label} <{_local_name(child.tag)}>")
            )
    required = {
        "TargetFramework": DOTNET_TARGET_FRAMEWORK,
        "LangVersion": DOTNET_LANG_VERSION,
        "Nullable": "enable",
        "TreatWarningsAsErrors": "true",
        "AnalysisLevel": "latest-all",
        "EnforceCodeStyleInBuild": "true",
        "NuGetAudit": "true",
        "NuGetAuditMode": "all",
        "NuGetAuditLevel": "low",
    }
    for key, expected in required.items():
        declarations = values.get(key, [])
        if expected not in declarations:
            msg = f"{label} <{key}> must be {expected}"
            raise ConfigError(msg)
        if any(value != expected for value in declarations):
            msg = (
                f"{label} <{key}> must be {expected} for every declaration; "
                f"got {', '.join(repr(value) for value in declarations)}"
            )
            raise ConfigError(msg)
    warnings = values.get("WarningsAsErrors", [])
    if not warnings:
        msg = f"{label} WarningsAsErrors must include {', '.join(NUGET_AUDIT_CODES)}"
        raise ConfigError(msg)
    for declaration in warnings:
        missing = [code for code in NUGET_AUDIT_CODES if code not in declaration]
        if missing:
            msg = (
                f"{label} WarningsAsErrors must include {', '.join(missing)} "
                "in every declaration"
            )
            raise ConfigError(msg)


def validate_props(root: ET.Element, label: str) -> None:
    """Require a PropertyGroup or ItemGroup in an authored MSBuild props file."""
    groups = _xml_children(root, "PropertyGroup") + _xml_children(root, "ItemGroup")
    if not groups:
        msg = f"{label} must contain a PropertyGroup or ItemGroup child"
        raise ConfigError(msg)


def validate_targets(root: ET.Element, label: str) -> None:
    """Require named targets in an authored MSBuild targets file."""
    targets = _xml_descendants(root, "Target")
    if not targets:
        msg = f"{label} must contain a <Target> element"
        raise ConfigError(msg)
    for target in targets:
        _xml_attribute(target, "Name", f"{label} <Target>")


def validate_slnx(root: ET.Element, label: str) -> None:
    """Require project entries with .csproj paths in a solution file."""
    projects = _xml_children(root, "Project")
    if not projects:
        msg = f"{label} must contain a <Project> child"
        raise ConfigError(msg)
    paths: list[str] = []
    for project in projects:
        path = _xml_attribute(project, "Path", f"{label} <Project>")
        if not path.endswith(".csproj"):
            msg = f"{label} <Project> Path must end in .csproj; got {path}"
            raise ConfigError(msg)
        paths.append(path)
    if len(set(paths)) != len(paths):
        msg = f"{label} <Project> Path entries must be unique"
        raise ConfigError(msg)


def validate_nuget_config(root: ET.Element, label: str) -> None:
    """Assert explicit restore and audit sources in ``NuGet.config``."""
    for section in ("packageSources", "auditSources"):
        parent = _require_xml_child(root, section, label)
        if not _xml_children(parent, "clear"):
            msg = f"{label} <{section}> must contain <clear/>"
            raise ConfigError(msg)
        adds = _xml_children(parent, "add")
        if not adds:
            msg = f"{label} <{section}> must contain at least one <add>"
            raise ConfigError(msg)
        keys: list[str] = []
        for add in adds:
            keys.append(_xml_attribute(add, "key", f"{label} <{section}> <add>"))
            value = _xml_attribute(add, "value", f"{label} <{section}> <add>")
            if not value.startswith("https://"):
                msg = f"{label} <{section}> source must be an https URL"
                raise ConfigError(msg)
        if len(set(keys)) != len(keys):
            msg = f"{label} <{section}> keys must be unique"
            raise ConfigError(msg)


def validate_xml_structure(
    root: ET.Element,
    label: str,
    suffix: str,
    name: str,
) -> None:
    """Apply the reviewed per-class XML shape assertions."""
    if suffix == ".csproj":
        validate_csproj(root, label)
    elif suffix == ".props":
        validate_props(root, label)
        if name == "Directory.Build.props":
            validate_directory_build_props(root, label)
    elif suffix == ".targets":
        validate_targets(root, label)
    elif suffix == ".slnx":
        validate_slnx(root, label)
    elif suffix == ".config" and name == "NuGet.config":
        validate_nuget_config(root, label)


def check_json(path: Path) -> None:
    """Parse one JSON file strictly and apply its targeted validation."""
    data = _load_json(path.read_text(encoding="utf-8"))
    label = path.name
    if path.name == GLOBAL_JSON:
        validate_global_json(data, label)
    elif path.relative_to(ROOT).as_posix() == QUALITY_PACKAGE:
        lock_path = path.with_name(QUALITY_LOCKFILE)
        validate_quality_package(
            data,
            _load_json(lock_path.read_text(encoding="utf-8")),
        )


def check_jsonc(path: Path) -> None:
    """Parse one JSONC file with comments and trailing commas allowed."""
    data = parse_jsonc(path.read_text(encoding="utf-8"))
    if path.name == MARKDOWNLINT_CONFIG:
        validate_markdownlint_config(data)


def check_toml(path: Path) -> None:
    """Parse one TOML file and apply its targeted schema assertions.

    Only the first-party gate configuration has a reviewed schema here.  Other
    TOML files (Cargo, Lake, REUSE, typos) are third-party manifests with
    evolving external schemas; they are parsed strictly, and duplicating an
    external schema would not be authoritative.  A `.taplo.toml` is rejected
    until a reviewed validator is added, so a new config cannot silently escape
    the gate.
    """
    data = tomllib.loads(path.read_text(encoding="utf-8"))
    relative = path.relative_to(ROOT).as_posix()
    if path.name == PYPROJECT:
        validate_pyproject(data)
    elif path.name == CLIPPY_CONFIG:
        validate_clippy(data)
    elif relative == ANALYZER_SET:
        validate_analyzer_set(data, relative)
    elif path.name == TAPLO_CONFIG:
        msg = (
            f"{relative}: no reviewed schema for .taplo.toml; add a targeted "
            "validator before tracking one"
        )
        raise ConfigError(msg)


def check_xml(path: Path) -> None:
    """Parse one tracked MSBuild XML/XML project file and check its shape."""
    # S314 is a false positive here: the input is this repository's tracked
    # build configuration, never untrusted XML, and ElementTree does not expand
    # external entities (an external entity reference is an undefined-entity
    # parse error), so there is no XXE path.
    root = ET.parse(path).getroot()  # noqa: S314 - repository-tracked build XML
    suffix = path.suffix.lower()
    label = path.name
    validate_xml_root(root, label, suffix)
    validate_xml_structure(root, label, suffix, path.name)


_JSONC_VALID = """{
  // A line comment with braces {} and brackets [].
  "url": "https://example.invalid//path",
  /* A block comment
     spanning two lines. */
  "list": [1, 2, 3,],
  "object": {"key": "value",},
  "escaped": "a\\\"b\\\\c",
}
"""

_JSONC_INVALID = {
    "unterminated block comment": '{"key": /* open',
    "double comma": '{"key": 1,,}',
    "empty array element": "[,]",
    "missing object value": '{"key": ,}',
    "duplicate key": '{"key": 1, "key": 2}',
    "non-finite number": '{"key": NaN}',
    "stray slash": '{"key": /}',
}

_MARKDOWNLINT_VALID = '{"config": {"default": true, "MD060": {"style": "compact"}}}'

_MARKDOWNLINT_INVALID = {
    "invalid style": (
        '{"config": {"default": true, "MD060": {"style": "consistent"}}}'
    ),
    "disabled rule": '{"config": {"default": true, "MD060": false}}',
    "missing style": '{"config": {"default": true, "MD060": {}}}',
    "boolean rule": '{"config": {"default": true, "MD060": true}}',
    "default not true": (
        '{"config": {"default": false, "MD060": {"style": "compact"}}}'
    ),
}

_GLOBAL_VALID = '{"sdk": {"version": "11.0.100", "rollForward": "disable"}}'

_GLOBAL_INVALID = {
    "wrong version": '{"sdk": {"version": "11.0.101", "rollForward": "disable"}}',
    "moving rollForward": (
        '{"sdk": {"version": "11.0.100", "rollForward": "latestFeature"}}'
    ),
    "missing sdk": '{"sdk": false}',
}

_FORMATTER_PINS = {MARKDOWNLINT_PACKAGE: "0.24.2", PRETTIER_PACKAGE: "3.10.2"}
_QUALITY_PACKAGE_VALID = {
    "name": QUALITY_PACKAGE_NAME,
    "private": True,
    "devDependencies": dict(_FORMATTER_PINS),
}
_QUALITY_LOCK_VALID = {
    "packages": {
        "": {"devDependencies": dict(_FORMATTER_PINS)},
        **{
            f"node_modules/{package}": {"version": pin}
            for package, pin in _FORMATTER_PINS.items()
        },
    }
}


def _quality_fixture(
    *,
    package: str = MARKDOWNLINT_PACKAGE,
    package_pin: str | None = None,
    lock_pin: str | None = None,
    installed: str | None = None,
) -> tuple[object, object]:
    """Return one package/lockfile fixture pair for the self-test."""
    package_pins = dict(_FORMATTER_PINS)
    lock_pins = dict(_FORMATTER_PINS)
    installed_pins = dict(_FORMATTER_PINS)
    if package_pin is not None:
        package_pins[package] = package_pin
    if lock_pin is not None:
        lock_pins[package] = lock_pin
    if installed is not None:
        installed_pins[package] = installed
    return (
        {
            "name": QUALITY_PACKAGE_NAME,
            "private": True,
            "devDependencies": package_pins,
        },
        {
            "packages": {
                "": {"devDependencies": lock_pins},
                **{
                    f"node_modules/{name}": {"version": pin}
                    for name, pin in installed_pins.items()
                },
            },
        },
    )


def _expect(
    condition: bool,  # noqa: FBT001 - the condition is the reported value
    message: str,
    failures: list[str],
) -> None:
    """Record ``message`` when ``condition`` is false."""
    if not condition:
        failures.append(message)


def _check_global_text(text: str) -> None:
    """Validate one `global.json` fixture from its JSON text."""
    validate_global_json(json.loads(text), GLOBAL_JSON)


def _check_clippy_text(text: str) -> None:
    """Validate one `clippy.toml` fixture from its TOML text."""
    validate_clippy(tomllib.loads(text))


def _check_markdownlint_text(text: str) -> None:
    """Validate one Markdownlint fixture from its JSON text."""
    validate_markdownlint_config(json.loads(text))


def _check_xml_root_text(text: str, label: str, suffix: str) -> None:
    """Validate one XML root fixture from its text."""
    # S314 is a false positive here: the input is a fixed self-test literal.
    validate_xml_root(ET.fromstring(text), label, suffix)  # noqa: S314 - fixture


def _check_xml_shape(
    validator: Callable[[ET.Element, str], None],
    text: str,
    label: str,
) -> None:
    """Run one XML shape validator over a text fixture."""
    # S314 is a false positive here: the input is a fixed self-test literal.
    validator(ET.fromstring(text), label)  # noqa: S314 - fixture


def _expect_accepted(
    label: str,
    action: Callable[[], object],
    failures: list[str],
) -> None:
    """Record a failure when a valid fixture raises a parse or config error."""
    try:
        action()
    except (OSError, ValueError, ConfigError, ET.ParseError) as error:
        failures.append(f"{label} rejected: {error}")


def _expect_rejected(
    label: str,
    action: Callable[[], object],
    failures: list[str],
) -> None:
    """Record a failure when an invalid fixture is accepted."""
    try:
        action()
    except (OSError, ValueError, ConfigError, ET.ParseError):
        return
    failures.append(f"invalid {label} accepted")


def _selftest_harness() -> list[str]:
    """Prove that the self-test expectation helpers report both outcomes."""
    failures: list[str] = []
    _expect_accepted("accepted probe", lambda: None, failures)
    _expect_rejected(
        "invalid probe",
        lambda: validate_global_json(None, GLOBAL_JSON),
        failures,
    )
    _expect(
        not failures,
        "self-test harness rejected a valid probe",
        failures,
    )
    rejected: list[str] = []
    _expect_rejected("accepted probe", lambda: None, rejected)
    _expect(
        rejected == ["invalid accepted probe accepted"],
        "self-test harness missed an accepted invalid fixture",
        failures,
    )
    accepted: list[str] = []
    _expect_accepted(
        "rejected probe",
        lambda: validate_global_json(None, GLOBAL_JSON),
        accepted,
    )
    _expect(
        len(accepted) == 1 and accepted[0].startswith("rejected probe rejected: "),
        "self-test harness missed a rejected valid fixture",
        failures,
    )
    conditions: list[str] = []
    _expect(False, "probe condition", conditions)  # noqa: FBT003 - probe literal
    _expect(True, "probe condition", conditions)  # noqa: FBT003 - probe literal
    _expect(
        conditions == ["probe condition"],
        "self-test harness mishandled conditions",
        failures,
    )
    return failures


def _captured(action: Callable[[], int]) -> tuple[int, str, str]:
    """Run ``action`` while capturing its standard output and error."""
    out = io.StringIO()
    err = io.StringIO()
    with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
        code = action()
    return code, out.getvalue(), err.getvalue()


def _write_fixture(directory: Path, name: str, text: str) -> Path:
    """Write one self-test fixture and return its path."""
    path = directory / name
    path.write_text(text, encoding="utf-8")
    return path


def _selftest_global_json() -> list[str]:
    """Return every failure of the `global.json` validation self-test."""
    failures: list[str] = []
    _expect_accepted(
        "valid global.json",
        lambda: validate_global_json(json.loads(_GLOBAL_VALID), GLOBAL_JSON),
        failures,
    )
    for label, text in _GLOBAL_INVALID.items():
        _expect_rejected(
            f"global.json ({label})",
            functools.partial(_check_global_text, text),
            failures,
        )
    return failures


def _selftest_quality_package() -> list[str]:
    """Return every failure of the quality package validation self-test."""
    failures: list[str] = []
    _expect_accepted(
        "valid quality package",
        lambda: validate_quality_package(_QUALITY_PACKAGE_VALID, _QUALITY_LOCK_VALID),
        failures,
    )
    invalid_packages = {
        "lockfile pin mismatch": _quality_fixture(lock_pin="0.24.1"),
        "installed version mismatch": _quality_fixture(installed="0.24.1"),
        "moving package pin": _quality_fixture(package_pin="latest"),
        "Prettier lockfile pin mismatch": _quality_fixture(
            package=PRETTIER_PACKAGE, lock_pin="3.10.1"
        ),
        "Prettier installed version mismatch": _quality_fixture(
            package=PRETTIER_PACKAGE, installed="3.10.1"
        ),
        "Prettier moving package pin": _quality_fixture(
            package=PRETTIER_PACKAGE, package_pin="^3.10.2"
        ),
        "missing package pin": (
            {
                "name": QUALITY_PACKAGE_NAME,
                "private": True,
                "devDependencies": {
                    PRETTIER_PACKAGE: _FORMATTER_PINS[PRETTIER_PACKAGE]
                },
            },
            _QUALITY_LOCK_VALID,
        ),
        "empty package pin": (
            {
                "name": QUALITY_PACKAGE_NAME,
                "private": True,
                "devDependencies": {**_FORMATTER_PINS, MARKDOWNLINT_PACKAGE: ""},
            },
            _QUALITY_LOCK_VALID,
        ),
        "wrong package name": (
            {
                "name": "other",
                "private": True,
                "devDependencies": dict(_FORMATTER_PINS),
            },
            _QUALITY_LOCK_VALID,
        ),
    }
    for label, (package, lock) in invalid_packages.items():
        _expect_rejected(
            f"quality package ({label})",
            functools.partial(validate_quality_package, package, lock),
            failures,
        )
    not_private = dict(_QUALITY_PACKAGE_VALID)
    not_private["private"] = False
    _expect_rejected(
        "non-private quality package",
        lambda: validate_quality_package(not_private, _QUALITY_LOCK_VALID),
        failures,
    )
    return failures


def _selftest_xml_roots() -> list[str]:
    """Return every failure of the MSBuild root-element validation self-test."""
    failures: list[str] = []
    valid = (
        ('<Project Sdk="Microsoft.NET.Sdk" />', "fixture.csproj", ".csproj"),
        ("<Solution />", "fixture.slnx", ".slnx"),
        ('<Project xmlns="urn:example" />', "fixture.props", ".props"),
        ("<configuration />", "NuGet.config", ".config"),
        ("<Project />", "fixture.xml", ".xml"),
    )
    for text, label, suffix in valid:
        _expect_accepted(
            f"valid XML root ({label})",
            functools.partial(_check_xml_root_text, text, label, suffix),
            failures,
        )
    invalid = (
        ("project root with props suffix", "<Target />", ".props"),
        ("project root with solution suffix", "<Project />", ".slnx"),
        ("project root with NuGet config suffix", "<Project />", ".config"),
    )
    for label, text, suffix in invalid:
        _expect_rejected(
            f"XML root ({label})",
            functools.partial(_check_xml_root_text, text, label, suffix),
            failures,
        )
    return failures


_PYPROJECT_VALID = """
[tool.ruff]
target-version = "py311"
line-length = 88
extend-exclude = [".bench", ".lake", "bazel-*", "build-*", "stage*", "target"]

[tool.ruff.lint]
select = ["ALL"]
ignore = ["COM812", "ISC001"]

[tool.ruff.format]
quote-style = "double"

[tool.mypy]
files = ["tools"]
python_version = "3.11"
strict = true
"""


def _selftest_toml_schemas() -> list[str]:
    """Return every failure of the targeted TOML schema self-test."""
    failures: list[str] = []
    pyproject: dict[str, Any] = tomllib.loads(_PYPROJECT_VALID)
    _expect_accepted(
        "valid pyproject.toml", lambda: validate_pyproject(pyproject), failures
    )
    pyproject_cases: dict[str, Callable[[dict[str, Any]], None]] = {
        "missing tool table": lambda data: data.pop("tool"),
        "wrong target version": lambda data: data["tool"]["ruff"].update(
            {"target-version": "py312"}
        ),
        "string line length": lambda data: data["tool"]["ruff"].update(
            {"line-length": "88"}
        ),
        "wrong line length": lambda data: data["tool"]["ruff"].update(
            {"line-length": 100}
        ),
        "narrowed select": lambda data: data["tool"]["ruff"]["lint"].update(
            {"select": ["E", "F"]}
        ),
        "unreviewed ignore": lambda data: data["tool"]["ruff"]["lint"]["ignore"].append(
            "S603"
        ),
        "narrowed extend-exclude": lambda data: data["tool"]["ruff"][
            "extend-exclude"
        ].remove("target"),
        "ruff extend-ignore suppression": lambda data: data["tool"]["ruff"].update(
            {"extend-ignore": ["S603"]}
        ),
        "empty ruff extend-ignore": lambda data: data["tool"]["ruff"].update(
            {"extend-ignore": []}
        ),
        "ruff per-file-ignores suppression": lambda data: data["tool"]["ruff"].update(
            {"per-file-ignores": {"tools/**": ["T201"]}}
        ),
        "ruff extend-per-file-ignores suppression": lambda data: data["tool"][
            "ruff"
        ].update({"extend-per-file-ignores": {"tools/**": ["T201"]}}),
        "lint extend-ignore suppression": lambda data: data["tool"]["ruff"][
            "lint"
        ].update({"extend-ignore": ["S603"]}),
        "empty lint extend-ignore": lambda data: data["tool"]["ruff"]["lint"].update(
            {"extend-ignore": []}
        ),
        "lint per-file-ignores suppression": lambda data: data["tool"]["ruff"][
            "lint"
        ].update({"per-file-ignores": {"tools/**": ["T201"]}}),
        "lint extend-per-file-ignores suppression": lambda data: data["tool"]["ruff"][
            "lint"
        ].update({"extend-per-file-ignores": {"tools/**": ["T201"]}}),
        "non-strict mypy": lambda data: data["tool"]["mypy"].update({"strict": False}),
        "non-boolean mypy strict": lambda data: data["tool"]["mypy"].update(
            {"strict": "yes"}
        ),
        "wrong mypy files": lambda data: data["tool"]["mypy"].update(
            {"files": ["src"]}
        ),
        "wrong mypy python version": lambda data: data["tool"]["mypy"].update(
            {"python_version": "3.12"}
        ),
        "wrong formatter quote": lambda data: data["tool"]["ruff"]["format"].update(
            {"quote-style": "single"}
        ),
        "non-list select": lambda data: data["tool"]["ruff"]["lint"].update(
            {"select": "ALL"}
        ),
    }
    for label, mutate in pyproject_cases.items():
        fixture = json.loads(json.dumps(pyproject))
        mutate(fixture)
        _expect_rejected(
            f"pyproject.toml ({label})",
            functools.partial(validate_pyproject, fixture),
            failures,
        )
    _expect_rejected(
        "pyproject.toml (non-table root)",
        lambda: validate_pyproject([pyproject]),
        failures,
    )
    _expect_accepted(
        "valid clippy.toml",
        lambda: validate_clippy(tomllib.loads('msrv = "1.74"\n')),
        failures,
    )
    for label, text in {
        "missing msrv": "avoid-breaking-exported-api = true\n",
        "non-string msrv": "msrv = 1.74\n",
        "moved msrv": 'msrv = "1.75"\n',
    }.items():
        _expect_rejected(
            f"clippy.toml ({label})",
            functools.partial(_check_clippy_text, text),
            failures,
        )
    _selftest_analyzer_schema(failures)
    return failures


def _selftest_analyzer_schema(failures: list[str]) -> None:
    """Exercise the analyzer manifest schema and the prefix selector form."""
    analyzer: dict[str, Any] = _analyzer_set_fixture()
    _expect_accepted(
        "valid analyzer-set.toml",
        lambda: validate_analyzer_set(analyzer, ANALYZER_SET),
        failures,
    )
    prefixed = json.loads(json.dumps(analyzer))
    prefixed["language"][0].pop("extensions")
    prefixed["language"][0]["prefixes"] = [".github/workflows/"]
    _expect_accepted(
        "directory-prefix selector",
        lambda: validate_analyzer_set(prefixed, ANALYZER_SET),
        failures,
    )
    analyzer_cases: dict[str, Callable[[dict[str, Any]], None]] = {
        "wrong schema version": lambda data: data.update({"schema_version": 2}),
        "unknown kind": lambda data: data["language"][0].update({"kind": "other"}),
        "missing selector": lambda data: data["language"][0].pop("extensions"),
        "empty tools": lambda data: data["language"][0].update({"tools": []}),
        "removed language": lambda data: data["language"].pop(),
        "duplicate language": lambda data: data["language"][1].update(
            {"name": data["language"][0]["name"]}
        ),
        "duplicate exclusion": lambda data: data["exclusion"].append(
            dict(data["exclusion"][0])
        ),
        "missing exclusion reason": lambda data: data["exclusion"][0].pop("reason"),
        "empty exclusion reason": lambda data: data["exclusion"][0].update(
            {"reason": ""}
        ),
        "empty language name": lambda data: data["language"][0].update({"name": ""}),
        "numeric language name": lambda data: data["language"][0].update({"name": 5}),
        "non-table language entry": lambda data: data["language"].append("text"),
        "empty language list": lambda data: data.update({"language": []}),
        "non-list language": lambda data: data.update({"language": {}}),
        "empty exclusion list": lambda data: data.update({"exclusion": []}),
        "non-list exclusion": lambda data: data.update({"exclusion": {}}),
    }
    for label, mutate in analyzer_cases.items():
        fixture = json.loads(json.dumps(analyzer))
        mutate(fixture)
        _expect_rejected(
            f"analyzer-set.toml ({label})",
            functools.partial(validate_analyzer_set, fixture, ANALYZER_SET),
            failures,
        )


def _analyzer_set_fixture() -> dict[str, Any]:
    """Return a minimal manifest fixture with every required language class."""
    return {
        "schema_version": ANALYZER_SET_SCHEMA,
        "language": [
            {
                "name": name,
                "kind": "code",
                "extensions": [".fixture"],
                "tools": ["tool"],
            }
            for name in sorted(ANALYZER_LANGUAGES)
        ],
        "exclusion": [{"name": "fixture-exclusion", "reason": "reviewed"}],
    }


_DIRECTORY_PROPS_VALID = (
    "<Project><PropertyGroup>"
    "<TargetFramework>net11.0</TargetFramework>"
    "<LangVersion>15.0</LangVersion><Nullable>enable</Nullable>"
    "<TreatWarningsAsErrors>true</TreatWarningsAsErrors>"
    "<AnalysisLevel>latest-all</AnalysisLevel>"
    "<EnforceCodeStyleInBuild>true</EnforceCodeStyleInBuild>"
    "<NuGetAudit>true</NuGetAudit>"
    "<NuGetAuditMode>all</NuGetAuditMode>"
    "<NuGetAuditLevel>low</NuGetAuditLevel>"
    "<WarningsAsErrors>NU1900;NU1901;NU1902;NU1903;NU1904;NU1905"
    "</WarningsAsErrors>"
    "</PropertyGroup></Project>"
)


def _validate_xml_fixture(root: ET.Element, name: str, suffix: str) -> None:
    """Apply the root and shape checks to one self-test XML fixture."""
    validate_xml_root(root, name, suffix)
    validate_xml_structure(root, name, suffix, name)


def _xml_fixture_validators() -> dict[str, tuple[ET.Element, str]]:
    """Return one valid ElementTree fixture per authored XML shape."""
    return {
        "csproj": (
            ET.fromstring(  # noqa: S314 - fixed self-test literal
                '<Project Sdk="Microsoft.NET.Sdk"><PropertyGroup>'
                "<TargetFramework>net11.0</TargetFramework>"
                "<OutputType>Exe</OutputType><IsPackable>false</IsPackable>"
                "</PropertyGroup><ItemGroup>"
                '<ProjectReference Include="Fixture.csproj" />'
                '<PackageReference Include="Fixture" Version="1.0.0" />'
                "</ItemGroup></Project>"
            ),
            "fixture.csproj",
        ),
        "props": (
            ET.fromstring(  # noqa: S314 - fixed self-test literal
                "<Project><PropertyGroup><TargetFramework>net11.0"
                "</TargetFramework></PropertyGroup></Project>"
            ),
            "fixture.props",
        ),
        "directory props": (
            ET.fromstring(_DIRECTORY_PROPS_VALID),  # noqa: S314 - fixed literal
            "Directory.Build.props",
        ),
        "targets": (
            ET.fromstring(  # noqa: S314 - fixed self-test literal
                '<Project><Target Name="Fixture" /></Project>'
            ),
            "fixture.targets",
        ),
        "slnx": (
            ET.fromstring(  # noqa: S314 - fixed self-test literal
                '<Solution><Project Path="Fixture.csproj" /></Solution>'
            ),
            "fixture.slnx",
        ),
        "nuget": (
            ET.fromstring(  # noqa: S314 - fixed self-test literal
                "<configuration>"
                "<packageSources><clear />"
                '<add key="nuget.org" value="https://api.nuget.org/v3/index.json" />'
                "</packageSources>"
                "<auditSources><clear />"
                '<add key="nuget.org" value="https://api.nuget.org/v3/index.json" />'
                "</auditSources>"
                "</configuration>"
            ),
            "NuGet.config",
        ),
        "generic xml": (
            ET.fromstring("<Project />"),  # noqa: S314 - fixed literal
            "fixture.xml",
        ),
    }


def _selftest_xml_shapes() -> list[str]:
    """Return every failure of the per-class XML shape self-test."""
    failures: list[str] = []
    for label, (root, name) in _xml_fixture_validators().items():
        suffix = _suffix_for(name)
        _expect_accepted(
            f"valid XML shape ({label})",
            functools.partial(_validate_xml_fixture, root, name, suffix),
            failures,
        )
    invalid = {
        "csproj without SDK": (
            validate_csproj,
            (
                "<Project><PropertyGroup><TargetFramework>net11.0"
                "</TargetFramework></PropertyGroup></Project>"
            ),
        ),
        "csproj without target framework": (
            validate_csproj,
            '<Project Sdk="Microsoft.NET.Sdk"><PropertyGroup /></Project>',
        ),
        "csproj with moving framework": (
            validate_csproj,
            (
                '<Project Sdk="Microsoft.NET.Sdk"><PropertyGroup>'
                "<TargetFramework>net10.0</TargetFramework>"
                "</PropertyGroup></Project>"
            ),
        ),
        "csproj with empty target framework": (
            validate_csproj,
            (
                '<Project Sdk="Microsoft.NET.Sdk"><PropertyGroup>'
                "<TargetFramework> </TargetFramework>"
                "</PropertyGroup></Project>"
            ),
        ),
        "csproj with foreign SDK": (
            validate_csproj,
            (
                '<Project Sdk="Other.Sdk"><PropertyGroup>'
                "<TargetFramework>net11.0</TargetFramework>"
                "</PropertyGroup></Project>"
            ),
        ),
        "csproj with unknown output type": (
            validate_csproj,
            (
                '<Project Sdk="Microsoft.NET.Sdk"><PropertyGroup>'
                "<TargetFramework>net11.0</TargetFramework>"
                "<OutputType>Module</OutputType>"
                "</PropertyGroup></Project>"
            ),
        ),
        "csproj with unknown is-packable": (
            validate_csproj,
            (
                '<Project Sdk="Microsoft.NET.Sdk"><PropertyGroup>'
                "<TargetFramework>net11.0</TargetFramework>"
                "<IsPackable>maybe</IsPackable>"
                "</PropertyGroup></Project>"
            ),
        ),
        "csproj with foreign project reference": (
            validate_csproj,
            (
                '<Project Sdk="Microsoft.NET.Sdk"><PropertyGroup>'
                "<TargetFramework>net11.0</TargetFramework></PropertyGroup>"
                '<ItemGroup><ProjectReference Include="Fixture.dll" />'
                "</ItemGroup></Project>"
            ),
        ),
        "csproj reference without version": (
            validate_csproj,
            (
                '<Project Sdk="Microsoft.NET.Sdk"><PropertyGroup>'
                "<TargetFramework>net11.0</TargetFramework></PropertyGroup>"
                '<ItemGroup><PackageReference Include="Fixture" />'
                "</ItemGroup></Project>"
            ),
        ),
        "props without group": (
            validate_props,
            "<Project />",
        ),
        "props with only an item group": (
            validate_directory_build_props,
            "<Project><ItemGroup /></Project>",
        ),
        "directory props without audit": (
            validate_directory_build_props,
            (
                "<Project><PropertyGroup>"
                "<TargetFramework>net11.0</TargetFramework>"
                "<LangVersion>15.0</LangVersion><Nullable>enable</Nullable>"
                "<TreatWarningsAsErrors>true</TreatWarningsAsErrors>"
                "</PropertyGroup></Project>"
            ),
        ),
        "directory props without warnings": (
            validate_directory_build_props,
            _DIRECTORY_PROPS_VALID.replace(
                "<WarningsAsErrors>NU1900;NU1901;NU1902;NU1903;NU1904;NU1905"
                "</WarningsAsErrors>",
                "",
            ),
        ),
        "directory props with incomplete warnings": (
            validate_directory_build_props,
            _DIRECTORY_PROPS_VALID.replace(
                "NU1900;NU1901;NU1902;NU1903;NU1904;NU1905", "NU1900"
            ),
        ),
        "directory props with contradictory override": (
            validate_directory_build_props,
            (
                "<Project><PropertyGroup>"
                "<TargetFramework>net11.0</TargetFramework>"
                "<LangVersion>15.0</LangVersion><Nullable>enable</Nullable>"
                "<TreatWarningsAsErrors>true</TreatWarningsAsErrors>"
                "<AnalysisLevel>latest-all</AnalysisLevel>"
                "<EnforceCodeStyleInBuild>true</EnforceCodeStyleInBuild>"
                "<NuGetAudit>true</NuGetAudit>"
                "<NuGetAuditMode>all</NuGetAuditMode>"
                "<NuGetAuditLevel>low</NuGetAuditLevel>"
                "<WarningsAsErrors>NU1900;NU1901;NU1902;NU1903;NU1904;NU1905"
                "</WarningsAsErrors>"
                "</PropertyGroup><PropertyGroup>"
                "<AnalysisLevel>latest</AnalysisLevel>"
                "</PropertyGroup></Project>"
            ),
        ),
        "targets without name": (
            validate_targets,
            "<Project><Target /></Project>",
        ),
        "targets without a target": (
            validate_targets,
            "<Project />",
        ),
        "slnx with non-project path": (
            validate_slnx,
            '<Solution><Project Path="Fixture.dll" /></Solution>',
        ),
        "slnx without project": (
            validate_slnx,
            "<Solution />",
        ),
        "slnx with duplicate paths": (
            validate_slnx,
            (
                '<Solution><Project Path="Fixture.csproj" />'
                '<Project Path="Fixture.csproj" /></Solution>'
            ),
        ),
        "NuGet config without audit sources": (
            validate_nuget_config,
            (
                "<configuration><packageSources><clear />"
                '<add key="nuget.org" value="https://api.nuget.org/v3/index.json" />'
                "</packageSources></configuration>"
            ),
        ),
        "NuGet config without clear": (
            validate_nuget_config,
            (
                "<configuration><packageSources>"
                '<add key="nuget.org" value="https://api.nuget.org/v3/index.json" />'
                "</packageSources><auditSources><clear />"
                '<add key="nuget.org" value="https://api.nuget.org/v3/index.json" />'
                "</auditSources></configuration>"
            ),
        ),
        "NuGet config without add": (
            validate_nuget_config,
            (
                "<configuration><packageSources><clear /></packageSources>"
                "<auditSources><clear />"
                '<add key="nuget.org" value="https://api.nuget.org/v3/index.json" />'
                "</auditSources></configuration>"
            ),
        ),
        "NuGet config with duplicate keys": (
            validate_nuget_config,
            (
                "<configuration><packageSources><clear />"
                '<add key="nuget.org" value="https://api.nuget.org/v3/index.json" />'
                '<add key="nuget.org" value="https://api.nuget.org/v3/index.json" />'
                "</packageSources><auditSources><clear />"
                '<add key="nuget.org" value="https://api.nuget.org/v3/index.json" />'
                "</auditSources></configuration>"
            ),
        ),
        "NuGet config with insecure source": (
            validate_nuget_config,
            (
                "<configuration><packageSources><clear />"
                '<add key="local" value="http://example.invalid/index.json" />'
                "</packageSources><auditSources><clear />"
                '<add key="nuget.org" value="https://api.nuget.org/v3/index.json" />'
                "</auditSources></configuration>"
            ),
        ),
    }
    for label, (validator, text) in invalid.items():
        _expect_rejected(
            f"XML shape ({label})",
            functools.partial(_check_xml_shape, validator, text, label),
            failures,
        )
    return failures


def _suffix_for(name: str) -> str:
    """Return the configuration suffix for one self-test fixture name."""
    if name.endswith(".props"):
        return ".props"
    return "." + name.rsplit(".", 1)[-1]


def _selftest_files() -> list[str]:
    """Exercise the tracked-file readers against valid and broken fixtures."""
    failures: list[str] = []
    with tempfile.TemporaryDirectory(dir=ROOT) as directory:
        base = Path(directory)

        _expect_accepted(
            "global.json file",
            lambda: check_json(_write_fixture(base, "global.json", _GLOBAL_VALID)),
            failures,
        )
        _expect_rejected(
            "global.json file",
            lambda: check_json(_write_fixture(base, "global.json", '{"sdk": false}')),
            failures,
        )
        _expect_accepted(
            "generic JSON file",
            lambda: check_json(_write_fixture(base, "fixture.json", "{}")),
            failures,
        )
        _expect_accepted(
            "quality package file",
            lambda: check_json(ROOT / QUALITY_PACKAGE),
            failures,
        )
        _expect_accepted(
            "Markdownlint JSONC file",
            lambda: check_jsonc(
                _write_fixture(base, MARKDOWNLINT_CONFIG, _MARKDOWNLINT_VALID)
            ),
            failures,
        )
        _expect_accepted(
            "generic JSONC file",
            lambda: check_jsonc(_write_fixture(base, "fixture.jsonc", "{}")),
            failures,
        )
        _expect_rejected(
            "JSONC file",
            lambda: check_jsonc(_write_fixture(base, "broken.jsonc", '{"key": 1,,}')),
            failures,
        )
        _expect_accepted(
            "pyproject.toml file",
            lambda: check_toml(ROOT / PYPROJECT),
            failures,
        )
        _expect_accepted(
            "clippy.toml file",
            lambda: check_toml(ROOT / CLIPPY_CONFIG),
            failures,
        )
        _expect_accepted(
            "analyzer-set.toml file",
            lambda: check_toml(ROOT / ANALYZER_SET),
            failures,
        )
        _expect_rejected(
            ".taplo.toml file",
            lambda: check_toml(_write_fixture(base, TAPLO_CONFIG, "[fixture]\n")),
            failures,
        )
        _expect_accepted(
            "generic TOML file",
            lambda: check_toml(_write_fixture(base, "fixture.toml", "value = 1\n")),
            failures,
        )
        _expect_rejected(
            "TOML file",
            lambda: check_toml(_write_fixture(base, "broken.toml", "value =\n")),
            failures,
        )
        _expect_accepted(
            "generic XML file",
            lambda: check_xml(_write_fixture(base, "fixture.xml", "<Project />")),
            failures,
        )
        _expect_rejected(
            "XML file",
            lambda: check_xml(_write_fixture(base, "broken.csproj", "<Project")),
            failures,
        )
        counts = {"json": 0, "jsonc": 0, "toml": 0, "xml": 0}
        fixtures = {
            "count.json": "{}",
            "count.jsonc": "{}",
            "count.toml": "value = 1\n",
            "count.xml": "<fixture />",
        }
        for name, text in fixtures.items():
            error = _check_file(_write_fixture(base, name, text), counts)
            _expect(error is None, f"_check_file rejected {name}: {error}", failures)
        error = _check_file(_write_fixture(base, "MODULE.bazel.lock", "{}"), counts)
        _expect(
            error is None,
            f"_check_file rejected the Bazel lockfile: {error}",
            failures,
        )
        unknown = _check_file(_write_fixture(base, "fixture.txt", "text"), counts)
        _expect(
            unknown is None,
            f"_check_file rejected an unknown suffix: {unknown}",
            failures,
        )
        _expect(
            counts == {"json": 2, "jsonc": 1, "toml": 1, "xml": 1},
            f"_check_file counted {counts}",
            failures,
        )
        for name, text in {
            "broken.json": "{",
            "broken.toml": "value =",
            "broken.xml": "<broken",
        }.items():
            error = _check_file(_write_fixture(base, name, text), counts)
            _expect(error is not None, f"_check_file accepted {name}", failures)
        missing = _check_file(base / "missing.json", counts)
        _expect(missing is not None, "_check_file ignored a missing file", failures)
        good = _write_fixture(base, "tracked.json", "{}")
        broken = _write_fixture(base, "tracked-broken.json", "{")
        module = sys.modules[__name__]
        with mock.patch.object(module, "tracked_files", return_value=[good, broken]):
            errors, tracked_counts = _validate_tracked_files()
        _expect(
            len(errors) == 1,
            "_validate_tracked_files missed a violation",
            failures,
        )
        _expect(
            tracked_counts == {"json": 1, "jsonc": 0, "toml": 0, "xml": 0},
            f"_validate_tracked_files counted {tracked_counts}",
            failures,
        )
    _expect(bool(tracked_files()), "git ls-files returned no tracked files", failures)
    with mock.patch.object(subprocess, "run", side_effect=OSError("probe")):
        _expect_rejected("git ls-files OSError", tracked_files, failures)
    with mock.patch.object(
        subprocess, "run", return_value=mock.Mock(returncode=1, stderr=b"probe")
    ):
        _expect_rejected("git ls-files failure", tracked_files, failures)
    with mock.patch.object(
        subprocess,
        "run",
        return_value=mock.Mock(returncode=0, stdout=b"", stderr=b""),
    ):
        _expect_rejected("empty git ls-files", tracked_files, failures)
    listed = mock.Mock(returncode=0, stdout=b"a.json\0\0b.toml\0", stderr=b"")
    with mock.patch.object(subprocess, "run", return_value=listed):
        names = tracked_files()
    _expect(
        names == [ROOT / "a.json", ROOT / "b.toml"],
        f"git ls-files name filtering failed: {names}",
        failures,
    )
    return failures


def _selftest_cli() -> list[str]:
    """Exercise the CLI entry points and their reporting paths."""
    failures: list[str] = []
    module = sys.modules[__name__]
    with tempfile.TemporaryDirectory(dir=ROOT) as directory:
        base = Path(directory)
        valid_props = _write_fixture(
            base, "Directory.Build.props", _DIRECTORY_PROPS_VALID
        )
        broken_props = _write_fixture(base, "Broken.Build.props", "<Project />")
        code, out, _ = _captured(lambda: main(["--directory-props", str(valid_props)]))
        _expect(
            code == 0 and "reviewed .NET build policy" in out,
            "the valid --directory-props path failed",
            failures,
        )
        code, _, err = _captured(lambda: main(["--directory-props", str(broken_props)]))
        _expect(
            code == 1 and "config:" in err,
            "the invalid --directory-props path failed",
            failures,
        )
    counts = {"json": 1, "jsonc": 2, "toml": 3, "xml": 4}
    tracked = mock.Mock(return_value=([], counts))
    with (
        mock.patch.object(module, "_selftest_failures", return_value=[]),
        mock.patch.object(module, "_validate_tracked_files", tracked),
    ):
        code, out, _ = _captured(lambda: main([]))
        _expect(
            code == 0
            and "config: validated 1 JSON, 2 JSONC, 3 TOML, 4 XML files" in out,
            "the successful full run failed",
            failures,
        )
        tracked.return_value = (["probe: bad"], counts)
        code, _, err = _captured(lambda: main([]))
        _expect(
            code == 1 and "probe: bad" in err,
            "the invalid full run failed",
            failures,
        )
        tracked.side_effect = ConfigError("probe failure")
        code, _, err = _captured(lambda: main([]))
        _expect(
            code == 1 and "config: probe failure" in err,
            "the tracked-file enumeration error path failed",
            failures,
        )
    with mock.patch.object(module, "_selftest_failures", return_value=["probe"]):
        code, _, err = _captured(lambda: main([]))
        _expect(
            code == 1 and "config: selftest failed: probe" in err,
            "the main self-test failure path failed",
            failures,
        )
        code, _, err = _captured(selftest)
        _expect(
            code == 1 and "selftest: probe" in err,
            "the self-test failure path failed",
            failures,
        )
    return failures


def _load_import(path: str) -> None:
    """Load one module file without running its CLI entry point."""
    runpy.run_path(path, run_name="_check_config_selftest_import")


def _selftest_importable() -> list[str]:
    """Prove that the module can be loaded without invoking the CLI."""
    failures: list[str] = []
    _expect_accepted("importable module", lambda: _load_import(__file__), failures)
    _expect_rejected(
        "missing module",
        lambda: _load_import(str(ROOT / "missing-check-config-selftest.py")),
        failures,
    )
    return failures


def _selftest_quality() -> list[str]:
    """Return every failure of the targeted configuration self-test."""
    return (
        _selftest_global_json()
        + _selftest_quality_package()
        + _selftest_xml_roots()
        + _selftest_toml_schemas()
        + _selftest_xml_shapes()
    )


def _selftest_failures() -> list[str]:
    """Return every failure of the configuration self-test."""
    failures: list[str] = []
    _expect_accepted("valid JSONC", lambda: parse_jsonc(_JSONC_VALID), failures)
    _expect(
        "https://example.invalid//path" in strip_jsonc(_JSONC_VALID),
        "comment stripping altered a JSON string",
        failures,
    )
    for label, text in _JSONC_INVALID.items():
        _expect_rejected(
            f"JSONC ({label})",
            functools.partial(parse_jsonc, text),
            failures,
        )
    _expect_accepted(
        "valid Markdownlint config",
        lambda: validate_markdownlint_config(json.loads(_MARKDOWNLINT_VALID)),
        failures,
    )
    for label, text in _MARKDOWNLINT_INVALID.items():
        _expect_rejected(
            f"Markdownlint config ({label})",
            functools.partial(_check_markdownlint_text, text),
            failures,
        )
    failures.extend(_selftest_quality())
    failures.extend(_selftest_files())
    failures.extend(_selftest_cli())
    failures.extend(_selftest_importable())
    failures.extend(_selftest_harness())
    return failures


def selftest() -> int:
    """Run the configuration checker's offline self-test."""
    failures = _selftest_failures()
    if failures:
        for failure in failures:
            print(f"selftest: {failure}", file=sys.stderr)  # noqa: T201 - CLI output
        return 1
    print(  # noqa: T201 - CLI output
        "config selftest: ok (JSONC comments, trailing commas, strict rejection, "
        "Markdownlint MD060, global.json SDK pin, formatter pins, TOML schemas, "
        "XML project/config shapes, XML root)"
    )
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


def _validate_directory_props_file(path: Path) -> int:
    """Validate one Directory.Build.props-shaped file and print the result."""
    try:
        root = ET.parse(path).getroot()  # noqa: S314 - authored input
        name = path.name
        validate_xml_root(root, name, _suffix_for(name))
        validate_directory_build_props(root, name)
    except (OSError, ET.ParseError, ValueError, ConfigError) as error:
        print(f"config: {path}: {error}", file=sys.stderr)  # noqa: T201 - CLI output
        return 1
    print(f"config: {path} has the reviewed .NET build policy")  # noqa: T201 - CLI output
    return 0


def main(argv: list[str] | None = None) -> int:
    """Validate every tracked configuration file and print per-type counts.

    Returns 1 after printing all violations to stderr, 0 when every tracked
    JSON, JSONC, TOML, and MSBuild XML file parses.
    """
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument(
        "--selftest",
        action="store_true",
        help="run the offline configuration self-test",
    )
    parser.add_argument(
        "--directory-props",
        type=Path,
        metavar="FILE",
        help="validate one Directory.Build.props-shaped file and exit",
    )
    args = parser.parse_args(argv)
    if args.directory_props is not None:
        return _validate_directory_props_file(args.directory_props)
    if args.selftest:
        return selftest()
    failures = _selftest_failures()
    if failures:
        for failure in failures:
            print(f"config: selftest failed: {failure}", file=sys.stderr)  # noqa: T201 - CLI output
        return 1

    try:
        errors, counts = _validate_tracked_files()
    except ConfigError as error:
        print(f"config: {error}", file=sys.stderr)  # noqa: T201 - CLI output
        return 1
    if errors:
        print("\n".join(errors), file=sys.stderr)  # noqa: T201 - CLI output
        return 1

    print(  # noqa: T201 - CLI output
        "config: validated "
        f"{counts['json']} JSON, {counts['jsonc']} JSONC, "
        f"{counts['toml']} TOML, {counts['xml']} XML files"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
