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
lockfile, and the root element of every tracked MSBuild project.  No general
JSON, TOML, or XML schema is enforced.
"""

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
    """Parse one TOML file with the standard library parser."""
    tomllib.loads(path.read_text(encoding="utf-8"))


def check_xml(path: Path) -> None:
    """Parse one tracked MSBuild XML/XML project file and check its root."""
    # S314 is a false positive here: the input is this repository's tracked
    # build configuration, never untrusted XML, and ElementTree does not expand
    # external entities (an external entity reference is an undefined-entity
    # parse error), so there is no XXE path.
    root = ET.parse(path).getroot()  # noqa: S314 - repository-tracked build XML
    validate_xml_root(root, path.name, path.suffix.lower())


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


def _selftest_global_json() -> list[str]:
    """Return every failure of the `global.json` validation self-test."""
    failures: list[str] = []
    try:
        validate_global_json(json.loads(_GLOBAL_VALID), GLOBAL_JSON)
    except (ValueError, ConfigError) as error:
        failures.append(f"valid global.json rejected: {error}")
    for label, text in _GLOBAL_INVALID.items():
        try:
            validate_global_json(json.loads(text), GLOBAL_JSON)
        except (ValueError, ConfigError):
            continue
        failures.append(f"invalid global.json accepted: {label}")
    return failures


def _selftest_quality_package() -> list[str]:
    """Return every failure of the quality package validation self-test."""
    failures: list[str] = []
    try:
        validate_quality_package(_QUALITY_PACKAGE_VALID, _QUALITY_LOCK_VALID)
    except (ValueError, ConfigError) as error:
        failures.append(f"valid quality package rejected: {error}")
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
    }
    for label, (package, lock) in invalid_packages.items():
        try:
            validate_quality_package(package, lock)
        except (ValueError, ConfigError):
            continue
        failures.append(f"invalid quality package accepted: {label}")
    not_private = dict(_QUALITY_PACKAGE_VALID)
    not_private["private"] = False
    try:
        validate_quality_package(not_private, _QUALITY_LOCK_VALID)
    except (ValueError, ConfigError):
        pass
    else:
        failures.append("non-private quality package accepted")
    return failures


def _selftest_xml_roots() -> list[str]:
    """Return every failure of the MSBuild root-element validation self-test."""
    failures: list[str] = []
    valid = (
        ('<Project Sdk="Microsoft.NET.Sdk" />', "fixture.csproj", ".csproj"),
        ("<Solution />", "fixture.slnx", ".slnx"),
        ('<Project xmlns="urn:example" />', "fixture.props", ".props"),
        ("<configuration />", "NuGet.config", ".config"),
    )
    for text, label, suffix in valid:
        try:
            validate_xml_root(
                # S314 is a false positive: these are fixed, in-process
                # self-test literals that never contain entity declarations.
                ET.fromstring(text),  # noqa: S314 - fixed self-test literal
                label,
                suffix,
            )
        except (ValueError, ConfigError) as error:
            failures.append(f"valid XML root rejected: {error}")
    invalid = (
        ("project root with props suffix", "<Target />", ".props"),
        ("project root with solution suffix", "<Project />", ".slnx"),
        ("project root with NuGet config suffix", "<Project />", ".config"),
    )
    for label, text, suffix in invalid:
        try:
            validate_xml_root(
                # S314 is a false positive: fixed, in-process self-test
                # literals without entity declarations.
                ET.fromstring(text),  # noqa: S314 - fixed self-test literal
                label,
                suffix,
            )
        except ConfigError:
            continue
        failures.append(f"invalid XML root accepted: {label}")
    return failures


def _selftest_quality() -> list[str]:
    """Return every failure of the targeted configuration self-test."""
    return _selftest_global_json() + _selftest_quality_package() + _selftest_xml_roots()


def _selftest_failures() -> list[str]:
    """Return every failure of the configuration self-test."""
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
    try:
        validate_markdownlint_config(json.loads(_MARKDOWNLINT_VALID))
    except (ValueError, ConfigError) as error:
        failures.append(f"valid Markdownlint config rejected: {error}")
    for label, text in _MARKDOWNLINT_INVALID.items():
        try:
            validate_markdownlint_config(json.loads(text))
        except (ValueError, ConfigError):
            continue
        failures.append(f"invalid Markdownlint config accepted: {label}")
    failures.extend(_selftest_quality())
    return failures


def selftest() -> int:
    """Run the configuration checker's offline self-test."""
    failures = _selftest_failures()
    if failures:
        for failure in failures:
            print(f"selftest: {failure}", file=sys.stderr)
        return 1
    print(
        "config selftest: ok (JSONC comments, trailing commas, strict rejection, "
        "Markdownlint MD060, global.json SDK pin, formatter pins, XML root)"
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
    args = parser.parse_args(argv)
    if args.selftest:
        return selftest()
    failures = _selftest_failures()
    if failures:
        for failure in failures:
            print(f"config: selftest failed: {failure}", file=sys.stderr)
        return 1

    try:
        errors, counts = _validate_tracked_files()
    except ConfigError as error:
        print(f"config: {error}", file=sys.stderr)
        return 1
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
