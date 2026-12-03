#!/usr/bin/env python3
# Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
# SPDX-License-Identifier: CPAL-1.0
"""Run clang-tidy on every first-party Bazel C/C++ compile action.

Bazel's `-c opt` action arguments are used, so target-local defines, include
paths, language standards, and architecture flags match the production
(NDEBUG) build.  Production sources use the strict root `.clang-tidy`; test,
benchmark, example, and installed-consumer sources use a child profile that
inherits it unchanged, so they are held to the same checks.  The tool never
writes a repository compile database and ignores generated/external
translation units.

The coverage audit does not trust the translation-unit count.  Every tracked
first-party source must have a compile action or a reasoned exclusion, and
every tracked header must either have an explicit header profile or be reached
through the include graph of an analyzed unit.  Public installed headers are
additionally required to be reachable from an explicit header profile.
"""

from __future__ import annotations

import argparse
import json
import os
import platform
import posixpath
import re
import subprocess
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor, as_completed
from dataclasses import dataclass
from pathlib import Path
from typing import Any

ROOT = Path(__file__).resolve().parents[1]
ROOT_CONFIG = ROOT / ".clang-tidy"
CHILD_CONFIG = ROOT / "tools/quality/clang-tidy-tests.yaml"
PREFIXES = (
    "bindings/",
    "examples/",
    "bench/",
    "verification/",
    "tests/consumer/",
)
CHILD_PREFIXES = (
    "bindings/c/tests/",
    "bindings/cpp/tests/",
    "bench/",
    "examples/",
    "tests/consumer/",
)
SOURCE_SUFFIXES = {".c", ".cc", ".cpp", ".cxx"}
HEADER_SUFFIXES = {".h", ".hh", ".hpp", ".hxx", ".inc"}
# Repository-exact LSE config from `.bazelrc`.  On arm64 Linux the same
# sources are also compiled with `-march=armv8.1-a+lse`, and those actions
# must be analyzed so the LSE code paths (atomics and the runtime gate) are
# not taken on trust.
LSE_CONFIG = "arm64-lse"
CONFIG_DIAGNOSTICS = (
    "unknown check",
    "invalid configuration",
    "config-file",
)
ANALYZER_CHECK = "clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling"
# Every header installed by tools/install.sh.  These are the headers a
# downstream consumer can include directly, so each one must be covered by an
# explicit header profile or by the include graph rooted at one.
PUBLIC_HEADERS = (
    "bindings/c/include/mpmc.h",
    "bindings/c/include/mpmc/shm.h",
    "bindings/c/include/mpmc/detail/atomics.h",
    "bindings/c/include/mpmc/detail/impl.h",
    "bindings/c/include/mpmc/detail/kernel.inc",
    "bindings/cpp/include/mpmc/shm.hpp",
    "bindings/cpp/include/mpmc/shm_fluent.hpp",
)


def host_cx16_flags() -> tuple[str, ...]:
    """Return the CX16 target flag on x86-64 hosts, and nothing elsewhere.

    The header-only public C surface lowers its 16-byte atomics to
    `cmpxchg16b`, which the x86-64 baseline does not imply.  arm64 has
    single-copy atomics in its baseline and rejects `-mcx16`.
    """
    return ("-mcx16",) if platform.machine().lower() in ("x86_64", "amd64") else ()


CX16_FLAGS = host_cx16_flags()

