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
every tracked header must either have an explicit header profile or be observed
by the C preprocessor while analyzing a unit with that unit's real flags.
Bazel's reported `input_headers` are deliberately not accepted: they include
headers that the preprocessor never reaches, such as headers behind an
inactive branch.  Public installed headers are additionally required to be
reachable from an explicit header profile.

On Linux, a second `misc-include-cleaner` pass runs over a copy of the tree
with every `misc-include-cleaner` NOLINT removed.  The macOS SDK header model
needs those annotations; the audit proves they do not hide first-party
findings on the host where the model is complete.  A synthetic self-test
exercises the stripping logic on every host.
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
MODERNIZE_CHECK = "modernize-use-trailing-return-type"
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


def _action_units(
    data: dict[str, Any], substitutions: dict[str, str]
) -> list[TranslationUnit]:
    """Return first-party translation units from one aquery JSON payload."""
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
        units.append(TranslationUnit(source, tuple(flags)))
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


# Bazel writes a depfile for every compile action.  `-M` must not inherit that
# output request, or the preprocessor scan would try to write Bazel's depfile
# and fail outside the sandbox.
DEPENDENCY_FLAGS = {"-MD", "-MMD", "-MG", "-MP"}
DEPENDENCY_VALUE_FLAGS = {"-MF", "-MT", "-MQ", "-MJ"}


def strip_dependency_flags(flags: tuple[str, ...]) -> tuple[str, ...]:
    """Remove Bazel's depfile options from one compile command."""
    stripped: list[str] = []
    skip_next = False
    for argument in flags:
        if skip_next:
            skip_next = False
            continue
        if argument in DEPENDENCY_VALUE_FLAGS:
            skip_next = True
            continue
        if argument in DEPENDENCY_FLAGS:
            continue
        if any(
            argument.startswith(option) and argument != option
            for option in DEPENDENCY_VALUE_FLAGS
        ):
            continue
        stripped.append(argument)
    return tuple(stripped)


def _makefile_words(output: str) -> list[str]:
    """Return the dependency words from one `clang -M` makefile output."""
    flattened = output.replace("\\\n", " ")
    if ":" not in flattened:
        msg = f"clang-tidy: preprocessor output has no dependency rule:\n{output}"
        raise SystemExit(msg)
    _, _, dependencies = flattened.partition(":")
    words: list[str] = []
    current: list[str] = []
    escaped = False
    for character in dependencies:
        if escaped:
            current.append(character)
            escaped = False
        elif character == "\\":
            escaped = True
        elif character.isspace():
            if current:
                words.append("".join(current))
                current = []
        else:
            current.append(character)
    if escaped:
        current.append("\\")
    if current:
        words.append("".join(current))
    return words


def _repository_path(word: str, root: Path) -> str | None:
    """Map one dependency path to a repository-relative path when it is inside."""
    path = Path(word)
    if path.is_absolute():
        try:
            return path.resolve().relative_to(root).as_posix()
        except ValueError:
            return None
    normalized = posixpath.normpath(word)
    if normalized == ".." or normalized.startswith("../"):
        return None
    return normalized


def preprocessor_headers(
    compiler: str,
    source: str,
    flags: tuple[str, ...],
    cwd: Path,
    root: Path,
) -> set[str]:
    """Return every dependency path the real preprocessor observes for a unit."""
    command = [compiler, *flags, "-M", source]
    try:
        result = subprocess.run(  # noqa: S603 - fixed argv, no shell
            command,
            cwd=cwd,
            check=False,
            capture_output=True,
            text=True,
        )
    except FileNotFoundError:
        msg = f"clang-tidy: C compiler {compiler} not found; set --compiler or CC"
        raise SystemExit(msg) from None
    if result.returncode != 0:
        output = (result.stdout + result.stderr).strip()
        msg = f"clang-tidy: preprocessor scan failed for {source}:\n{output}"
        raise SystemExit(msg)
    headers: set[str] = set()
    for word in _makefile_words(result.stdout):
        path = _repository_path(word, root)
        if path is not None:
            headers.add(path)
    return headers


def _observed_headers(
    compiler: str,
    unit: TranslationUnit,
    execution_root: Path,
    known_headers: set[str],
) -> set[str]:
    """Return the tracked headers the preprocessor observes for one unit."""
    flags = strip_dependency_flags(localize_flags(unit.flags, execution_root))
    dependencies = preprocessor_headers(
        compiler, unit.source, flags, ROOT, ROOT.resolve()
    )
    return dependencies & known_headers


