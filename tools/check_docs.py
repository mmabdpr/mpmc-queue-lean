#!/usr/bin/env python3
# Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
# SPDX-License-Identifier: CPAL-1.0
"""Check documentation navigation, structure, links, and paragraph length.

The documentation gate enforces the contract in ``docs/style.md``: every
tracked Markdown page is reachable from ``docs/index.md``, every relative link
and image target exists, every page has exactly one H1, and prose paragraphs
stay scannable.  The binding pages additionally keep their shared H2 contract.

Reachability is a breadth-first walk over relative Markdown links, so a page is
accepted when the index links it directly or through a component index such as
``examples/README.md``.  Fenced code and HTML comments are not documentation
links.

A paragraph is a run of consecutive unindented prose lines outside fenced code,
tables, lists, blockquotes, headings, and link definitions.  Its rendered
length is estimated at ``--render-width`` columns (120 by default, matching the
repository prose limit) and flagged above ``--max-paragraph-lines`` (8 by
default).  The few reviewed exceptions live in ``PARAGRAPH_EXCEPTIONS`` with
the exact paragraph prefix and a reason; a stale or empty exception fails the
gate so the allowlist cannot rot.  ``--selftest`` exercises an orphan page, a
broken link and image, a missing and duplicate H1, an overlong paragraph, the
excluded block kinds, the configurable threshold, and the exception table with
temporary fixtures.
"""

from __future__ import annotations

import argparse
import importlib
import io
import math
import re
import subprocess
import sys
import tempfile
from contextlib import redirect_stderr, redirect_stdout
from dataclasses import dataclass, field
from pathlib import Path
from typing import TYPE_CHECKING
from urllib.parse import unquote

if TYPE_CHECKING:
    from collections.abc import Callable, Sequence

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
INDEX_PAGE = "docs/index.md"
DEFAULT_MAX_PARAGRAPH_LINES = 8
DEFAULT_RENDER_WIDTH = 120
EXPECTED_H1 = 1
MIN_EXCEPTION_PREFIX = 20
_SELFTEST_POSITIVE = 3
SKIP_PREFIXES = ("http://", "https://", "mailto:", "tel:", "/", "#")
ATX_HEADING = re.compile(r"^ {0,3}(?P<level>#{1,6})(?:[ \t]+|$)")
FENCE = re.compile(r"^ {0,3}(?P<marker>`{3,}|~{3,})")
LIST_ITEM = re.compile(r"^ {0,3}(?:[-+*]|\d{1,9}[.)])(?:[ \t]+|$)")
BLOCKQUOTE = re.compile(r"^ {0,3}>")
TABLE_ROW = re.compile(r"^[ \t]*\|")
LINK_DEFINITION = re.compile(r"^ {0,3}\[[^\]]+\]:")
REFERENCE_DEFINITION = re.compile(
    r"^ {0,3}\[(?P<label>[^\]]+)\]:[ \t]*(?:<(?P<angle>[^>\n]+)>|(?P<bare>\S+))"
)
REFERENCE_USAGE = re.compile(r"!?\[(?P<text>[^\]]*)\]\[(?P<label>[^\]]*)\]")
SHORTCUT_USAGE = re.compile(r"!?\[(?P<label>[^\]]+)\](?![(\[])")
INDENTED = re.compile(r"^[ \t]")
HORIZONTAL_RULE = re.compile(
    r"^ {0,3}(?:(?:\*[ \t]*){3,}|(?:-[ \t]*){3,}|(?:_[ \t]*){3,})$"
)
HTML_BLOCK = re.compile(r"^ {0,3}<")
COMMENT_START = re.compile(r"^[ \t]*<!--")
COMMENT_END = re.compile(r"--!?>")
INLINE_CODE = re.compile(r"`[^`\n]*`")
BLOCK_STARTS = (
    ATX_HEADING,
    LIST_ITEM,
    BLOCKQUOTE,
    TABLE_ROW,
    LINK_DEFINITION,
    INDENTED,
    HORIZONTAL_RULE,
    HTML_BLOCK,
)


class DocsError(ValueError):
    """A documentation input cannot be read, enumerated, or parsed."""


@dataclass(frozen=True)
class ParagraphException:
    """One reviewed paragraph-length exception and its exact prefix."""

    path: str
    prefix: str
    max_lines: int
    reason: str


@dataclass
class ParagraphPolicy:
    """Paragraph-length limits and the exceptions consumed by one check."""

    max_lines: int
    width: int
    exceptions: Sequence[ParagraphException]
    used: set[ParagraphException] = field(default_factory=set)


PARAGRAPH_EXCEPTIONS = (
    ParagraphException(
        path="docs/bindings/csharp.md",
        prefix="`KeepIf` is destructive. `Take` counts matches; `AttemptBudget`",
        max_lines=12,
        reason=(
            "Single cohesive drain-terminal contract: every sentence names a "
            "different operation or terminal outcome, so splitting it would "
            "separate mutually exclusive behavior from its condition."
        ),
    ),
    ParagraphException(
        path="docs/bindings/rust.md",
        prefix=(
            "`Disposition::{Ack, AckAndStop, Requeue}` adds a zero-copy retry terminal."
        ),
        max_lines=15,
        reason=(
            "Single cohesive retry-terminal contract: the paragraph enumerates "
            "successful, failed, and deadline outcomes that share one state "
            "machine, so splitting it would duplicate the shared context."
        ),
    ),
)


def _heading_level(line: str) -> int:
    """Return the ATX heading level of one line, or zero for prose."""
    match = ATX_HEADING.match(line)
    if match is None:
        return 0
    return len(match.group("level"))


def _starts_block(line: str) -> bool:
    """Return whether one line starts a non-paragraph Markdown block."""
    return any(pattern.match(line) is not None for pattern in BLOCK_STARTS)