# Files that are not Bazel compile actions but are part of the first-party
# tree.  The flags mirror the consumer/harness build documented in the file or
# in `tools/verify_cbmc.sh`.  A source may appear more than once when it is
# analyzed under more than one language profile.
EXPLICIT_PROFILES: tuple[tuple[str, tuple[str, ...]], ...] = (
    # arm64-only Bazel target: the x86 static-analysis runner still parses the
    # C source with the test seam enabled so the file is not silently skipped.
    (
        "bindings/c/tests/test_lse_gate.c",
        (
            "-std=c11",
            "-DMPMC_TEST_LSE_UNAVAILABLE=1",
            "-Ibindings/c/include",
        ),
    ),
    # Source-level CBMC harnesses are not Bazel targets.  They are parsed with
    # the include roots and defines used by tools/verify_cbmc.sh.  The harness
    # inputs are intentionally nondeterministic, so the only suppressions in
    # these files are line-local NOLINTs for CBMC's uninitialized-input model.
    (
        "verification/cbmc/queue_bytes.c",
        (
            "-std=c11",
            "-Ibindings/c/include",
            "-Ibindings/c/src",
        ),
    ),
    (
        "verification/cbmc/shm_layout.c",
        (
            "-std=c11",
            "-Ibindings/c/include",
            "-Ibindings/c/src",
            "-Ibindings/c/test_support",
            "-DMPMC_SHM_TESTING=1",
        ),
    ),
    (
        "verification/cbmc/shm_name.c",
        (
            "-std=c11",
            "-Ibindings/c/include",
            "-Ibindings/c/src",
            "-Ibindings/c/test_support",
            "-DMPMC_SHM_TESTING=1",
        ),
    ),
    (
        "verification/cbmc/queue_init.c",
        (
            "-std=c11",
            "-Ibindings/c/include",
            "-Ibindings/c/src",
            "-DMPMC_CBMC=1",
            # CBMC predefines __CPROVER__; atomics.h rejects MPMC_CBMC
            # without it.  The assume hook is a no-op for the parser.
            "-D__CPROVER__=1",
            "-D__CPROVER_assume(x)=((void)(x))",
        ),
    ),
    (
        "verification/cbmc/kernel_fifo.c",
        (
            "-std=c11",
            "-Ibindings/c/include",
            "-Ibindings/c/src",
            "-DMPMC_CBMC=1",
            "-D__CPROVER__=1",
        ),
    ),
    # The public C header is also a standalone header-only TU: every installed
    # consumer can include it without a Bazel compile action, and the C++17
    # wrapper half only exists when it is parsed as C++.  Analyze it once as C
    # and once as C++ under the root production profile.
    (
        "bindings/c/include/mpmc.h",
        (
            "-x",
            "c-header",
            "-std=c11",
            "-Ibindings/c/include",
            *CX16_FLAGS,
        ),
    ),
    (
        "bindings/c/include/mpmc.h",
        (
            "-x",
            "c++-header",
            "-std=c++17",
            "-Ibindings/c/include",
            *CX16_FLAGS,
        ),
    ),
    # Header-only public C++ wrappers: no Bazel compile action carries them, so
    # analyze each through an explicit header translation unit under the root
    # production profile.
    (
        "bindings/cpp/include/mpmc/shm.hpp",
        (
            "-x",
            "c++-header",
            "-std=c++17",
            "-Ibindings/c/include",
            "-Ibindings/cpp/include",
        ),
    ),
    (
        "bindings/cpp/include/mpmc/shm_fluent.hpp",
        (
            "-x",
            "c++-header",
            "-std=c++20",
            "-Ibindings/c/include",
            "-Ibindings/cpp/include",
        ),
    ),
    (
        "bench/shm/fluent_bench.cpp",
        (
            "-std=c++20",
            "-Ibindings/c/include",
            "-Ibindings/cpp/include",
            "-Ibench/shm",
        ),
    ),
    # Historical comparison against the external C++ reference queue.  It is
    # not a Bazel target in the default build; bench/reference/ holds the
    # analysis-only, un-linkable stub for that queue's public interface.  The
    # analysis-only macro is defined here and only in the CodeQL target.
    (
        "bench/compare.cpp",
        (
            "-std=c++17",
            "-DMPMC_REFERENCE_ANALYSIS_ONLY=1",
            "-Ibindings/c/include",
            "-Ibindings/cpp/include",
            "-Ibench/reference",
        ),
    ),
    # Installed consumers include the header-only public C and C++ surfaces, so
    # they need the CX16 target on x86-64.  The FFI consumer declares its own
    # ABI and includes no mpmc header.
    ("tests/consumer/main.c", ("-std=c11", "-Ibindings/c/include", *CX16_FLAGS)),
    ("tests/consumer/main_ffi.c", ("-std=c11", "-Ibindings/c/include")),
    (
        "tests/consumer/main.cpp",
        (
            "-std=c++17",
            "-Ibindings/c/include",
            "-Ibindings/cpp/include",
            *CX16_FLAGS,
        ),
    ),
    (
        "tests/consumer/main_fluent.cpp",
        (
            "-std=c++20",
            "-Ibindings/c/include",
            "-Ibindings/cpp/include",
            *CX16_FLAGS,
        ),
    ),
)