def coverage_audit(
    units: list[TranslationUnit], compiler: str, execution_root: Path
) -> str:
    """Fail on an unprofiled source or header; return the coverage summary.

    Sources and headers are audited separately.  A source needs a Bazel compile
    action, an explicit profile, or a reasoned exclusion.  A header needs an
    explicit header profile, a reasoned exclusion, or to be observed by the
    preprocessor while analyzing an actual unit with that unit's flags.  Bazel
    `input_headers` are not accepted because they include dead-branch inputs.
    Public installed headers are additionally required to be reached from an
    explicit header profile, so they are never covered only by a test
    translation unit that happens to include them.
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

    observed: set[str] = set()
    for unit in units:
        observed.update(_observed_headers(compiler, unit, execution_root, headers))
    header_profiles = {
        unit.source
        for unit in units
        if Path(unit.source).suffix in HEADER_SUFFIXES and unit.source in headers
    }
    covered_headers = headers & (analyzed_sources | observed)
    missing_headers = sorted(headers - covered_headers - set(EXCLUDED))
    if missing_headers:
        msg = (
            "clang-tidy: first-party headers not observed by the preprocessor "
            f"and without a header profile: {missing_headers}"
        )
        raise SystemExit(msg)

    public_observed: set[str] = set()
    for unit in units:
        if unit.source in header_profiles:
            public_observed.update(
                _observed_headers(compiler, unit, execution_root, headers)
            )
    public_reached = header_profiles | (headers & public_observed)
    missing_public = [
        header for header in PUBLIC_HEADERS if header not in public_reached
    ]
    if missing_public:
        msg = (
            "clang-tidy: public headers not observed from an explicit header "
            f"profile: {missing_public}"
        )
        raise SystemExit(msg)

    excluded_sources = sorted(path for path in EXCLUDED if path in sources)
    excluded_headers = sorted(path for path in EXCLUDED if path in headers)
    return (
        f"coverage: sources {len(covered_sources)}/{len(sources)} covered, "
        f"{len(excluded_sources)} excluded; headers {len(covered_headers)}/"
        f"{len(headers)} covered, {len(excluded_headers)} excluded "
        f"({len(PUBLIC_HEADERS)} public, preprocessor-observed)"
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

    The filter is an allowlist of repository-relative paths with full-file
    ranges; it suppresses third-party and SDK diagnostics without excluding
    any first-party line.  clang-tidy matches a path when the diagnostic path
    ends with the filter entry, so a relative entry also covers the absolute
    path clang-tidy prints.  Quoted includes that contain `..` are kept as
    written because clang-tidy does not normalize the diagnostic path (for
    example `bench/comparators/../shm/bench_common.h`).
    """
    files = tracked_first_party_files()
    names = set(files)
    for source in files:
        text = (ROOT / source).read_text(encoding="utf-8", errors="replace")
        for include in QUOTED_INCLUDE.findall(text):
            if ".." not in include:
                continue
            candidate = posixpath.join(posixpath.dirname(source), include)
            if candidate.startswith(FIRST_PARTY_PREFIXES):
                names.add(candidate)
    entries = [{"name": name, "lines": [[1, 2**31 - 1]]} for name in sorted(names)]
    return json.dumps(entries, separators=(",", ":"))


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


INCLUDE_CLEANER_CHECK = "misc-include-cleaner"
NOLINT_DIRECTIVE = re.compile(
    r"NOLINT(?P<kind>BEGIN|END|NEXTLINE)?(?P<checks>\s*\([^)]*\))?"
)


def _nolint_mentions_include_cleaner(match: re.Match[str]) -> bool:
    """Return True when one NOLINT directive suppresses include-cleaner."""
    checks = match.group("checks")
    if checks is None:
        # A bare NOLINT suppresses every check, including include-cleaner.
        return True
    return INCLUDE_CLEANER_CHECK in checks


def _nolint_directives(
    lines: list[str],
) -> list[tuple[int, re.Match[str]]]:
    """Return every NOLINT directive that appears inside a C/C++ comment."""
    directives: list[tuple[int, re.Match[str]]] = []
    for index, line in enumerate(lines):
        for match in NOLINT_DIRECTIVE.finditer(line):
            comment = line.rfind("//", 0, match.start())
            block = line.rfind("/*", 0, match.start())
            if comment == -1 and block == -1:
                continue
            directives.append((index, match))
    return directives


