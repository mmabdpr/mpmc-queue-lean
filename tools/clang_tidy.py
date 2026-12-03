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
    # not a Bazel target; bench/reference/ holds the analysis-only stub for
    # that queue's public interface.  The stub is never part of a real build.
    (
        "bench/compare.cpp",
        (
            "-std=c++17",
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

# Every tracked first-party C/C++ source is analyzed either through a Bazel
# compile action, an explicit profile, or a documented exclusion.  The coverage
# audit below fails when a source is in none of those sets, so a new exclusion
# must be added deliberately and justified here.
EXCLUDED: set[str] = set()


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

    tracked_result = subprocess.run(
        [  # noqa: S607 - git is resolved from PATH
            "git",
            "ls-files",
            "-z",
            "--",
            "*.c",
            "*.cpp",
            "*.cc",
            "*.cxx",
        ],
        cwd=ROOT,
        check=True,
        capture_output=True,
    )
    tracked = [entry.decode() for entry in tracked_result.stdout.split(b"\0") if entry]
    # Archive extraction on some hosts creates AppleDouble sidecars (`._name`)
    # that are not tracked source.  Ignore them in the coverage audit.
    tracked = [source for source in tracked if not Path(source).name.startswith("._")]
    covered = {unit.source for unit in units.values()}
    missing = sorted(
        source
        for source in tracked
        if source.startswith(PREFIXES)
        and source not in covered
        and source not in EXCLUDED
    )
    if missing:
        msg = f"clang-tidy: unprofiled first-party sources: {missing}"
        raise SystemExit(msg)

    return sorted(units.values(), key=lambda unit: (unit.source, unit.flags))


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

    execution_root = Path(run_bazel(["info", "execution_root"]).strip())
    units = compile_actions(execution_root)
    if not units:
        print("clang-tidy: no first-party C/C++ compile actions found", file=sys.stderr)
        return 1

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

    print(f"clang-tidy: {len(units)} translation units passed")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