def _fence_marker(line: str) -> tuple[str, int] | None:
    """Return one fence character and length, or None for a non-fence line."""
    match = FENCE.match(line)
    if match is None:
        return None
    marker = match.group("marker")
    return (marker[0], len(marker))


def _scanned_lines(path: Path) -> list[tuple[int, str]]:
    """Return the numbered lines outside fenced code and HTML comments."""
    lines = path.read_text(encoding="utf-8").splitlines()
    scanned: list[tuple[int, str]] = []
    fence: tuple[str, int] | None = None
    in_comment = False
    for number, line in enumerate(lines, start=1):
        if in_comment:
            in_comment = COMMENT_END.search(line) is None
            continue
        if fence is not None:
            marker = _fence_marker(line)
            if marker is not None and marker[0] == fence[0] and marker[1] >= fence[1]:
                fence = None
            continue
        marker = _fence_marker(line)
        if marker is not None:
            fence = marker
            continue
        if COMMENT_START.match(line) is not None:
            in_comment = COMMENT_END.search(line) is None
            continue
        scanned.append((number, line))
    if fence is not None:
        msg = "unterminated fenced code block"
        raise DocsError(msg)
    if in_comment:
        msg = "unterminated HTML comment"
        raise DocsError(msg)
    return scanned


def _paragraphs(lines: Sequence[tuple[int, str]]) -> list[tuple[int, str]]:
    """Return the start line and joined text of every prose paragraph."""
    paragraphs: list[tuple[int, str]] = []
    current: list[str] = []
    start = 0
    for number, line in lines:
        stripped = line.strip()
        if not stripped or _starts_block(line):
            if current:
                paragraphs.append((start, " ".join(current)))
                current = []
            continue
        if not current:
            start = number
        current.append(stripped)
    if current:
        paragraphs.append((start, " ".join(current)))
    return paragraphs


def _rendered_lines(text: str, width: int) -> int:
    """Estimate the rendered line count of one paragraph."""
    return max(1, math.ceil(len(text) / width))


def _matching_exception(
    path: str,
    text: str,
    exceptions: Sequence[ParagraphException],
) -> ParagraphException | None:
    """Return the reviewed exception that covers one paragraph, if any."""
    for exception in exceptions:
        if exception.path == path and text.startswith(exception.prefix):
            return exception
    return None


def _paragraph_errors(
    path: str,
    paragraphs: Sequence[tuple[int, str]],
    policy: ParagraphPolicy,
) -> list[str]:
    """Return paragraph-length diagnostics for one document."""
    errors: list[str] = []
    for start, text in paragraphs:
        rendered = _rendered_lines(text, policy.width)
        if rendered <= policy.max_lines:
            continue
        exception = _matching_exception(path, text, policy.exceptions)
        if exception is not None:
            policy.used.add(exception)
            if rendered <= exception.max_lines:
                continue
            errors.append(
                f"{path}:{start}: paragraph renders to {rendered} lines, above "
                f"the reviewed exception limit {exception.max_lines}; split it "
                "or raise the reviewed limit"
            )
            continue
        errors.append(
            f"{path}:{start}: paragraph renders to {rendered} lines "
            f"(limit {policy.max_lines}); split it or add a reviewed exception"
        )
    return errors


def _relative_target(raw: str) -> str | None:
    """Return one relative link target without its fragment or query."""
    target = raw.split("#", 1)[0].split("?", 1)[0]
    target = unquote(target)
    if not target or target.startswith(SKIP_PREFIXES):
        return None
    return target


def _label_end(line: str, start: int) -> int | None:
    """Return the bracket that closes the label opening at start."""
    depth = 0
    index = start
    while index < len(line):
        char = line[index]
        if char == "\\":
            index += 2
            continue
        if char == "[":
            depth += 1
        elif char == "]":
            depth -= 1
            if depth == 0:
                return index
        index += 1
    return None


def _angle_target(line: str, start: int) -> str | None:
    """Return an angle-bracketed target beginning at start."""
    end = line.find(">", start + 1)
    if end == -1:
        return None
    return line[start + 1 : end]


def _bare_target(line: str, start: int) -> str | None:
    """Return an unbracketed target beginning at start."""
    index = start
    depth = 0
    while index < len(line):
        char = line[index]
        if char == "\\":
            index += 2
            continue
        if char == "(":
            depth += 1
        elif char == ")":
            if depth == 0:
                break
            depth -= 1
        elif char.isspace() and depth == 0:
            break
        index += 1
    target = line[start:index]
    if not target:
        return None
    return target


def _inline_target(line: str, start: int) -> str | None:
    """Return the target of an inline link whose target starts at start."""
    index = start
    while index < len(line) and line[index].isspace():
        index += 1
    if index >= len(line):
        return None
    if line[index] == "<":
        return _angle_target(line, index)
    return _bare_target(line, index)


def _inline_links(line: str) -> list[str]:
    """Return every inline link or image target in one line."""
    targets: list[str] = []
    index = 0
    while index < len(line):
        if line[index] != "[":
            index += 1
            continue
        close = _label_end(line, index)
        if close is None:
            index += 1
            continue
        if close + 1 < len(line) and line[close + 1] == "(":
            target = _inline_target(line, close + 2)
            if target is not None:
                targets.append(target)
        index += 1
    return targets


def _normalize_label(label: str) -> str:
    """Return a case-folded, whitespace-collapsed reference label."""
    return re.sub(r"\s+", " ", label.strip()).lower()


def _reference_definitions(
    lines: Sequence[tuple[int, str]],
) -> dict[str, str]:
    """Return the reference definitions in one document."""
    definitions: dict[str, str] = {}
    for _, line in lines:
        match = REFERENCE_DEFINITION.match(line)
        if match is None:
            continue
        target = match.group("angle") or match.group("bare")
        definitions.setdefault(_normalize_label(match.group("label")), target)
    return definitions