# Tracked first-party C/C++ paths that are deliberately not analyzed.  Every
# entry needs a non-empty reason; the coverage audit fails on an unreasoned or
# stale entry.  Prefer an explicit profile over an exclusion.
EXCLUDED: dict[str, str] = {}


@dataclass(frozen=True)
class TranslationUnit:
    """One source path and the compiler flags used to analyze it."""

    source: str
    flags: tuple[str, ...]
    headers: tuple[str, ...] = ()


def config_for(source: str) -> Path:
    """Return the profile config for a first-party source path."""
    return CHILD_CONFIG if source.startswith(CHILD_PREFIXES) else ROOT_CONFIG


def relative(path: Path) -> str:
    """Return a repository-relative path, or the original path when outside it."""
    try:
        return str(path.relative_to(ROOT))
    except ValueError:
        return str(path)


def verify_config(tidy: str, config: Path) -> None:
    """Validate one config with the selected clang-tidy binary.

    The child config inherits the root profile, and clang-tidy resolves that
    inheritance from the analyzed path, so run from the repository root.  Any
    warning, error, or nonzero status is a configuration failure.
    """
    result = subprocess.run(  # noqa: S603 - fixed argv, no shell
        [tidy, "--verify-config", f"--config-file={config}"],
        cwd=ROOT,
        check=False,
        capture_output=True,
        text=True,
    )
    output = (result.stdout + result.stderr).strip()
    if result.returncode != 0 or result.stderr.strip():
        msg = f"clang-tidy: invalid configuration {relative(config)}:\n{output}"
        raise SystemExit(msg)


def run_bazel(arguments: list[str]) -> str:
    """Run one Bazel query command from the repository root and return stdout."""
    result = subprocess.run(  # noqa: S603 - fixed argv, no shell
        ["bazel", *arguments],  # noqa: S607 - bazel is resolved from PATH
        cwd=ROOT,
        check=False,
        capture_output=True,
        text=True,
    )
    if result.returncode != 0:
        sys.stderr.write(result.stderr)
        raise SystemExit(result.returncode)
    return result.stdout


def command_output(command: list[str]) -> str:
    """Run one helper command and return its stripped stdout."""
    result = subprocess.run(  # noqa: S603 - fixed argv, no shell
        command, check=True, capture_output=True, text=True
    )
    return result.stdout.strip()


def placeholders(execution_root: Path) -> dict[str, str]:
    """Return the Bazel action placeholders that need host-specific values."""
    values = {"__BAZEL_EXECUTION_ROOT__": str(execution_root)}
    if sys.platform == "darwin":
        values["__BAZEL_XCODE_SDKROOT__"] = command_output(["xcrun", "--show-sdk-path"])
        values["__BAZEL_XCODE_DEVELOPER_DIR__"] = command_output(["xcode-select", "-p"])
    return values


def substitute(value: str, values: dict[str, str]) -> str:
    """Replace every Bazel placeholder in `value` with its host value."""
    for key, replacement in values.items():
        value = value.replace(key, replacement)
    return value


def lse_profile_required() -> bool:
    """Return True when the host runs Linux on arm64.

    The repository's `arm64-lse` config is an arm64 Linux build profile.  On
    x86-64 Linux or macOS it would be rejected or analyze irrelevant flags,
    so the second aquery pass is host-gated.  On a matching host a resolution
    failure is fatal instead of silently skipping the LSE actions.
    """
    return sys.platform.startswith("linux") and platform.machine().lower() in (
        "aarch64",
        "arm64",
    )


def _first_party_source(arguments: list[str]) -> tuple[str, int] | None:
    """Return the normalized first-party source and its `-c` argument index."""
    try:
        source_index = arguments.index("-c")
        source = arguments[source_index + 1]
    except (ValueError, IndexError):
        return None
    normalized = source.removeprefix("./")
    if (
        not normalized.startswith(PREFIXES)
        or Path(normalized).suffix not in SOURCE_SUFFIXES
    ):
        return None
    return normalized, source_index


def _compile_flags(
    arguments: list[str], source_index: int, substitutions: dict[str, str]
) -> list[str]:
    """Return the action arguments except the source, `-c`, and `-o` output."""
    flags: list[str] = []
    skip_next = False
    for index, argument in enumerate(arguments[1:], start=1):
        if index in (source_index, source_index + 1):
            continue
        if skip_next:
            skip_next = False
            continue
        if argument == "-o":
            skip_next = True
            continue
        flags.append(substitute(argument, substitutions))
    return flags


