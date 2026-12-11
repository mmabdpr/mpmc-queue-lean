#!/usr/bin/env python3
# Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
# SPDX-License-Identifier: CPAL-1.0
"""Rewrite the staged crate's Cargo.toml include list for packaging.

The Rust package smoke copies the crate into a temporary stage; Cargo cannot
include files outside the crate root, so the stage replaces the include list
with one that names the copied ``native/`` tree.  This helper owns that rewrite
so the file processing is a tracked, linted module with explicit encodings,
and the shell keeps control of staging and Cargo.
"""

from __future__ import annotations

import re
import sys
import tempfile
from pathlib import Path

INCLUDE_BLOCK = """include = [
    "Cargo.toml",
    "Cargo.lock",
    "build.rs",
    "src/**",
    "tests/**",
    "native/**",
    "README.md",
    "LICENSE",
    "NOTICE",
    "CHANGELOG.md",
]"""
INCLUDE_PATTERN = re.compile(
    r"^include = \[.*?^\]",
    re.MULTILINE | re.DOTALL,
)
ARGUMENT_COUNT = 1
_SELFTEST_OK = 0
_SELFTEST_MANIFEST_ERROR = 1
_SELFTEST_ARGUMENT_ERROR = 2

_SELFTEST_CARGO = """[package]
name = "fixture"
include = [
    "outside/**",
]
"""

_SELFTEST_EXPECTED = f"""[package]
name = "fixture"
{INCLUDE_BLOCK}
"""


def _require(condition: object, message: str) -> None:
    """Raise a deterministic selftest failure when a check does not hold."""
    if not condition:
        raise SystemExit(message)


def _selftest() -> int:
    """Exercise the rewrite, missing-include, and argument-count paths."""
    with tempfile.TemporaryDirectory() as directory:
        root = Path(directory)
        manifest = root / "Cargo.toml"
        manifest.write_text(_SELFTEST_CARGO, encoding="utf-8")
        _require(main([str(manifest)]) == _SELFTEST_OK, "the include rewrite failed")
        _require(
            manifest.read_text(encoding="utf-8") == _SELFTEST_EXPECTED,
            "the rewritten manifest does not carry the staged include list",
        )
        no_include = root / "no-include.toml"
        no_include.write_text('[package]\nname = "fixture"\n', encoding="utf-8")
        _require(
            main([str(no_include)]) == _SELFTEST_MANIFEST_ERROR,
            "a manifest without an include list was accepted",
        )
        _require(
            main([]) == _SELFTEST_ARGUMENT_ERROR,
            "a missing manifest argument was accepted",
        )
        _require(
            main(["first", "second"]) == _SELFTEST_ARGUMENT_ERROR,
            "extra manifest arguments were accepted",
        )
        saw_failure = False
        try:
            _require(condition=False, message="expected selftest failure")
        except SystemExit:
            saw_failure = True
        _require(
            condition=saw_failure, message="the selftest failure path did not raise"
        )
    print("package_rust_cargo selftest: ok")  # noqa: T201 - CLI output
    return 0


def main(argv: list[str]) -> int:
    """Replace the include list in the one named Cargo.toml."""
    if argv == ["--selftest"]:
        return _selftest()
    if len(argv) != ARGUMENT_COUNT:
        print(  # noqa: T201 - CLI output
            "package_rust_cargo: expected exactly one Cargo.toml path",
            file=sys.stderr,
        )
        return 2
    path = Path(argv[0])
    text = path.read_text(encoding="utf-8")
    if not re.search(r"^include = \[", text, re.MULTILINE):
        print("package_rust_cargo: Cargo.toml has no include list", file=sys.stderr)  # noqa: T201 - CLI output
        return 1
    rewritten = INCLUDE_PATTERN.sub(INCLUDE_BLOCK, text, count=1)
    path.write_text(rewritten, encoding="utf-8")
    return 0


# The measured gate runs this file as a script, so the import-only arc of the
# entry guard cannot be exercised; the guard line itself is covered.
if __name__ == "__main__":  # pragma: no branch
    raise SystemExit(main(sys.argv[1:]))