def _reference_usages(
    path: str,
    lines: Sequence[tuple[int, str]],
    definitions: dict[str, str],
) -> tuple[set[str], list[str]]:
    """Return used reference labels and undefined-reference diagnostics."""
    used: set[str] = set()
    errors: list[str] = []
    undefined: set[str] = set()
    for _, line in lines:
        if REFERENCE_DEFINITION.match(line) is not None:
            continue
        content = INLINE_CODE.sub("", line)
        for match in REFERENCE_USAGE.finditer(content):
            label = _normalize_label(match.group("label") or match.group("text"))
            if label not in definitions:
                if label not in undefined:
                    undefined.add(label)
                    errors.append(f"{path} references undefined [{label}]")
                continue
            used.add(label)
        for match in SHORTCUT_USAGE.finditer(content):
            if match.start() > 0 and content[match.start() - 1] == "]":
                continue
            label = _normalize_label(match.group("label"))
            if label in definitions:
                used.add(label)
    return used, errors


def _resolve_link(
    root: Path,
    path: str,
    raw: str,
) -> tuple[str | None, str | None]:
    """Return the diagnostic and Markdown edge for one relative target."""
    target = _relative_target(raw)
    if target is None:
        return None, None
    resolved = ((root / path).parent / target).resolve()
    if not resolved.exists():
        return f"{path} links to missing {raw}", None
    if resolved.suffix != ".md" or not resolved.is_relative_to(root):
        return None, None
    return None, resolved.relative_to(root).as_posix()


def _link_errors(
    root: Path,
    path: str,
    lines: Sequence[tuple[int, str]],
) -> tuple[list[str], list[str]]:
    """Return broken-link diagnostics and reachable Markdown targets."""
    definitions = _reference_definitions(lines)
    used, errors = _reference_usages(path, lines, definitions)
    targets: dict[str, bool] = {}
    for _, line in lines:
        for raw in _inline_links(INLINE_CODE.sub("", line)):
            targets[raw] = True
    for label, raw in definitions.items():
        contributes_edge = label in used
        targets[raw] = targets.get(raw, False) or contributes_edge
    edges: list[str] = []
    reported: set[str] = set()
    for raw, contributes_edge in targets.items():
        error, edge = _resolve_link(root, path, raw)
        if error is not None and raw not in reported:
            reported.add(raw)
            errors.append(error)
        if edge is not None and contributes_edge:
            edges.append(edge)
    return errors, edges


def _heading_errors(path: str, lines: Sequence[tuple[int, str]]) -> list[str]:
    """Return the exactly-one-H1 diagnostic for one document."""
    count = sum(1 for _, line in lines if _heading_level(line) == EXPECTED_H1)
    if count == EXPECTED_H1:
        return []
    return [f"{path} has {count} H1 headings; expected exactly one"]


def _scan_document(
    root: Path,
    path: str,
    policy: ParagraphPolicy,
) -> tuple[list[str], list[str]]:
    """Return diagnostics and Markdown edges for one document."""
    try:
        lines = _scanned_lines(root / path)
    except (OSError, DocsError) as error:
        return [f"{path}: {error}"], []
    errors = _heading_errors(path, lines)
    errors.extend(_paragraph_errors(path, _paragraphs(lines), policy))
    link_errors, edges = _link_errors(root, path, lines)
    errors.extend(link_errors)
    return errors, edges


def _reachability_errors(
    paths: set[str],
    edges: dict[str, list[str]],
) -> list[str]:
    """Return the pages that the index cannot reach through Markdown links."""
    if INDEX_PAGE not in paths:
        return [f"{INDEX_PAGE} is missing"]
    reachable = {INDEX_PAGE}
    pending = [INDEX_PAGE]
    while pending:
        current = pending.pop()
        for target in sorted(edges.get(current, ())):
            if target in paths and target not in reachable:
                reachable.add(target)
                pending.append(target)
    return [
        f"{orphan} is not reachable from {INDEX_PAGE}"
        for orphan in sorted(paths - reachable)
    ]


def _exception_errors(
    exceptions: Sequence[ParagraphException],
    paths: set[str],
    used: set[ParagraphException],
) -> list[str]:
    """Return diagnostics for malformed, missing, or stale exceptions."""
    errors: list[str] = []
    for exception in exceptions:
        if not exception.reason.strip():
            errors.append(f"paragraph exception for {exception.path} has no reason")
        if len(exception.prefix.strip()) < MIN_EXCEPTION_PREFIX:
            errors.append(
                f"paragraph exception for {exception.path} has too short a prefix"
            )
        if exception.max_lines < 1:
            errors.append(
                f"paragraph exception for {exception.path} has invalid max_lines"
            )
        if exception.path not in paths:
            errors.append(f"paragraph exception references missing {exception.path}")
        elif exception not in used:
            errors.append(
                f"stale paragraph exception for {exception.path}: {exception.prefix!r}"
            )
    return errors


def check_documents(
    root: Path,
    paths: Sequence[str],
    *,
    max_paragraph_lines: int,
    render_width: int,
    exceptions: Sequence[ParagraphException],
) -> list[str]:
    """Check every document and return deterministic violation messages."""
    resolved_root = root.resolve()
    path_set = set(paths)
    errors: list[str] = []
    edges: dict[str, list[str]] = {}
    policy = ParagraphPolicy(
        max_lines=max_paragraph_lines,
        width=render_width,
        exceptions=exceptions,
    )
    for path in paths:
        document_errors, targets = _scan_document(resolved_root, path, policy)
        errors.extend(document_errors)
        edges[path] = targets
    errors.extend(_reachability_errors(path_set, edges))
    errors.extend(_exception_errors(exceptions, path_set, policy.used))
    return errors