def _artifact_paths(data: dict[str, Any]) -> dict[int, str]:
    """Return Bazel artifact ids mapped to repository-relative paths."""
    fragments = {fragment["id"]: fragment for fragment in data.get("pathFragments", [])}
    resolved: dict[int, str] = {}

    def fragment_path(fragment_id: int) -> str:
        if fragment_id not in resolved:
            fragment = fragments[fragment_id]
            parent = fragment.get("parentId")
            prefix = f"{fragment_path(parent)}/" if parent is not None else ""
            resolved[fragment_id] = prefix + fragment.get("label", "")
        return resolved[fragment_id]

    return {
        artifact["id"]: fragment_path(artifact["pathFragmentId"])
        for artifact in data.get("artifacts", [])
        if "pathFragmentId" in artifact
    }


def _action_inputs(
    data: dict[str, Any], action: dict[str, Any], artifacts: dict[int, str]
) -> set[str]:
    """Return every input path of one Bazel action."""
    depsets = {depset["id"]: depset for depset in data.get("depSetOfFiles", [])}
    seen: set[int] = set()
    pending = list(action.get("inputDepSetIds", []))
    artifact_ids: set[int] = set()
    while pending:
        depset_id = pending.pop()
        if depset_id in seen:
            continue
        seen.add(depset_id)
        depset = depsets.get(depset_id)
        if depset is None:
            continue
        artifact_ids.update(depset.get("directArtifactIds", []))
        pending.extend(depset.get("transitiveDepSetIds", []))
    return {artifacts[item] for item in artifact_ids if item in artifacts}


def _action_units(
    data: dict[str, Any], substitutions: dict[str, str]
) -> list[TranslationUnit]:
    """Return first-party translation units from one aquery JSON payload."""
    artifacts = _artifact_paths(data)
    units: list[TranslationUnit] = []
    for action in data.get("actions", []):
        arguments = action.get("arguments")
        if not arguments:
            continue
        parsed = _first_party_source(arguments)
        if parsed is None:
            continue
        source, source_index = parsed
        flags = _compile_flags(arguments, source_index, substitutions)
        for argument in flags:
            if "__BAZEL_" in argument:
                msg = f"clang-tidy: unresolved Bazel placeholder {argument}"
                raise SystemExit(msg)
        # Bazel reports the header closure of the action, including headers
        # reached through `_virtual_includes` paths.  Keep first-party source
        # paths only; generated and external paths are not tracked headers.
        headers = tuple(
            sorted(
                path.removeprefix("./")
                for path in _action_inputs(data, action, artifacts)
                if not path.startswith(("/", "bazel-out/", "external/"))
                and Path(path).suffix in HEADER_SUFFIXES
            )
        )
        units.append(TranslationUnit(source, tuple(flags), headers))
    return units


def aquery_units(execution_root: Path, config: str | None) -> list[TranslationUnit]:
    """Return first-party compile actions for one Bazel configuration."""
    # Analyze the production configuration: `-c opt` supplies NDEBUG and the
    # optimized code paths.  The strict-warning and sanitizer variants are
    # covered by their own build jobs, not by this static-analysis pass.
    query = 'mnemonic("CppCompile", //...)'
    command = ["aquery", "-c", "opt"]
    if config is not None:
        command.append(f"--config={config}")
    command.extend(["--output=jsonproto", query])
    try:
        payload = run_bazel(command)
    except SystemExit as error:
        if config is None:
            raise
        msg = (
            f"clang-tidy: Bazel could not resolve --config={config}; the LSE "
            "compile actions must be analyzed on an arm64 Linux host"
        )
        raise SystemExit(msg) from error
    substitutions = placeholders(execution_root)
    units = _action_units(json.loads(payload), substitutions)
    if config is not None and not units:
        msg = (
            f"clang-tidy: --config={config} produced no first-party compile "
            "actions; the LSE profile must be analyzed on this host"
        )
        raise SystemExit(msg)
    return units


