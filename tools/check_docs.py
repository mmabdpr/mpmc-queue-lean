#!/usr/bin/env python3
# Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
# SPDX-License-Identifier: CPAL-1.0
"""Check the binding docs for the shared heading contract and local links."""

from __future__ import annotations

import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
BINDINGS = ("c", "cpp", "rust", "csharp")
HEADINGS = (
    "Overview",
    "Requirements and installation",
    "Quick start",
    "Queue API",
    "Shared-memory API",
    "Lifetime and concurrency",
    "Errors and limits",
    "Examples",
    "Verification boundary",
)
LINK = re.compile(r"\[[^\]]+\]\(([^)]+)\)")
SKIP_PREFIXES = ("http://", "https://", "mailto:", "#")


def headings(path: Path) -> list[str]:
    """Return the level-two headings of one Markdown document in order."""
    return [
        line[3:].strip()
        for line in path.read_text(encoding="utf-8").splitlines()
        if line.startswith("## ")
    ]


def local_links(path: Path) -> list[tuple[str, Path]]:
    """Return relative link targets and their resolved paths for one document."""
    links = []
    text = path.read_text(encoding="utf-8")
    # Fenced code samples can contain C++ lambdas such as `[&](...)`.
    text = re.sub(r"```.*?```", "", text, flags=re.DOTALL)
    for target in LINK.findall(text):
        link_target = target.split("#", 1)[0]
        if not link_target or link_target.startswith(SKIP_PREFIXES):
            continue
        links.append((link_target, (path.parent / link_target).resolve()))
    return links


def main() -> int:
    """Check every binding document's headings and every local documentation link.

    Prints one diagnostic per violation to stderr and returns 0 when the
    contract and the links are consistent, 1 otherwise.
    """
    failed = False
    for name in BINDINGS:
        path = ROOT / "docs" / "bindings" / f"{name}.md"
        if not path.is_file():
            print(f"docs: missing {path.relative_to(ROOT)}", file=sys.stderr)  # noqa: T201 - CLI output
            failed = True
            continue
        actual = headings(path)
        if tuple(actual) != HEADINGS:
            print(  # noqa: T201 - CLI output
                f"docs: {path.relative_to(ROOT)} headings differ from the contract",
                file=sys.stderr,
            )
            print(f"  expected: {list(HEADINGS)}", file=sys.stderr)  # noqa: T201 - CLI output
            print(f"  actual:   {actual}", file=sys.stderr)  # noqa: T201 - CLI output
            failed = True

    for path in (ROOT / "docs").rglob("*.md"):
        for target, resolved in local_links(path):
            if not resolved.exists():
                print(  # noqa: T201 - CLI output
                    f"docs: {path.relative_to(ROOT)} links to missing {target}",
                    file=sys.stderr,
                )
                failed = True
    if failed:
        return 1
    print("docs: binding headings and local links are consistent")  # noqa: T201 - CLI output
    return 0


if __name__ == "__main__":
    sys.exit(main())