def _check_bindings(root: Path) -> list[str]:
    """Return diagnostics for the binding pages' shared H2 contract."""
    errors: list[str] = []
    for name in BINDINGS:
        path = root / "docs" / "bindings" / f"{name}.md"
        relative = path.relative_to(root)
        if not path.is_file():
            errors.append(f"{relative} is missing")
            continue
        try:
            lines = _scanned_lines(path)
        except (OSError, DocsError) as error:
            errors.append(f"{relative}: {error}")
            continue
        actual = [line[3:].strip() for _, line in lines if line.startswith("## ")]
        if tuple(actual) != HEADINGS:
            errors.append(
                f"{relative} headings differ from the contract: "
                f"expected {list(HEADINGS)!r}, actual {actual!r}"
            )
    return errors


def _tracked_markdown(
    root: Path,
    *,
    run: Callable[..., subprocess.CompletedProcess[bytes]] = subprocess.run,
) -> list[str]:
    """Return every tracked Markdown path in sorted order, failing closed."""
    try:
        result = run(
            ["git", "ls-files", "-z", "*.md"],
            cwd=root,
            check=False,
            capture_output=True,
        )
    except OSError as error:
        msg = f"cannot run git ls-files: {error}"
        raise DocsError(msg) from error
    if result.returncode != 0:
        detail = result.stderr.decode("utf-8", errors="replace").strip()
        msg = f"git ls-files failed ({result.returncode}): {detail}"
        raise DocsError(msg)
    paths = sorted(name for name in result.stdout.decode("utf-8").split("\0") if name)
    if not paths:
        msg = "git ls-files returned no Markdown files"
        raise DocsError(msg)
    return paths


def _positive_int(value: str) -> int:
    """Parse one strictly positive command-line integer."""
    try:
        number = int(value)
    except ValueError as error:
        msg = f"expected a positive integer, got {value!r}"
        raise argparse.ArgumentTypeError(msg) from error
    if number < 1:
        msg = f"expected a positive integer, got {value!r}"
        raise argparse.ArgumentTypeError(msg)
    return number


def _write_fixture(path: Path, text: str) -> None:
    """Write one self-test fixture below its temporary root."""
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(text, encoding="utf-8")


def _expect(
    failures: list[str],
    condition: bool,  # noqa: FBT001
    message: str,
) -> None:
    """Record one failed self-test expectation."""
    if not condition:
        failures.append(message)


def _value_error(call: Callable[[], object]) -> str | None:
    """Return the ``ValueError`` text raised by one call, or ``None``."""
    try:
        call()
    except ValueError as error:
        return str(error)
    return None


def _argument_error(call: Callable[[], object]) -> str | None:
    """Return the ``ArgumentTypeError`` text raised by one call, or ``None``."""
    try:
        call()
    except argparse.ArgumentTypeError as error:
        return str(error)
    return None


def _report_failures(failures: Sequence[str]) -> int:
    """Print self-test failures and return the failing exit status."""
    for failure in failures:
        print(  # noqa: T201 - CLI output
            f"docs: selftest: {failure}", file=sys.stderr
        )
    return 1


def _selftest_fixtures(root: Path) -> ParagraphException:
    """Create the structure fixtures and return the allowlist fixture."""
    _write_fixture(
        root / "docs" / "index.md",
        "# Documentation index\n\n"
        "[Good](../good.md)\n"
        "[Broken](../broken.md)\n"
        "[No heading](../no-heading.md)\n"
        "[Two headings](../two-headings.md)\n"
        "[Long](../long.md)\n"
        "[Exclusions](../exclusions.md)\n"
        "[Allowlisted](../allowlisted.md)\n"
        "[Component](component/index.md)\n"
        "[Nested outer](../nested-outer.md)\n"
        "[Nested inner](../nested-inner.md)\n"
        "[Reference broken](../reference-broken.md)\n"
        "[Reference good](../reference-good.md)\n"
        "[Comment end](../comment-end.md)\n"
        "[Unterminated comment](../unterminated-comment.md)\n"
        "[External](https://example.com/page)\n",
    )
    _write_fixture(
        root / "docs" / "component" / "index.md",
        "# Component index\n\n[Leaf](leaf.md)\n",
    )
    _write_fixture(
        root / "docs" / "component" / "leaf.md",
        "# Leaf\n\nText.\n",
    )
    _write_fixture(
        root / "good.md",
        "# Good\n\nShort paragraph with a [self anchor](#good).\n",
    )
    _write_fixture(
        root / "broken.md",
        "# Broken\n\n[Missing page](missing.md) and ![Missing image](missing.png).\n",
    )
    _write_fixture(
        root / "no-heading.md",
        "## Only a second-level heading\n\nText.\n",
    )
    _write_fixture(root / "two-headings.md", "# First\n\n# Second\n\nText.\n")
    long_text = ("word " * 140).strip()
    _write_fixture(root / "long.md", f"# Long\n\n{long_text}\n")
    _write_fixture(
        root / "exclusions.md",
        "# Exclusions\n\n"
        "```sh\n"
        f"echo {'x' * 800}\n"
        "```\n\n"
        f"- {'list ' * 200}\n\n"
        f"| {'table |' * 100}\n| --- |\n\n"
        f"> {'quote ' * 200}\n\n"
        f"    {'indented ' * 100}\n",
    )
    allowlisted_text = (
        "This reviewed paragraph stays long because it is one cohesive "
        f"fixture contract. {'word ' * 160}"
    ).strip()
    _write_fixture(root / "allowlisted.md", f"# Allowlisted\n\n{allowlisted_text}\n")
    _write_fixture(
        root / "nested-outer.md",
        "# Nested outer\n\n[![badge](badge.png)](gone.md)\n",
    )
    _write_fixture(
        root / "nested-inner.md",
        "# Nested inner\n\n[![badge](missing.png)](nested-outer.md)\n",
    )
    _write_fixture(root / "badge.png", "png")
    _write_fixture(
        root / "reference-broken.md",
        "# Reference broken\n\n"
        "[Missing][ref] and ![Missing image][img].\n\n"
        "[ref]: missing-ref.md\n"
        "[img]: missing-ref.png\n",
    )
    _write_fixture(
        root / "reference-good.md",
        "# Reference good\n\n"
        "[Target][target] and ![Badge][badge].\n\n"
        "[target]: reference-target.md\n"
        "[badge]: badge.png\n",
    )
    _write_fixture(
        root / "reference-target.md",
        "# Reference target\n\nText.\n",
    )
    _write_fixture(
        root / "comment-end.md",
        "# Comment end\n\n"
        "<!-- terminated with --!>\n"
        "[Missing after comment](missing-comment.md)\n",
    )
    _write_fixture(
        root / "unterminated-comment.md",
        "# Unterminated comment\n\n<!-- no end\n",
    )
    _write_fixture(root / "orphan.md", "# Orphan\n\nText.\n")
    return ParagraphException(
        path="allowlisted.md",
        prefix="This reviewed paragraph stays long because",
        max_lines=11,
        reason="fixture paragraph is one cohesive reviewed contract",
    )