def compile_actions(execution_root: Path) -> list[TranslationUnit]:
    """Return every analyzed translation unit, including explicit profiles."""
    units: dict[tuple[str, tuple[str, ...]], TranslationUnit] = {}
    configs: list[str | None] = [None]
    if lse_profile_required():
        configs.append(LSE_CONFIG)
    for config in configs:
        for unit in aquery_units(execution_root, config):
            units[(unit.source, unit.flags)] = unit

    bazel_sources = {unit.source for unit in units.values()}
    for source, profile in EXPLICIT_PROFILES:
        if not (ROOT / source).is_file():
            msg = f"clang-tidy: missing explicit source {source}"
            raise SystemExit(msg)
        if source in bazel_sources:
            # A native Bazel action already exists for this architecture.
            continue
        units[(source, profile)] = TranslationUnit(source, profile)

    return sorted(units.values(), key=lambda unit: (unit.source, unit.flags))


def tracked_c_family(suffixes: set[str]) -> list[str]:
    """Return every tracked C/C++ file with one of the given suffixes."""
    patterns = [f"*{suffix}" for suffix in sorted(suffixes)]
    result = subprocess.run(  # noqa: S603 - fixed argv, no shell
        ["git", "ls-files", "-z", "--", *patterns],  # noqa: S607
        cwd=ROOT,
        check=True,
        capture_output=True,
    )
    files = [entry.decode() for entry in result.stdout.split(b"\0") if entry]
    # Archive extraction on some hosts creates AppleDouble sidecars (`._name`)
    # that are not tracked source.  Ignore them in the coverage audit.
    return [path for path in files if not Path(path).name.startswith("._")]


INCLUDE_OPTIONS = ("-I", "-isystem", "-iquote", "-idirafter")
INCLUDE_LINE = re.compile(r'^\s*#\s*include\s*(?:<([^>"]+)>|"([^"]+)")', re.MULTILINE)


def _include_roots(flags: tuple[str, ...]) -> tuple[str, ...]:
    """Return the repository-relative include search roots in one profile."""
    roots: list[str] = []
    index = 0
    while index < len(flags):
        argument = flags[index]
        value: str | None = None
        for option in INCLUDE_OPTIONS:
            if argument == option:
                value = flags[index + 1] if index + 1 < len(flags) else ""
                index += 1
                break
            if argument.startswith(option):
                value = argument[len(option) :]
                break
        if value and not value.startswith("/"):
            roots.append(value)
        index += 1
    return tuple(dict.fromkeys(roots))


def _includes(source: str) -> list[tuple[str, str]]:
    """Return `(angle, quoted)` include spellings from one source file."""
    try:
        text = (ROOT / source).read_text(encoding="utf-8", errors="replace")
    except OSError:
        return []
    return INCLUDE_LINE.findall(text)


def _reachable_headers(
    starts: set[str],
    roots_by_source: dict[str, tuple[str, ...]],
    known_headers: set[str],
) -> set[str]:
    """Return tracked headers reachable through the include graph.

    A quoted include is resolved relative to the including file and then
    against every search root of the unit that owns the include chain; an
    angle include uses only the search roots.  Only repository-relative roots
    can resolve a tracked header, so Bazel output roots are ignored.
    """
    pending = [(source, roots_by_source.get(source, ())) for source in sorted(starts)]
    seen: set[tuple[str, tuple[str, ...]]] = set()
    reached: set[str] = set()
    while pending:
        source, roots = pending.pop()
        key = (source, roots)
        if key in seen:
            continue
        seen.add(key)
        for angle, quoted in _includes(source):
            include = angle or quoted
            candidates: list[str] = []
            if quoted:
                candidates.append(
                    posixpath.normpath(
                        posixpath.join(posixpath.dirname(source), include)
                    )
                )
            candidates.extend(
                posixpath.normpath(posixpath.join(root, include)) for root in roots
            )
            for candidate in candidates:
                if candidate in known_headers:
                    reached.add(candidate)
                    pending.append((candidate, roots))
                    break
    return reached