def _include_cleaner_removals(
    directives: list[tuple[int, re.Match[str]]],
) -> set[tuple[int, int]]:
    """Return the line/column positions of include-cleaner NOLINTs to remove."""
    remove: set[tuple[int, int]] = set()
    stack: list[tuple[int, re.Match[str]]] = []
    for index, match in directives:
        kind = match.group("kind")
        if kind == "BEGIN":
            stack.append((index, match))
        elif kind == "END":
            if stack:
                begin_index, begin_match = stack.pop()
                if _nolint_mentions_include_cleaner(
                    begin_match
                ) or _nolint_mentions_include_cleaner(match):
                    remove.add((begin_index, begin_match.start()))
                    remove.add((index, match.start()))
        elif _nolint_mentions_include_cleaner(match):
            remove.add((index, match.start()))
    # An unmatched BEGIN/END still suppresses include-cleaner on its own line.
    for index, match in stack:
        if _nolint_mentions_include_cleaner(match):
            remove.add((index, match.start()))
    return remove


def _remove_nolint_directives(lines: list[str], remove: set[tuple[int, int]]) -> None:
    """Delete marked NOLINT tokens from their lines without changing line count."""
    by_line: dict[int, list[int]] = {}
    for index, start in remove:
        by_line.setdefault(index, []).append(start)
    for index, starts in by_line.items():
        line = lines[index]
        for start in sorted(starts, reverse=True):
            directive = NOLINT_DIRECTIVE.match(line, start)
            if directive is not None:
                line = line[: directive.start()] + line[directive.end() :]
        lines[index] = line


def strip_include_cleaner_nolints(text: str) -> str:
    """Remove every `misc-include-cleaner` NOLINT while preserving line count.

    NOLINTBEGIN/NOLINTEND are handled as pairs: if either end names the
    include-cleaner check, both directives are removed so the audit copy stays
    balanced.  Other check names are not relevant because the audit runs only
    the include-cleaner check.
    """
    lines = text.splitlines(keepends=True)
    remove = _include_cleaner_removals(_nolint_directives(lines))
    _remove_nolint_directives(lines, remove)
    return "".join(lines)


def _run_include_cleaner(
    tidy: str, source: str, flags: tuple[str, ...], cwd: Path
) -> tuple[str, int, str]:
    """Run only `misc-include-cleaner` on one source in an audit copy."""
    result = subprocess.run(  # noqa: S603 - fixed argv, no shell
        [
            tidy,
            f"--config-file={ROOT_CONFIG}",
            "--checks=-*,misc-include-cleaner",
            "--quiet",
            source,
            "--",
            *flags,
        ],
        cwd=cwd,
        check=False,
        capture_output=True,
        text=True,
    )
    return source, result.returncode, result.stdout + result.stderr


def include_cleaner_audit(
    tidy: str, units: list[TranslationUnit], execution_root: Path, jobs: int
) -> None:
    """Prove the include-cleaner annotations hide no first-party finding.

    The audit copies every tracked first-party C/C++ file, removes every
    `misc-include-cleaner` NOLINT, and analyzes each unit with the copy as the
    working directory.  Relative include roots therefore resolve inside the
    copy, while Bazel output roots still resolve through the execution root.
    """
    with tempfile.TemporaryDirectory(prefix="mpmc-include-cleaner-") as tmp:
        copy_root = Path(tmp)
        for path in tracked_first_party_files():
            copy_source = copy_root / path
            copy_source.parent.mkdir(parents=True, exist_ok=True)
            text = (ROOT / path).read_text(encoding="utf-8", errors="replace")
            copy_source.write_text(
                strip_include_cleaner_nolints(text), encoding="utf-8"
            )
        failures: list[tuple[str, str]] = []
        with ThreadPoolExecutor(max_workers=jobs) as pool:
            pending = [
                pool.submit(
                    _run_include_cleaner,
                    tidy,
                    unit.source,
                    localize_flags(unit.flags, execution_root),
                    copy_root,
                )
                for unit in units
            ]
            for future in as_completed(pending):
                failed_source, returncode, output = future.result()
                if returncode != 0:
                    failures.append((failed_source, output))
        for failed_source, output in failures:
            print(
                f"clang-tidy include-cleaner audit: {failed_source}",
                file=sys.stderr,
            )
            print(output, file=sys.stderr)
        if failures:
            msg = (
                f"clang-tidy: include-cleaner audit found findings in "
                f"{len(failures)} of {len(units)} units after annotations "
                "were stripped"
            )
            raise SystemExit(msg)
    print(
        "clang-tidy: include-cleaner audit: "
        f"{len(units)} units passed with annotations stripped"
    )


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