def _selftest_paths(root: Path) -> list[str]:
    """Return the fixture Markdown paths in sorted order."""
    return sorted(path.relative_to(root).as_posix() for path in root.rglob("*.md"))


def _selftest_structure(root: Path, exception: ParagraphException) -> list[str]:
    """Exercise orphan, link, image, H1, and paragraph diagnostics."""
    failures: list[str] = []
    paths = _selftest_paths(root)
    errors = check_documents(
        root,
        paths,
        max_paragraph_lines=8,
        render_width=80,
        exceptions=(exception,),
    )
    expected = (
        "orphan.md is not reachable from docs/index.md",
        "broken.md links to missing missing.md",
        "broken.md links to missing missing.png",
        "no-heading.md has 0 H1 headings; expected exactly one",
        "two-headings.md has 2 H1 headings; expected exactly one",
        "long.md:3: paragraph renders to 9 lines (limit 8)",
        "nested-outer.md links to missing gone.md",
        "nested-inner.md links to missing missing.png",
        "reference-broken.md links to missing missing-ref.md",
        "reference-broken.md links to missing missing-ref.png",
        "comment-end.md links to missing missing-comment.md",
        "unterminated-comment.md: unterminated HTML comment",
    )
    for needle in expected:
        _expect(
            failures,
            any(needle in error for error in errors),
            f"missing diagnostic {needle!r}; got {errors!r}",
        )
    _expect(
        failures,
        len(errors) == len(expected),
        f"unexpected diagnostics: {errors!r}",
    )
    for transitive in ("docs/component/leaf.md", "reference-target.md"):
        _expect(
            failures,
            not any(f"{transitive} is not reachable" in error for error in errors),
            f"{transitive} was not reached transitively",
        )
    return failures


def _selftest_exceptions(
    root: Path,
    exception: ParagraphException,
) -> list[str]:
    """Exercise the configurable threshold and the exception guards."""
    failures: list[str] = []
    paths = _selftest_paths(root)
    without_exception = check_documents(
        root,
        paths,
        max_paragraph_lines=8,
        render_width=80,
        exceptions=(),
    )
    _expect(
        failures,
        any("allowlisted.md" in error for error in without_exception),
        "the overlong allowlisted paragraph was not flagged",
    )
    relaxed = check_documents(
        root,
        paths,
        max_paragraph_lines=9,
        render_width=80,
        exceptions=(),
    )
    _expect(
        failures,
        not any(
            "long.md:" in error and "paragraph renders" in error for error in relaxed
        ),
        "the configurable paragraph threshold did not relax",
    )
    stale = ParagraphException(
        path="allowlisted.md",
        prefix="this prefix never matches the fixture",
        max_lines=11,
        reason="fixture stale exception",
    )
    stale_errors = check_documents(
        root,
        paths,
        max_paragraph_lines=8,
        render_width=80,
        exceptions=(stale,),
    )
    _expect(
        failures,
        any("stale paragraph exception" in error for error in stale_errors),
        "a stale paragraph exception was not reported",
    )
    overgrown = ParagraphException(
        path=exception.path,
        prefix=exception.prefix,
        max_lines=8,
        reason="fixture overgrown exception",
    )
    overgrown_errors = check_documents(
        root,
        paths,
        max_paragraph_lines=8,
        render_width=80,
        exceptions=(overgrown,),
    )
    _expect(
        failures,
        any(
            "above the reviewed exception limit 8" in error
            for error in overgrown_errors
        ),
        "an overgrown paragraph exception was not reported",
    )
    unreasoned = ParagraphException(
        path=exception.path,
        prefix=exception.prefix,
        max_lines=exception.max_lines,
        reason="",
    )
    unreasoned_errors = check_documents(
        root,
        paths,
        max_paragraph_lines=8,
        render_width=80,
        exceptions=(unreasoned,),
    )
    _expect(
        failures,
        any("has no reason" in error for error in unreasoned_errors),
        "an exception without a reason was accepted",
    )
    return failures