def coverage_audit(units: list[TranslationUnit]) -> str:
    """Fail on an unprofiled source or header; return the coverage summary.

    Sources and headers are audited separately.  A source needs a Bazel compile
    action, an explicit profile, or a reasoned exclusion.  A header needs an
    explicit header profile, a reasoned exclusion, or membership in the include
    graph of an analyzed unit.  Public installed headers are additionally
    required to be reached from an explicit header profile, so they are never
    covered only by a test translation unit that happens to include them.
    """
    sources = set(tracked_c_family(SOURCE_SUFFIXES))
    headers = set(tracked_c_family(HEADER_SUFFIXES))
    for path, reason in EXCLUDED.items():
        if not reason.strip():
            msg = f"clang-tidy: exclusion {path} has no reason"
            raise SystemExit(msg)
        if path not in sources and path not in headers:
            msg = f"clang-tidy: exclusion {path} is not a tracked C/C++ file"
            raise SystemExit(msg)

    analyzed_sources = {unit.source for unit in units}
    covered_sources = sources & analyzed_sources
    missing_sources = sorted(sources - covered_sources - set(EXCLUDED))
    if missing_sources:
        msg = f"clang-tidy: unprofiled first-party sources: {missing_sources}"
        raise SystemExit(msg)

    roots_by_source: dict[str, tuple[str, ...]] = {}
    for unit in units:
        previous = roots_by_source.get(unit.source, ())
        roots_by_source[unit.source] = tuple(
            dict.fromkeys((*previous, *_include_roots(unit.flags)))
        )
    reached = _reachable_headers(analyzed_sources, roots_by_source, headers)
    input_headers = {header for unit in units for header in unit.headers}
    header_profiles = {
        unit.source
        for unit in units
        if Path(unit.source).suffix in HEADER_SUFFIXES and unit.source in headers
    }
    covered_headers = headers & (analyzed_sources | reached | input_headers)
    missing_headers = sorted(headers - covered_headers - set(EXCLUDED))
    if missing_headers:
        msg = f"clang-tidy: unprofiled first-party headers: {missing_headers}"
        raise SystemExit(msg)

    public_reached = header_profiles | _reachable_headers(
        header_profiles, roots_by_source, headers
    )
    missing_public = [
        header for header in PUBLIC_HEADERS if header not in public_reached
    ]
    if missing_public:
        msg = (
            "clang-tidy: public headers not covered by an explicit header "
            f"profile or its include graph: {missing_public}"
        )
        raise SystemExit(msg)

    excluded_sources = sorted(path for path in EXCLUDED if path in sources)
    excluded_headers = sorted(path for path in EXCLUDED if path in headers)
    return (
        f"coverage: sources {len(covered_sources)}/{len(sources)} covered, "
        f"{len(excluded_sources)} excluded; headers {len(covered_headers)}/"
        f"{len(headers)} covered, {len(excluded_headers)} excluded "
        f"({len(PUBLIC_HEADERS)} public, header-profile rooted)"
    )


FIRST_PARTY_PREFIXES = ("bindings/", "examples/", "bench/", "verification/", "tests/")
GENERATED_PREFIXES = ("external/", "bazel-out/")
FILTER_SUFFIXES = (
    "*.c",
    "*.cc",
    "*.cpp",
    "*.cxx",
    "*.h",
    "*.hh",
    "*.hpp",
    "*.hxx",
    "*.inc",
)
QUOTED_INCLUDE = re.compile(r'^\s*#\s*include\s+"([^"]+)"', re.MULTILINE)
# clang-tidy applies the line filter to every location of a diagnostic,
# including the "previously declared here" note.  The macOS SDK <sys/sysctl.h>
# redeclaration of sysctlbyname is therefore allowed by the first-party
# declaration below; excluding that one line filters the SDK diagnostic while
# the rest of the file stays analyzable.
FILTER_ANCHORS = {
    "bindings/c/include/mpmc/detail/atomics.h": re.compile(
        r"^\s*extern int sysctlbyname\("
    ),
}


def tracked_first_party_files() -> list[str]:
    """Return every tracked first-party C/C++ source and header."""
    result = subprocess.run(  # noqa: S603 - fixed argv, no shell
        ["git", "ls-files", "-z", "--", *FILTER_SUFFIXES],  # noqa: S607
        cwd=ROOT,
        check=True,
        capture_output=True,
    )
    files = [entry.decode() for entry in result.stdout.split(b"\0") if entry]
    return [
        path
        for path in files
        if path.startswith(FIRST_PARTY_PREFIXES)
        and not Path(path).name.startswith("._")
    ]


