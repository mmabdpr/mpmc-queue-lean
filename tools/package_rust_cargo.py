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


def main(argv: list[str]) -> int:
    """Replace the include list in the one named Cargo.toml."""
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


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))