def _selftest_parsers(failures: list[str]) -> None:
    """Exercise scanning, targets, references, links, and reachability."""
    with tempfile.TemporaryDirectory() as directory:
        root = Path(directory).resolve()
        _write_fixture(
            root / "comment.md",
            "# Comment\n\n<!-- start\nhidden [x](y)\n-->\n[after](z)\n",
        )
        scanned = _scanned_lines(root / "comment.md")
        _expect(
            failures,
            [text for _, text in scanned] == ["# Comment", "", "[after](z)"],
            f"multi-line comment scanning returned {scanned!r}",
        )
        _write_fixture(
            root / "fence.md",
            "# Fence\n\n````sh\ncode [x](y)\n~~~\n```\nstill code\n````\n"
            "~~~\ncode\n~~~\n",
        )
        scanned = _scanned_lines(root / "fence.md")
        _expect(
            failures,
            [text for _, text in scanned] == ["# Fence", ""],
            f"fence marker scanning returned {scanned!r}",
        )
        _write_fixture(root / "unterminated-fence.md", "# Fence\n\n```\ncode\n")
        fence_error = _value_error(
            lambda: _scanned_lines(root / "unterminated-fence.md")
        )
        _expect(
            failures,
            fence_error is not None and "unterminated fenced" in fence_error,
            f"an unterminated fence produced {fence_error!r}",
        )
        _write_fixture(root / "unterminated-comment.md", "# Comment\n\n<!-- no end\n")
        comment_error = _value_error(
            lambda: _scanned_lines(root / "unterminated-comment.md")
        )
        _expect(
            failures,
            comment_error is not None and "unterminated HTML comment" in comment_error,
            f"an unterminated comment produced {comment_error!r}",
        )
        _expect(
            failures,
            _relative_target("") is None
            and _relative_target("#anchor") is None
            and _relative_target("https://example.com") is None
            and _relative_target("a%20b.md?q=1#frag") == "a b.md",
            "relative target normalization changed",
        )
        _expect(
            failures,
            _label_end("[outer [inner] tail]", 0) == len("[outer [inner] tail]") - 1
            and _label_end("[a\\]b]", 0) == len("[a\\]b]") - 1
            and _label_end("[unclosed", 0) is None,
            "label end scanning changed",
        )
        _expect(
            failures,
            _angle_target("<target>", 0) == "target"
            and _angle_target("<target", 0) is None,
            "angle target scanning changed",
        )
        _expect(
            failures,
            _bare_target("plain rest", 0) == "plain"
            and _bare_target("a(b)c rest", 0) == "a(b)c"
            and _bare_target("a\\)b rest", 0) == "a\\)b"
            and _bare_target(")", 0) is None
            and _bare_target("   ", 0) is None,
            "bare target scanning changed",
        )
        _expect(
            failures,
            _inline_target("  <x>", 0) == "x"
            and _inline_target("   ", 0) is None
            and _inline_target(" plain", 0) == "plain",
            "inline target scanning changed",
        )
        _expect(
            failures,
            _inline_links("[a](b) [c] [d](<e>) [f]( ) [g]") == ["b", "e"]
            and _inline_links("[unclosed") == [],
            "inline link scanning changed",
        )
        _expect(
            failures,
            _normalize_label("  A\n B  ") == "a b",
            "reference label normalization changed",
        )
        definitions = _reference_definitions(
            [
                (1, "[one]: <target.md>"),
                (2, "[two]: bare.md"),
                (3, "[bad]:"),
            ]
        )
        _expect(
            failures,
            definitions == {"one": "target.md", "two": "bare.md"},
            f"reference definitions changed: {definitions!r}",
        )
        used, reference_errors = _reference_usages(
            "page.md",
            [
                (1, "[first][missing] [second][missing] `[code][gone]`"),
                (2, "[one] [one][] [one][one] ![badge][badge] [shortcut]"),
                (3, "[defined]: target.md"),
            ],
            {"one": "one.md", "badge": "badge.png"},
        )
        _expect(
            failures,
            used == {"one", "badge"},
            f"reference usage returned {sorted(used)!r}",
        )
        _expect(
            failures,
            reference_errors == ["page.md references undefined [missing]"],
            f"reference diagnostics changed: {reference_errors!r}",
        )
        project = root / "project"
        (project / "sub").mkdir(parents=True)
        _write_fixture(project / "a.md", "# A\n")
        _write_fixture(project / "sub" / "b.md", "# B\n")
        _write_fixture(project / "image.png", "png")
        _write_fixture(root / "outside.md", "# Outside\n")
        _expect(
            failures,
            _resolve_link(project, "a.md", "sub/b.md") == (None, "sub/b.md"),
            "a relative Markdown link did not resolve",
        )
        missing_error, missing_edge = _resolve_link(project, "a.md", "missing.md")
        _expect(
            failures,
            missing_error == "a.md links to missing missing.md"
            and missing_edge is None,
            f"a missing link produced {(missing_error, missing_edge)!r}",
        )
        _expect(
            failures,
            _resolve_link(project, "a.md", "image.png") == (None, None)
            and _resolve_link(project, "a.md", "../outside.md") == (None, None)
            and _resolve_link(project, "a.md", "#frag") == (None, None),
            "non-Markdown or external link handling changed",
        )
        _expect(
            failures,
            _reachability_errors({"a.md"}, {}) == ["docs/index.md is missing"],
            "a missing documentation index was accepted",
        )
        reachability = _reachability_errors(
            {"docs/index.md", "a.md", "b.md"},
            {"docs/index.md": ["a.md"], "a.md": ["docs/index.md"]},
        )
        _expect(
            failures,
            reachability == ["b.md is not reachable from docs/index.md"],
            f"unreachable page diagnostics changed: {reachability!r}",
        )
        malformed = ParagraphException(
            path="missing.md",
            prefix="short",
            max_lines=0,
            reason="",
        )
        exception_errors = _exception_errors((malformed,), {"a.md"}, set())
        _expect(
            failures,
            any("has no reason" in error for error in exception_errors)
            and any("too short a prefix" in error for error in exception_errors)
            and any("invalid max_lines" in error for error in exception_errors)
            and any("references missing" in error for error in exception_errors),
            f"malformed exception diagnostics changed: {exception_errors!r}",
        )
        unused = ParagraphException(
            path="a.md",
            prefix="a reviewed prefix that is long enough",
            max_lines=2,
            reason="fixture",
        )
        stale_errors = _exception_errors((unused,), {"a.md"}, set())
        _expect(
            failures,
            any("stale paragraph exception" in error for error in stale_errors),
            f"an unused exception was accepted: {stale_errors!r}",
        )
        _expect(
            failures,
            _rendered_lines("", 10) == 1
            and _rendered_lines("x" * 21, 10) == math.ceil(21 / 10),
            "rendered line estimation changed",
        )