def first_party_line_filter() -> str:
    """Return the clang-tidy line filter for every first-party file.

    The filter is an allowlist of repository-relative paths.  clang-tidy
    matches a path when the diagnostic path ends with the filter entry, so a
    relative entry also covers the absolute path clang-tidy prints.  Quoted
    includes that contain `..` are kept as written because clang-tidy does not
    normalize the diagnostic path (for example
    `bench/comparators/../shm/bench_common.h`).
    """
    files = tracked_first_party_files()
    names = set(files)
    excluded: dict[str, set[int]] = {}
    for source in files:
        text = (ROOT / source).read_text(encoding="utf-8", errors="replace")
        anchor = FILTER_ANCHORS.get(source)
        if anchor is not None:
            excluded[source] = {
                index
                for index, line in enumerate(text.splitlines(), start=1)
                if anchor.search(line)
            }
        for include in QUOTED_INCLUDE.findall(text):
            if ".." not in include:
                continue
            candidate = posixpath.join(posixpath.dirname(source), include)
            if candidate.startswith(FIRST_PARTY_PREFIXES):
                names.add(candidate)
    entries = [
        {"name": name, "lines": _filter_ranges(excluded.get(name, set()))}
        for name in sorted(names)
    ]
    return json.dumps(entries, separators=(",", ":"))


def _filter_ranges(excluded: set[int]) -> list[list[int]]:
    """Return whole-file line ranges with the excluded lines removed."""
    ranges: list[list[int]] = []
    start = 1
    for line in sorted(excluded):
        if start <= line - 1:
            ranges.append([start, line - 1])
        start = line + 1
    if start <= 2**31 - 1:
        ranges.append([start, 2**31 - 1])
    return ranges


def localize_flag(value: str, execution_root: Path) -> str:
    """Map Bazel-generated paths to the execution root for a repo-root CWD."""
    if value.startswith(GENERATED_PREFIXES):
        return str(execution_root / value)
    return value


def localize_flags(flags: tuple[str, ...], execution_root: Path) -> tuple[str, ...]:
    """Make Bazel action flags usable with a repository-root working directory.

    Sources stay repository-relative so `.clang-tidy` and first-party headers
    resolve naturally.  Generated/external include roots live under the Bazel
    execution root.  First-party include roots passed with `-isystem` are
    promoted to `-I` so LLVM does not suppress diagnostics in our own headers.
    """
    localized: list[str] = []
    include_options = {
        "-I",
        "-isystem",
        "-iquote",
        "-idirafter",
        "-include",
        "-imacros",
    }
    index = 0
    while index < len(flags):
        argument = flags[index]
        if argument in include_options:
            value = flags[index + 1] if index + 1 < len(flags) else ""
            localized_value = localize_flag(value, execution_root)
            if argument == "-isystem" and localized_value.startswith(
                FIRST_PARTY_PREFIXES
            ):
                localized.append("-I")
            else:
                localized.append(argument)
            localized.append(localized_value)
            index += 2
            continue
        if argument.startswith("-isystem") and argument != "-isystem":
            value = localize_flag(argument[len("-isystem") :], execution_root)
            localized.append(
                "-I" + value
                if value.startswith(FIRST_PARTY_PREFIXES)
                else "-isystem" + value
            )
        elif argument.startswith("-I") and argument != "-I":
            localized.append("-I" + localize_flag(argument[2:], execution_root))
        else:
            localized.append(localize_flag(argument, execution_root))
        index += 1
    return tuple(localized)


def run_tidy(
    tidy: str, execution_root: Path, unit: TranslationUnit, line_filter: str
) -> tuple[TranslationUnit, int, str]:
    """Run clang-tidy on one translation unit and return its exit status/output."""
    result = subprocess.run(  # noqa: S603 - fixed argv, no shell
        [
            tidy,
            f"--config-file={config_for(unit.source)}",
            f"--line-filter={line_filter}",
            unit.source,
            "--",
            *localize_flags(unit.flags, execution_root),
        ],
        cwd=ROOT,
        check=False,
        capture_output=True,
        text=True,
    )
    output = result.stdout + result.stderr
    returncode = result.returncode
    # A successful TU may still print suppressed-diagnostic statistics.  Any
    # configuration diagnostic, however, must fail rather than be discarded.
    if returncode == 0 and any(marker in output for marker in CONFIG_DIAGNOSTICS):
        returncode = 1
    return unit, returncode, output