def run_dependency_selftest(compiler: str) -> None:
    """Prove the preprocessor scan ignores headers behind an inactive branch."""
    with tempfile.TemporaryDirectory(prefix="mpmc-dependency-selftest-") as tmp:
        directory = Path(tmp)
        (directory / "live.h").write_text("#pragma once\n", encoding="utf-8")
        (directory / "dead.h").write_text("#pragma once\n", encoding="utf-8")
        (directory / "source.c").write_text(
            '#include "live.h"\n'
            "#if 0\n"
            '#include "dead.h"\n'
            "#endif\n"
            "#ifdef NEVER_DEFINED\n"
            '#include "dead.h"\n'
            "#endif\n"
            "int probe;\n",
            encoding="utf-8",
        )
        headers = preprocessor_headers(compiler, "source.c", (), directory, directory)
        if "live.h" not in headers or "dead.h" in headers:
            msg = (
                "clang-tidy: dependency self-test failed; inactive-branch "
                f"headers were not excluded: {sorted(headers)}"
            )
            raise SystemExit(msg)


def run_check_specific_selftest(tidy: str) -> None:
    """Prove a check-specific NOLINT leaves other checks on the line active."""
    checks = "-*,readability-redundant-declaration,readability-identifier-length"

    def diagnose(fixture: str) -> str:
        with tempfile.TemporaryDirectory(prefix="mpmc-check-specific-") as tmp:
            source = Path(tmp) / "fixture.c"
            source.write_text(fixture, encoding="utf-8")
            result = subprocess.run(  # noqa: S603 - fixed argv, no shell
                [
                    tidy,
                    f"--config-file={ROOT_CONFIG}",
                    f"--checks={checks}",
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
        return result.stdout + result.stderr

    unsuppressed = (
        "extern int fixture_probe(const char *x);\n"
        "extern int fixture_probe(const char *x);\n"
    )
    if "readability-redundant-declaration" not in diagnose(unsuppressed):
        msg = (
            "clang-tidy: check-specific NOLINT self-test failed; the "
            "unsuppressed duplicate declaration was not reported"
        )
        raise SystemExit(msg)
    fixture = (
        "extern int fixture_probe(const char *x);\n"
        "// NOLINTNEXTLINE(readability-redundant-declaration): fixture\n"
        "extern int fixture_probe(const char *x);\n"
    )
    output = diagnose(fixture)
    identifier = "readability-identifier-length" in output
    redundant = "readability-redundant-declaration" in output
    if not identifier or redundant:
        msg = (
            "clang-tidy: check-specific NOLINT self-test failed; "
            "readability-redundant-declaration must be suppressed while "
            f"readability-identifier-length still reports:\n{output}"
        )
        raise SystemExit(msg)


def run_include_cleaner_selftest(tidy: str) -> None:
    """Prove include-cleaner annotations are honored and can be stripped."""
    used = (
        "#include <stdio.h>\n"
        "#include <pthread.h>\n"
        'int main(void) { return puts("x") < 0; }\n'
    )
    suppressed = (
        "#include <stdio.h>\n"
        "// NOLINTNEXTLINE(misc-include-cleaner): fixture\n"
        "#include <pthread.h>\n"
        'int main(void) { return puts("x") < 0; }\n'
    )
    with tempfile.TemporaryDirectory(prefix="mpmc-include-cleaner-selftest-") as tmp:
        directory = Path(tmp)
        (directory / "used.c").write_text(used, encoding="utf-8")
        (directory / "suppressed.c").write_text(suppressed, encoding="utf-8")
        (directory / "stripped.c").write_text(
            strip_include_cleaner_nolints(suppressed), encoding="utf-8"
        )
        _, used_status, used_output = _run_include_cleaner(
            tidy, "used.c", (), directory
        )
        _, suppressed_status, suppressed_output = _run_include_cleaner(
            tidy, "suppressed.c", (), directory
        )
        _, stripped_status, stripped_output = _run_include_cleaner(
            tidy, "stripped.c", (), directory
        )
    if used_status == 0 or INCLUDE_CLEANER_CHECK not in used_output:
        msg = (
            "clang-tidy: include-cleaner self-test did not report the unused "
            f"header:\n{used_output}"
        )
        raise SystemExit(msg)
    if suppressed_status != 0 or INCLUDE_CLEANER_CHECK in suppressed_output:
        msg = (
            "clang-tidy: include-cleaner self-test line-local suppression "
            f"failed:\n{suppressed_output}"
        )
        raise SystemExit(msg)
    if stripped_status == 0 or INCLUDE_CLEANER_CHECK not in stripped_output:
        msg = (
            "clang-tidy: include-cleaner self-test did not restore the "
            f"finding after stripping the annotation:\n{stripped_output}"
        )
        raise SystemExit(msg)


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


def run_modernize_selftest(tidy: str) -> None:
    """Prove the whole modernize family stays enabled and a probe is reported."""
    disabled = re.search(
        r'^\s*-\s+"-modernize-',
        ROOT_CONFIG.read_text(encoding="utf-8"),
        re.MULTILINE,
    )
    if disabled is not None:
        msg = (
            "clang-tidy: modernize self-test failed; the root profile disables "
            "a modernize check"
        )
        raise SystemExit(msg)
    with tempfile.TemporaryDirectory(prefix="mpmc-modernize-selftest-") as tmp:
        source = Path(tmp) / "probe.cpp"
        source.write_text("int modernize_probe() { return 0; }\n", encoding="utf-8")
        result = subprocess.run(  # noqa: S603 - fixed argv, no shell
            [
                tidy,
                f"--config-file={ROOT_CONFIG}",
                "--quiet",
                str(source),
                "--",
                "-std=c++17",
            ],
            cwd=ROOT,
            check=False,
            capture_output=True,
            text=True,
        )
    output = result.stdout + result.stderr
    if MODERNIZE_CHECK not in output or result.returncode == 0:
        msg = (
            "clang-tidy: modernize self-test did not report the active "
            f"{MODERNIZE_CHECK} check:\n{output}"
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
    parser.add_argument(
        "--compiler",
        default=os.environ.get("CC", "clang"),
        help="C compiler used for the preprocessor dependency scan",
    )
    parser.add_argument(
        "--include-cleaner-audit",
        choices=("auto", "always", "never"),
        default="auto",
        help=(
            "run the annotation-stripped include-cleaner audit; auto runs it "
            "on Linux, where the SDK header model gaps do not apply"
        ),
    )
    args = parser.parse_args()

    for config in (ROOT_CONFIG, CHILD_CONFIG):
        verify_config(args.tidy, config)
        print(f"clang-tidy: configuration {relative(config)} is valid")

    run_selftest(args.tidy)
    print(f"clang-tidy: self-test: {ANALYZER_CHECK} is active and suppressed")
    run_dependency_selftest(args.compiler)
    print("clang-tidy: self-test: preprocessor scan ignores inactive branches")
    run_check_specific_selftest(args.tidy)
    print("clang-tidy: self-test: check-specific NOLINT leaves other checks active")
    run_modernize_selftest(args.tidy)
    print(f"clang-tidy: self-test: {MODERNIZE_CHECK} is active for a probe")
    run_include_cleaner_selftest(args.tidy)
    print("clang-tidy: self-test: include-cleaner annotations are strippable")

    execution_root = Path(run_bazel(["info", "execution_root"]).strip())
    units = compile_actions(execution_root)
    if not units:
        print("clang-tidy: no first-party C/C++ compile actions found", file=sys.stderr)
        return 1
    coverage = coverage_audit(units, args.compiler, execution_root)

    audit_mode = args.include_cleaner_audit
    if audit_mode == "always" or (
        audit_mode == "auto" and sys.platform.startswith("linux")
    ):
        include_cleaner_audit(args.tidy, units, execution_root, args.jobs)
    else:
        print(
            "clang-tidy: include-cleaner audit: skipped on this host "
            "(the macOS SDK model gaps are the documented exception)"
        )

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