def _selftest_bindings(failures: list[str]) -> None:
    """Exercise the binding H2 contract against temp fixtures."""
    with tempfile.TemporaryDirectory() as directory:
        root = Path(directory)
        for name in BINDINGS:
            body = "\n".join(f"## {heading}" for heading in HEADINGS)
            _write_fixture(
                root / "docs" / "bindings" / f"{name}.md",
                f"# {name}\n\n{body}\n",
            )
        expected = _check_bindings(root)
        _expect(
            failures,
            not expected,
            f"the binding contract rejected fixtures: {expected!r}",
        )
        bad = root / "bad"
        _write_fixture(bad / "docs" / "bindings" / "c.md", "# C\n\n## Wrong\n")
        bad_errors = _check_bindings(bad)
        _expect(
            failures,
            any("headings differ" in error for error in bad_errors)
            and any("cpp.md is missing" in error for error in bad_errors),
            f"binding contract diagnostics changed: {bad_errors!r}",
        )
        broken = root / "broken"
        _write_fixture(broken / "docs" / "bindings" / "c.md", "# C\n\n```\ncode\n")
        broken_errors = _check_bindings(broken)
        _expect(
            failures,
            any("unterminated fenced code block" in error for error in broken_errors),
            f"an unreadable binding page was accepted: {broken_errors!r}",
        )


def _selftest_tracked(failures: list[str]) -> None:
    """Exercise tracked Markdown enumeration with injected Git results."""

    def tracked_run(
        arguments: Sequence[str],
        *,
        cwd: Path,
        check: bool,
        capture_output: bool,
    ) -> subprocess.CompletedProcess[bytes]:
        del cwd, check, capture_output
        return subprocess.CompletedProcess(arguments, 0, b"b.md\0a.md\0", b"")

    paths = _tracked_markdown(Path("/root"), run=tracked_run)
    _expect(
        failures,
        paths == ["a.md", "b.md"],
        f"tracked Markdown enumeration returned {paths!r}",
    )

    def failing_run(
        arguments: Sequence[str],
        *,
        cwd: Path,
        check: bool,
        capture_output: bool,
    ) -> subprocess.CompletedProcess[bytes]:
        del cwd, check, capture_output
        return subprocess.CompletedProcess(arguments, 2, b"", b"boom")

    failure = _value_error(lambda: _tracked_markdown(Path("/root"), run=failing_run))
    _expect(
        failures,
        failure is not None and "git ls-files failed (2): boom" in failure,
        f"a failed Git enumeration produced {failure!r}",
    )

    def empty_run(
        arguments: Sequence[str],
        *,
        cwd: Path,
        check: bool,
        capture_output: bool,
    ) -> subprocess.CompletedProcess[bytes]:
        del cwd, check, capture_output
        return subprocess.CompletedProcess(arguments, 0, b"", b"")

    empty = _value_error(lambda: _tracked_markdown(Path("/root"), run=empty_run))
    _expect(
        failures,
        empty is not None and "returned no Markdown files" in empty,
        f"an empty Git enumeration produced {empty!r}",
    )

    def missing_run(
        arguments: Sequence[str],
        *,
        cwd: Path,
        check: bool,
        capture_output: bool,
    ) -> subprocess.CompletedProcess[bytes]:
        del arguments, cwd, check, capture_output
        msg = "git"
        raise FileNotFoundError(msg)

    missing = _value_error(lambda: _tracked_markdown(Path("/root"), run=missing_run))
    _expect(
        failures,
        missing is not None and "cannot run git ls-files" in missing,
        f"a missing Git executable produced {missing!r}",
    )


def _selftest_arguments(failures: list[str]) -> None:
    """Exercise the positive-integer argument parser."""
    _expect(
        failures,
        _positive_int("3") == _SELFTEST_POSITIVE,
        "a valid positive integer was rejected",
    )
    _expect(
        failures,
        _value_error(lambda: _positive_int("3")) is None,
        "a valid parse call raised a ValueError",
    )
    _expect(
        failures,
        _argument_error(lambda: _positive_int("3")) is None,
        "a valid parse call raised an ArgumentTypeError",
    )
    invalid = _argument_error(lambda: _positive_int("three"))
    _expect(
        failures,
        invalid is not None and "positive integer" in invalid,
        f"a non-numeric argument produced {invalid!r}",
    )
    zero = _argument_error(lambda: _positive_int("0"))
    _expect(
        failures,
        zero is not None and "positive integer" in zero,
        f"a zero argument produced {zero!r}",
    )