# The self-test deliberately declares the checked function itself, without a
# libc header.  Apple SDK and glibc `_FORTIFY_SOURCE` builds rewrite the real
# `memcpy` name into a macro or builtin, so a libc-based fixture would not
# exercise the check on every host.
SELFTEST_HEADER = (
    "#include <stddef.h>\n\n"
    "void *memcpy(void *destination, const void *source, size_t count);\n\n"
)
SELFTEST_CALL = (
    "  (void)memcpy(destination, source, count);"
    " // NOLINT(misc-include-cleaner): fixture\n"
)
SELFTEST_UNSAFE = (
    SELFTEST_HEADER
    + "void analyzer_probe(void *destination, const void *source, size_t count) {\n"
    + SELFTEST_CALL
    + "}\n"
)
SELFTEST_SUPPRESSED = (
    SELFTEST_HEADER
    + "void analyzer_probe(void *destination, const void *source, size_t count) {\n"
    + "  // NOLINTNEXTLINE("
    + ANALYZER_CHECK
    + "): self-test of the line-local Annex-K exemption\n"
    + SELFTEST_CALL
    + "}\n"
)


def run_selftest(tidy: str) -> None:
    """Prove the Annex-K check is active and a line-local NOLINT is honored."""
    with tempfile.TemporaryDirectory(prefix="mpmc-clang-tidy-selftest-") as tmp:
        directory = Path(tmp)
        cases = (
            ("unsafe.c", SELFTEST_UNSAFE, True),
            ("suppressed.c", SELFTEST_SUPPRESSED, False),
        )
        for name, contents, expect_finding in cases:
            source = directory / name
            source.write_text(contents, encoding="utf-8")
            result = subprocess.run(  # noqa: S603 - fixed argv, no shell
                [
                    tidy,
                    f"--config-file={ROOT_CONFIG}",
                    "--quiet",
                    str(source),
                    "--",
                    "-std=c11",
                ],
                cwd=ROOT,
                check=False,
                capture_output=True,
                text=True,
            )
            output = result.stdout + result.stderr
            reported = ANALYZER_CHECK in output
            if expect_finding and not (reported and result.returncode != 0):
                msg = (
                    "clang-tidy: self-test did not report the active "
                    f"{ANALYZER_CHECK} check:\n{output}"
                )
                raise SystemExit(msg)
            if not expect_finding and (reported or result.returncode != 0):
                msg = (
                    "clang-tidy: self-test line-local suppression failed for "
                    f"{ANALYZER_CHECK}:\n{output}"
                )
                raise SystemExit(msg)


def main() -> int:
    """Validate the profiles, analyze every translation unit, and report failures."""
    parser = argparse.ArgumentParser()
    parser.add_argument(
        "--jobs",
        type=int,
        default=max(1, min(8, os.cpu_count() or 1)),
        help="parallel clang-tidy processes",
    )
    parser.add_argument(
        "--tidy",
        default=os.environ.get("CLANG_TIDY", "clang-tidy"),
        help="clang-tidy binary",
    )
    args = parser.parse_args()

    for config in (ROOT_CONFIG, CHILD_CONFIG):
        verify_config(args.tidy, config)
        print(f"clang-tidy: configuration {relative(config)} is valid")

    run_selftest(args.tidy)
    print(f"clang-tidy: self-test: {ANALYZER_CHECK} is active and suppressed")

    execution_root = Path(run_bazel(["info", "execution_root"]).strip())
    units = compile_actions(execution_root)
    if not units:
        print("clang-tidy: no first-party C/C++ compile actions found", file=sys.stderr)
        return 1
    coverage = coverage_audit(units)

    line_filter = first_party_line_filter()
    failures: list[tuple[TranslationUnit, str]] = []
    with ThreadPoolExecutor(max_workers=args.jobs) as pool:
        pending = [
            pool.submit(run_tidy, args.tidy, execution_root, unit, line_filter)
            for unit in units
        ]
        for future in as_completed(pending):
            unit, returncode, output = future.result()
            if returncode != 0:
                failures.append((unit, output))

    for unit, output in failures:
        print(f"clang-tidy: {unit.source}", file=sys.stderr)
        print(output, file=sys.stderr)
    if failures:
        print(
            f"clang-tidy: {len(failures)} of {len(units)} translation units "
            "reported findings",
            file=sys.stderr,
        )
        return 1

    print(f"clang-tidy: {coverage}")
    print(f"clang-tidy: {len(units)} translation units passed")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