def _selftest_main(failures: list[str]) -> None:
    """Exercise the documentation CLI dispatch and result paths."""
    with tempfile.TemporaryDirectory() as directory:
        root = Path(directory)
        csharp_text = PARAGRAPH_EXCEPTIONS[0].prefix + " reviewed contract."
        rust_text = PARAGRAPH_EXCEPTIONS[1].prefix + " reviewed contract."
        _write_fixture(
            root / "docs" / "index.md",
            "# Index\n\n"
            "[Csharp](bindings/csharp.md)\n"
            "[Rust](bindings/rust.md)\n"
            "[Other](../other.md)\n",
        )
        _write_fixture(
            root / "docs" / "bindings" / "csharp.md",
            f"# Csharp\n\n{csharp_text}\n",
        )
        _write_fixture(
            root / "docs" / "bindings" / "rust.md",
            f"# Rust\n\n{rust_text}\n",
        )
        _write_fixture(root / "other.md", "# Other\n\nText.\n")
        tracked = [
            "docs/index.md",
            "docs/bindings/csharp.md",
            "docs/bindings/rust.md",
            "other.md",
        ]

        def succeeded(_root: Path) -> list[str]:
            return tracked

        with redirect_stdout(io.StringIO()):
            status = main(
                ["--render-width", "10"],
                root=root,
                tracked_markdown=succeeded,
                bindings_checker=lambda _root: [],
            )
        _expect(failures, status == 0, "the documented fixture failed the CLI")
        with redirect_stderr(io.StringIO()):
            status = main(
                [],
                root=root,
                tracked_markdown=lambda _root: [],
                bindings_checker=lambda _root: ["binding one", "binding two"],
            )
        _expect(failures, status == 1, "CLI violations did not fail closed")

        def broken(_root: Path) -> list[str]:
            msg = "cannot enumerate"
            raise DocsError(msg)

        with redirect_stderr(io.StringIO()):
            status = main(
                [],
                root=root,
                tracked_markdown=broken,
                bindings_checker=lambda _root: [],
            )
        _expect(failures, status == 1, "a failing enumeration did not fail closed")
    _expect(
        failures,
        main(["--selftest"], selftest_runner=lambda: _SELFTEST_POSITIVE)
        == _SELFTEST_POSITIVE,
        "the --selftest dispatch did not use the injected runner",
    )


def _selftest_import_guard(failures: list[str]) -> None:
    """Import the tool under a non-main name to cover the module guard."""
    sys.path.insert(0, str(ROOT))
    try:
        module = importlib.import_module("tools.check_docs")
    finally:
        sys.path.remove(str(ROOT))
    _expect(
        failures,
        module.__name__ != "__main__",
        "the non-main import guard did not stay importable",
    )


def _selftest_failures() -> list[str]:
    """Run every self-test fixture and return the failure messages."""
    failures: list[str] = []
    negative: list[str] = []
    _expect(negative, bool(0), "selftest negative control")
    _expect(
        failures,
        negative == ["selftest negative control"],
        f"selftest negative control produced {negative!r}",
    )
    with tempfile.TemporaryDirectory() as directory:
        root = Path(directory)
        exception = _selftest_fixtures(root)
        failures.extend(_selftest_structure(root, exception))
        failures.extend(_selftest_exceptions(root, exception))
    _selftest_parsers(failures)
    _selftest_bindings(failures)
    _selftest_tracked(failures)
    _selftest_arguments(failures)
    _selftest_main(failures)
    _selftest_import_guard(failures)
    with redirect_stderr(io.StringIO()):
        _expect(
            failures,
            _report_failures(["first synthetic failure", "second synthetic failure"])
            == 1,
            "the failure report did not return a failing status",
        )
        _expect(
            failures,
            _selftest(["synthetic selftest failure"]) == 1,
            "the selftest failure path did not return a failing status",
        )
    return failures


def _selftest(failures: Sequence[str] | None = None) -> int:
    """Run the offline documentation self-test."""
    pending = _selftest_failures() if failures is None else list(failures)
    if pending:
        return _report_failures(pending)
    print(  # noqa: T201 - CLI output
        "docs: selftest passed (orphan, broken link, image, H1, paragraph, "
        "exclusions, allowlist, nested links, references, transitive reachability, "
        "comment terminators)"
    )
    return 0


def main(
    argv: list[str] | None = None,
    *,
    root: Path = ROOT,
    selftest_runner: Callable[[], int] = _selftest,
    tracked_markdown: Callable[[Path], list[str]] = _tracked_markdown,
    bindings_checker: Callable[[Path], list[str]] = _check_bindings,
) -> int:
    """Check documentation structure, navigation, links, and paragraphs.

    Returns 1 after printing every violation to stderr, 0 when the tracked
    Markdown surface satisfies the documentation contract.
    """
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument(
        "--selftest",
        action="store_true",
        help="run the offline documentation self-test",
    )
    parser.add_argument(
        "--max-paragraph-lines",
        type=_positive_int,
        default=DEFAULT_MAX_PARAGRAPH_LINES,
        metavar="LINES",
        help="flag paragraphs rendered above this many lines (default: 8)",
    )
    parser.add_argument(
        "--render-width",
        type=_positive_int,
        default=DEFAULT_RENDER_WIDTH,
        metavar="COLUMNS",
        help="estimate rendered lines at this width (default: 120)",
    )
    args = parser.parse_args(argv)
    if args.selftest:
        return selftest_runner()
    errors = bindings_checker(root)
    try:
        paths = tracked_markdown(root)
    except DocsError as error:
        print(f"docs: {error}", file=sys.stderr)  # noqa: T201 - CLI output
        return 1
    errors.extend(
        check_documents(
            root,
            paths,
            max_paragraph_lines=args.max_paragraph_lines,
            render_width=args.render_width,
            exceptions=PARAGRAPH_EXCEPTIONS,
        )
    )
    if errors:
        for message in errors:
            print(f"docs: {message}", file=sys.stderr)  # noqa: T201 - CLI output
        return 1
    print(  # noqa: T201 - CLI output
        f"docs: {len(paths)} pages are reachable, linked, single-H1, and "
        f"within the {args.max_paragraph_lines}-line paragraph limit"
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
