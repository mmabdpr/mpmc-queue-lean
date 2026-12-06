#!/usr/bin/env python3
# Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
# SPDX-License-Identifier: CPAL-1.0
"""Fail-closed CI guards for generated files, atomics, and kernel suppressions.

``generated`` compares the exact generator-owned file set with ``git ls-files``
and then captures ``git status`` into a separate command whose exit status is
checked.  A missing or unexpected generated file, a failed Git call, or
non-empty status output fails the guard; command substitution can no longer
turn a Git failure into a clean result.

``atomics`` runs ``tools/check_shm_atomics.sh`` in required mode.  The audit's
exit 77 means "no disassembler, compiler support, or host architecture", which
is a skip for a local developer but a failure on a supported required CI
runner, so it is reported as an error here.

``kernel-diagnostics`` audits the generated kernel's clang-tidy exceptions.
It first requires exactly the four reviewed generator-owned ``NOLINT``
directive sites in ``kernel.inc``, comparing each line, complete check set, and
reason with an independent allowlist; a bare, widened, moved, missing, or extra
directive fails before anything is stripped.  It then runs clang-tidy on the
real include tree and requires a clean result: the C11 translation unit is the
public C source, and the C++ audit compiles a generated consumer that includes
the public C++ header rather than forcing the C source through the C++
frontend.  Next it runs both audits on a temporary copy with every ``NOLINT``
comment, including a bare ``// NOLINT``, removed and requires exactly the
reviewed generated diagnostics, including every name in a grouped
``[check1,check2]`` diagnostic.  A new diagnostic, a moved site, a diagnostic
outside ``kernel.inc``, or a suppression that hides more than the reviewed
lines fails the audit.

``--selftest`` exercises all policies with injected runners and synthetic
output, without touching the repository or invoking a compiler.
"""

from __future__ import annotations

import argparse
import platform
import re
import shlex
import shutil
import subprocess
import sys
import tempfile
from dataclasses import dataclass
from pathlib import Path
from typing import TYPE_CHECKING

if TYPE_CHECKING:
    from collections.abc import Callable, Sequence

ROOT = Path(__file__).resolve().parents[1]
GENERATED_FILES = (
    "bindings/c/include/mpmc/detail/kernel.inc",
    "bindings/c/tests/kernel_trace.txt",
    "bindings/c/tests/kernel_trace_exhaust.txt",
    "bindings/c/tests/kernel_trace_fuzz_1.txt",
    "bindings/c/tests/kernel_trace_fuzz_2.txt",
    "bindings/c/tests/kernel_trace_fuzz_3.txt",
    "bindings/c/tests/kernel_trace_fuzz_4.txt",
    "bindings/c/tests/kernel_trace_fuzz_5.txt",
    "bindings/c/tests/kernel_trace_fuzz_6.txt",
)
GENERATED_TRACE_GLOB = "bindings/c/tests/kernel_trace*.txt"
GENERATED_PATHS = (*GENERATED_FILES, GENERATED_TRACE_GLOB)
ATOMICS_SCRIPT = ROOT / "tools/check_shm_atomics.sh"
ATOMICS_SKIP = 77
# `check_shm_atomics.sh` reports a probe or search failure separately from a
# missing or invalid instruction sequence.  Classifying the two here keeps an
# infrastructure failure from reading as evidence about the atomic backend.
ATOMICS_PROBE_FAILURE = re.compile(
    r"(?:search failed with exit|compiler macro probe failed|"
    r"compiler macro probe produced no output|nm failed to inspect|"
    r"otool failed to disassemble|llvm-objdump failed to disassemble|"
    r"objdump failed to disassemble)"
)
KERNEL_INC = "bindings/c/include/mpmc/detail/kernel.inc"
KERNEL_SOURCE = "bindings/c/src/mpmc_shm.c"
KERNEL_INCLUDE = "bindings/c/include"
# The stripped C11 header reports only the fixed-ABI parameter-order warning at
# each entry point.  The C++ audit additionally reports the two C++-only
# rewrites the generated directive names.
KERNEL_EXPECTED_DIAGNOSTICS_C = (
    (23, "bugprone-easily-swappable-parameters"),
    (129, "bugprone-easily-swappable-parameters"),
)
KERNEL_EXPECTED_DIAGNOSTICS_CXX = (
    (20, "misc-use-anonymous-namespace"),
    (20, "modernize-use-trailing-return-type"),
    (23, "bugprone-easily-swappable-parameters"),
    (126, "misc-use-anonymous-namespace"),
    (126, "modernize-use-trailing-return-type"),
    (129, "bugprone-easily-swappable-parameters"),
)
CLANG_TIDY_TIMEOUT_SECONDS = 300
X86_64_MACHINES = frozenset({"x86_64", "amd64"})
# The generator owns exactly four suppression directives in ``kernel.inc``.
# The audit verifies this allowlist, including each directive's complete
# check set and reason, before it strips anything, so widening a directive at
# an existing site is an unreviewed suppression change.
GENERATOR_NOLINT_SITES = (
    (
        19,
        (
            "// NOLINTNEXTLINE(misc-use-anonymous-namespace, "
            "modernize-use-trailing-return-type): C++-only rewrites cannot apply "
            "to the shared C11 header"
        ),
    ),
    (
        22,
        (
            "// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): fixed "
            "shared-memory ABI parameter order"
        ),
    ),
    (
        125,
        (
            "// NOLINTNEXTLINE(misc-use-anonymous-namespace, "
            "modernize-use-trailing-return-type): C++-only rewrites cannot apply "
            "to the shared C11 header"
        ),
    ),
    (
        128,
        (
            "// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): fixed "
            "shared-memory ABI parameter order"
        ),
    ),
)
NOLINT_COMMENT = re.compile(
    r"[ \t]*//[ \t]*NOLINT(?:NEXTLINE|BEGIN|END)?(?:\([^)]*\))?[^\n]*"
)
NOLINT_DIRECTIVE = re.compile(r"(?P<directive>//[ \t]*NOLINT[^\n]*)$")
DIAGNOSTIC_LINE = re.compile(
    r"^(?P<path>.+?):(?P<line>\d+):\d+: (?:error|warning): "
    r".* \[(?P<checks>[^\]]+)\]$"
)


@dataclass(frozen=True)
class CommandResult:
    """The exit status and captured text of one subprocess."""

    returncode: int
    stdout: str
    stderr: str


@dataclass(frozen=True)
class Diagnostic:
    """One clang-tidy diagnostic parsed from text output."""

    path: str
    line: int
    check: str


def _run(command: Sequence[str], cwd: Path = ROOT) -> CommandResult:
    """Run one command without raising on failure."""
    try:
        result = subprocess.run(  # noqa: S603 - fixed argument vector, no shell
            command,
            cwd=cwd,
            check=False,
            capture_output=True,
            text=True,
            timeout=CLANG_TIDY_TIMEOUT_SECONDS,
        )
    except OSError as error:
        return CommandResult(127, "", str(error))
    except subprocess.TimeoutExpired as error:
        return CommandResult(124, "", f"timed out: {error}")
    return CommandResult(result.returncode, result.stdout, result.stderr)


def _git(arguments: Sequence[str]) -> CommandResult:
    """Run one Git subcommand and return its result."""
    return _run(["git", *arguments])


def _nul_listed(text: str) -> list[str]:
    """Split NUL-separated ``git ls-files -z`` output."""
    return [name for name in text.split("\0") if name]


def generated_failures(
    run_git: Callable[[Sequence[str]], CommandResult],
) -> list[str]:
    """Return the fail-closed failures for the exact generated-file set."""
    listed = run_git(["ls-files", "-z", "--", *GENERATED_PATHS])
    if listed.returncode != 0:
        detail = listed.stderr.strip() or "no error output"
        return [f"git ls-files failed with exit {listed.returncode}: {detail}"]
    actual = set(_nul_listed(listed.stdout))
    expected = set(GENERATED_FILES)
    missing = sorted(expected - actual)
    unexpected = sorted(actual - expected)
    if missing or unexpected:
        failures = []
        if missing:
            failures.append("generated file set is missing: " + ", ".join(missing))
        if unexpected:
            failures.append(
                "generated file set has unexpected entries: " + ", ".join(unexpected)
            )
        return failures
    status = run_git(["status", "--porcelain", "--", *GENERATED_PATHS])
    if status.returncode != 0:
        detail = status.stderr.strip() or "no error output"
        return [f"git status failed with exit {status.returncode}: {detail}"]
    if status.stdout.strip():
        return [
            "generated kernel or trace files are not clean:",
            status.stdout.rstrip(),
        ]
    return []


def atomics_failures(returncode: int, stderr: str) -> list[str]:
    """Return the required-runner failures for one atomic audit exit status."""
    detail = stderr.strip() or "no diagnostic"
    if returncode == 0:
        return []
    if returncode == ATOMICS_SKIP:
        return [
            (
                f"atomic backend audit skipped with exit {ATOMICS_SKIP} on a "
                f"required runner: {detail}"
            )
        ]
    if ATOMICS_PROBE_FAILURE.search(stderr):
        return [
            (
                f"atomic backend audit probe/search failed with exit "
                f"{returncode}: {detail}"
            )
        ]
    return [
        (
            f"atomic backend audit found a missing or invalid sequence with "
            f"exit {returncode}: {detail}"
        )
    ]


def kernel_suppression_errors(text: str) -> list[str]:
    """Require exactly the reviewed generator-owned NOLINT directive sites."""
    found: list[tuple[int, str]] = []
    errors: list[str] = []
    for number, line in enumerate(text.splitlines(), start=1):
        if "NOLINT" not in line:
            continue
        match = NOLINT_DIRECTIVE.search(line)
        if match is None:
            errors.append(
                f"generated kernel line {number} has a malformed NOLINT directive"
            )
            continue
        found.append((number, match.group("directive").strip()))
    expected = set(GENERATOR_NOLINT_SITES)
    actual = set(found)
    missing = sorted(expected - actual)
    unreviewed = sorted(actual - expected)
    if missing:
        errors.append(
            "generated kernel is missing reviewed NOLINT site(s): "
            + ", ".join(f"line {line}" for line, _ in missing)
        )
    if unreviewed:
        errors.append(
            "generated kernel has unreviewed NOLINT directive(s): "
            + ", ".join(f"line {line}: {text}" for line, text in unreviewed)
        )
    if not missing and not unreviewed and len(found) != len(GENERATOR_NOLINT_SITES):
        errors.append("generated kernel repeats a reviewed NOLINT directive")
    return errors


def strip_kernel_suppressions(text: str) -> str:
    """Remove every ``NOLINT`` comment from generated kernel text."""
    return NOLINT_COMMENT.sub("", text)


def parse_diagnostics(text: str) -> list[Diagnostic]:
    """Parse clang-tidy error and warning lines, rejecting unknown shapes."""
    diagnostics: list[Diagnostic] = []
    for line in text.splitlines():
        if ": error:" not in line and ": warning:" not in line:
            continue
        match = DIAGNOSTIC_LINE.match(line)
        if match is None:
            msg = f"unrecognized clang-tidy diagnostic: {line}"
            raise ValueError(msg)
        checks = [
            check.strip()
            for check in match.group("checks").split(",")
            if check.strip() and not check.strip().startswith("-")
        ]
        if not checks:
            msg = f"clang-tidy diagnostic names no check: {line}"
            raise ValueError(msg)
        diagnostics.extend(
            Diagnostic(
                path=match.group("path"),
                line=int(match.group("line")),
                check=check,
            )
            for check in checks
        )
    return diagnostics


def _kernel_diagnostic_set(diagnostics: Sequence[Diagnostic]) -> set[tuple[int, str]]:
    """Return the reviewed (line, check) pairs for the generated header."""
    return {
        (diagnostic.line, diagnostic.check)
        for diagnostic in diagnostics
        if diagnostic.path.endswith("mpmc/detail/kernel.inc")
    }


def kernel_audit_failures(
    real: CommandResult,
    stripped: CommandResult,
    expected_diagnostics: Sequence[tuple[int, str]],
    *,
    strict_paths: bool,
    require_clean_exit: bool,
) -> list[str]:
    """Compare the real and unsuppressed clang-tidy results with the review."""
    failures: list[str] = []
    try:
        real_diagnostics = parse_diagnostics(real.stdout + real.stderr)
        stripped_diagnostics = parse_diagnostics(stripped.stdout + stripped.stderr)
    except ValueError as error:
        return [str(error)]
    if require_clean_exit and real.returncode != 0:
        failures.append(
            f"clang-tidy on the real include tree failed with exit {real.returncode}"
        )
    real_set = _kernel_diagnostic_set(real_diagnostics)
    if real_set:
        failures.append(
            "clang-tidy on the real include tree still reports "
            f"{len(real_set)} kernel diagnostic(s)"
        )
    if strict_paths and len(real_diagnostics) != len(real_set):
        failures.append(
            "clang-tidy on the real include tree reports diagnostics outside "
            + KERNEL_INC
        )
    stripped_set = _kernel_diagnostic_set(stripped_diagnostics)
    expected = set(expected_diagnostics)
    missing = sorted(expected - stripped_set)
    unexpected = sorted(stripped_set - expected)
    if stripped.returncode == 0:
        failures.append(
            "clang-tidy on the unsuppressed include tree unexpectedly succeeded"
        )
    if missing:
        failures.append(
            "unsuppressed kernel is missing reviewed diagnostics: "
            + ", ".join(f"{line}:{check}" for line, check in missing)
        )
    if unexpected:
        failures.append(
            "unsuppressed kernel has unreviewed diagnostics: "
            + ", ".join(f"{line}:{check}" for line, check in unexpected)
        )
    if strict_paths and len(stripped_diagnostics) != len(stripped_set):
        failures.append("unsuppressed kernel reports diagnostics outside " + KERNEL_INC)
    return failures


def _tidy_command(
    clang_tidy: str,
    source: str,
    include: Path,
    root: Path,
    cflags: Sequence[str],
) -> list[str]:
    """Build one reviewed clang-tidy invocation for a translation unit."""
    return [
        clang_tidy,
        f"--config-file={root / '.clang-tidy'}",
        "--header-filter=.*",
        source,
        "--",
        *cflags,
        f"-I{include}",
        f"-I{root / 'bindings/c/src'}",
    ]


def _run_kernel_tidy(
    clang_tidy: str,
    source: str,
    root: Path,
    include: Path,
    cflags: Sequence[str],
) -> CommandResult:
    """Run clang-tidy once against one include tree."""
    return _run(_tidy_command(clang_tidy, source, include, root, cflags), cwd=root)


def run_kernel_diagnostics(clang_tidy: str, root_text: str, cflags: str) -> int:
    """Audit that only the reviewed generated lines need suppressions."""
    root = Path(root_text).resolve()
    try:
        kernel_text = (root / KERNEL_INCLUDE / "mpmc/detail/kernel.inc").read_text(
            encoding="utf-8"
        )
    except (OSError, UnicodeDecodeError) as error:
        print(  # noqa: T201 - CLI output
            f"ci-guards: cannot read {KERNEL_INC}: {error}", file=sys.stderr
        )
        return 1
    suppression_errors = kernel_suppression_errors(kernel_text)
    if suppression_errors:
        print("\n".join(suppression_errors), file=sys.stderr)  # noqa: T201 - CLI output
        return 1
    extra_flags = shlex.split(cflags)
    if platform.machine() in X86_64_MACHINES:
        extra_flags.append("-mcx16")
    c_flags = [*extra_flags, "-std=c11"]
    cxx_flags = [*extra_flags, "-std=c++20"]
    with tempfile.TemporaryDirectory(prefix="mpmc-kernel-diagnostics-") as temp:
        work = Path(temp)
        consumer = work / "consumer.cpp"
        consumer.write_text(
            "#include <cstdint>\n"
            "#include <mpmc.h>\n"
            "auto main() -> int {\n"
            "  mpmc_queue *queue = mpmc_create(4);\n"
            "  if (queue == nullptr) {\n"
            "    return 0;\n"
            "  }\n"
            "  (void)mpmc_push(queue, 1);\n"
            "  std::uint64_t value = 0;\n"
            "  (void)mpmc_pop(queue, &value);\n"
            "  mpmc_destroy(queue);\n"
            "  return 0;\n"
            "}\n",
            encoding="utf-8",
        )
        real_c = _run_kernel_tidy(
            clang_tidy, KERNEL_SOURCE, root, root / KERNEL_INCLUDE, c_flags
        )
        real_cxx = _run_kernel_tidy(
            clang_tidy, str(consumer), root, root / KERNEL_INCLUDE, cxx_flags
        )
        include = work / "include"
        shutil.copytree(root / KERNEL_INCLUDE, include)
        kernel = include / "mpmc/detail/kernel.inc"
        kernel.write_text(
            strip_kernel_suppressions(kernel_text),
            encoding="utf-8",
        )
        stripped_c = _run_kernel_tidy(clang_tidy, KERNEL_SOURCE, root, include, c_flags)
        stripped_cxx = _run_kernel_tidy(
            clang_tidy, str(consumer), root, include, cxx_flags
        )
    failures = kernel_audit_failures(
        real_c,
        stripped_c,
        KERNEL_EXPECTED_DIAGNOSTICS_C,
        strict_paths=True,
        require_clean_exit=True,
    )
    failures.extend(
        kernel_audit_failures(
            real_cxx,
            stripped_cxx,
            KERNEL_EXPECTED_DIAGNOSTICS_CXX,
            strict_paths=True,
            require_clean_exit=True,
        )
    )
    if failures:
        print("\n".join(failures), file=sys.stderr)  # noqa: T201 - CLI output
        return 1
    print(  # noqa: T201 - CLI output
        "ci-guards: generated kernel needs exactly the reviewed C11 and C++ "
        "site-specific suppressions"
    )
    return 0


def run_generated() -> int:
    """Check the exact generator-owned file set is tracked and unchanged."""
    failures = generated_failures(_git)
    if failures:
        print("\n".join(failures), file=sys.stderr)  # noqa: T201 - CLI output
        return 1
    print("ci-guards: generated kernel and traces are tracked and clean")  # noqa: T201 - CLI output
    return 0


def run_atomics(cc: str, root: str, cflags: str) -> int:
    """Run the atomic audit and treat its skip status as a failure."""
    result = _run(["bash", str(ATOMICS_SCRIPT), cc, root, cflags])
    failures = atomics_failures(result.returncode, result.stderr)
    if failures:
        print("\n".join(failures), file=sys.stderr)  # noqa: T201 - CLI output
        return 1
    sys.stdout.write(result.stdout)
    print("ci-guards: atomic backend audit passed")  # noqa: T201 - CLI output
    return 0


def _fake_git(
    results: Sequence[CommandResult],
) -> Callable[[Sequence[str]], CommandResult]:
    """Return a Git runner that yields ``results`` in order."""
    pending = iter(results)

    def run_git(_arguments: Sequence[str]) -> CommandResult:
        """Return the next canned Git result."""
        return next(pending)

    return run_git


def _tracked_list(names: Sequence[str]) -> CommandResult:
    """Return a successful NUL-separated ``git ls-files`` result."""
    return CommandResult(0, "".join(f"{name}\0" for name in names), "")


_SELFTEST_DIAGNOSTIC_LINE = 20


def _diagnostic_output(
    diagnostics: Sequence[tuple[int, str]],
) -> str:
    """Return synthetic clang-tidy output for the given kernel diagnostics."""
    prefix = "include/mpmc/detail/kernel.inc"
    return "\n".join(
        f"{prefix}:{line}:1: error: generated diagnostic [{check},-warnings-as-errors]"
        for line, check in diagnostics
    )


def _grouped_diagnostic_output(line: int, checks: Sequence[str]) -> str:
    """Return one grouped clang-tidy diagnostic naming every check."""
    names = ", ".join([*checks, "-warnings-as-errors"])
    return (
        f"include/mpmc/detail/kernel.inc:{line}:1: error: "
        f"generated diagnostic [{names}]"
    )


def _selftest_strip_and_parse(failures: list[str]) -> None:
    """Exercise kernel suppression stripping and diagnostic parsing."""
    source = (
        "int a; // NOLINT(alpha)\n"
        "int b;\n"
        "// NOLINTNEXTLINE(beta)\n"
        "int c;\n"
        "// NOLINTBEGIN(gamma, delta)\n"
        "int d;\n"
        "// NOLINTEND(gamma, delta)\n"
        "int e; // NOLINT\n"
        "// NOLINTNEXTLINE\n"
        "int f;\n"
    )
    stripped = strip_kernel_suppressions(source)
    if stripped != "int a;\nint b;\n\nint c;\n\nint d;\n\nint e;\n\nint f;\n":
        failures.append(f"kernel suppression stripping produced {stripped!r}")
    try:
        parsed = parse_diagnostics(
            _diagnostic_output([(_SELFTEST_DIAGNOSTIC_LINE, "alpha")])
        )
    except ValueError as error:
        failures.append(f"diagnostic parsing rejected valid output: {error}")
    else:
        if parsed[0].line != _SELFTEST_DIAGNOSTIC_LINE or parsed[0].check != "alpha":
            failures.append(f"diagnostic parsing returned {parsed[0]!r}")
    try:
        parse_diagnostics("kernel.inc:19:1: error: malformed")
    except ValueError:
        pass
    else:
        failures.append("malformed diagnostic output did not fail closed")
    grouped = parse_diagnostics(
        _grouped_diagnostic_output(
            _SELFTEST_DIAGNOSTIC_LINE, ("alpha", "beta", "gamma")
        )
    )
    grouped_checks = {diagnostic.check for diagnostic in grouped}
    if grouped_checks != {"alpha", "beta", "gamma"}:
        failures.append(f"grouped diagnostic parsing returned {sorted(grouped_checks)}")


def _selftest_kernel_sites(failures: list[str]) -> None:
    """Exercise the exact four-site generator suppression allowlist."""

    def site_text(sites: Sequence[tuple[int, str]]) -> str:
        lines = ["int reviewed;" for _ in range(max(line for line, _ in sites))]
        for line, text in sites:
            lines[line - 1] = text
        return "\n".join(lines) + "\n"

    entry_line = GENERATOR_NOLINT_SITES[0][0]
    member_line = GENERATOR_NOLINT_SITES[2][0]
    if kernel_suppression_errors(site_text(GENERATOR_NOLINT_SITES)):
        failures.append("the reviewed four-site NOLINT allowlist was rejected")
    widened = list(GENERATOR_NOLINT_SITES)
    line, text = widened[0]
    widened[0] = (
        line,
        text.replace(
            "modernize-use-trailing-return-type)",
            "modernize-use-trailing-return-type, performance-no-int-to-ptr)",
        ),
    )
    errors = kernel_suppression_errors(site_text(widened))
    if not any("unreviewed NOLINT directive" in error for error in errors):
        failures.append(f"a widened NOLINT directive was accepted: {errors}")
    bare = list(GENERATOR_NOLINT_SITES)
    bare[0] = (line, "// NOLINT")
    errors = kernel_suppression_errors(site_text(bare))
    if not any("unreviewed NOLINT directive" in error for error in errors):
        failures.append(f"a bare NOLINT directive was accepted: {errors}")
    missing = [site for site in GENERATOR_NOLINT_SITES if site[0] != member_line]
    errors = kernel_suppression_errors(site_text(missing))
    if not any("missing reviewed NOLINT site" in error for error in errors):
        failures.append(f"a missing NOLINT site was accepted: {errors}")
    moved = [
        (line + 1 if line == entry_line else line, text)
        for line, text in GENERATOR_NOLINT_SITES
    ]
    errors = kernel_suppression_errors(site_text(moved))
    if not any("missing reviewed NOLINT site" in error for error in errors):
        failures.append(f"a moved NOLINT site was accepted: {errors}")


def _selftest_kernel_audit(failures: list[str]) -> None:
    """Exercise the exact reviewed C11 and C++ kernel diagnostic audit."""
    clean_real = CommandResult(0, "", "")
    exact_c = CommandResult(1, _diagnostic_output(KERNEL_EXPECTED_DIAGNOSTICS_C), "")
    if kernel_audit_failures(
        clean_real,
        exact_c,
        KERNEL_EXPECTED_DIAGNOSTICS_C,
        strict_paths=True,
        require_clean_exit=True,
    ):
        failures.append("reviewed C11 kernel diagnostics were rejected")
    exact_cxx = CommandResult(
        1, _diagnostic_output(KERNEL_EXPECTED_DIAGNOSTICS_CXX), ""
    )
    if kernel_audit_failures(
        clean_real,
        exact_cxx,
        KERNEL_EXPECTED_DIAGNOSTICS_CXX,
        strict_paths=True,
        require_clean_exit=True,
    ):
        failures.append("reviewed C++ kernel diagnostics were rejected")
    dirty_real = CommandResult(
        1, _diagnostic_output([(_SELFTEST_DIAGNOSTIC_LINE, "alpha")]), ""
    )
    if not kernel_audit_failures(
        dirty_real,
        exact_c,
        KERNEL_EXPECTED_DIAGNOSTICS_C,
        strict_paths=True,
        require_clean_exit=True,
    ):
        failures.append("a real-tree diagnostic was accepted")
    missing = KERNEL_EXPECTED_DIAGNOSTICS_C[:-1]
    if not kernel_audit_failures(
        clean_real,
        CommandResult(1, _diagnostic_output(missing), ""),
        KERNEL_EXPECTED_DIAGNOSTICS_C,
        strict_paths=True,
        require_clean_exit=True,
    ):
        failures.append("a missing reviewed diagnostic was accepted")
    extra = (*KERNEL_EXPECTED_DIAGNOSTICS_C, (99, "alpha"))
    if not kernel_audit_failures(
        clean_real,
        CommandResult(1, _diagnostic_output(extra), ""),
        KERNEL_EXPECTED_DIAGNOSTICS_C,
        strict_paths=True,
        require_clean_exit=True,
    ):
        failures.append("an unreviewed kernel diagnostic was accepted")
    if not kernel_audit_failures(
        clean_real,
        CommandResult(0, "", ""),
        KERNEL_EXPECTED_DIAGNOSTICS_C,
        strict_paths=True,
        require_clean_exit=True,
    ):
        failures.append("a clean unsuppressed kernel was accepted")
    outside = CommandResult(
        1,
        "bindings/c/src/mpmc_shm.c:1:1: error: outside [alpha,-warnings-as-errors]",
        "",
    )
    if not kernel_audit_failures(
        outside,
        CommandResult(1, _diagnostic_output(KERNEL_EXPECTED_DIAGNOSTICS_C), ""),
        KERNEL_EXPECTED_DIAGNOSTICS_C,
        strict_paths=True,
        require_clean_exit=False,
    ):
        failures.append("a non-kernel diagnostic in the strict C11 audit was accepted")
    outside_cxx = CommandResult(
        0,
        "consumer.cpp:1:1: error: outside [alpha,-warnings-as-errors]",
        "",
    )
    if not kernel_audit_failures(
        outside_cxx,
        exact_cxx,
        KERNEL_EXPECTED_DIAGNOSTICS_CXX,
        strict_paths=True,
        require_clean_exit=True,
    ):
        failures.append("a non-kernel diagnostic in the strict C++ audit was accepted")
    if not kernel_audit_failures(
        CommandResult(1, "", ""),
        exact_cxx,
        KERNEL_EXPECTED_DIAGNOSTICS_CXX,
        strict_paths=True,
        require_clean_exit=True,
    ):
        failures.append("a nonzero real C++ audit exit was accepted")


def _selftest_kernel(failures: list[str]) -> None:
    """Exercise suppression stripping, allowlisting, parsing, and the audit."""
    _selftest_strip_and_parse(failures)
    _selftest_kernel_sites(failures)
    _selftest_kernel_audit(failures)


def _selftest_failures() -> list[str]:
    """Return every failure of the guard policy self-test."""
    failures: list[str] = []
    clean = _fake_git(
        [
            _tracked_list(GENERATED_FILES),
            CommandResult(0, "", ""),
        ]
    )
    if generated_failures(clean):
        failures.append("clean generated-file fixture reported a failure")
    cases = {
        "git ls-files failure": (
            [
                CommandResult(1, "", "boom"),
                CommandResult(0, "", ""),
            ],
            "git ls-files failed",
        ),
        "empty tracked list": (
            [
                CommandResult(0, "", ""),
                CommandResult(0, "", ""),
            ],
            "generated file set is missing",
        ),
        "missing generated trace": (
            [
                _tracked_list(GENERATED_FILES[:-1]),
                CommandResult(0, "", ""),
            ],
            "generated file set is missing",
        ),
        "unexpected generated file": (
            [
                _tracked_list(
                    [*GENERATED_FILES, "bindings/c/tests/kernel_trace_extra.txt"]
                ),
                CommandResult(0, "", ""),
            ],
            "unexpected entries",
        ),
        "git status failure": (
            [
                _tracked_list(GENERATED_FILES),
                CommandResult(1, "", "status boom"),
            ],
            "git status failed",
        ),
        "dirty generated file": (
            [
                _tracked_list(GENERATED_FILES),
                CommandResult(0, " M kernel.inc\n", ""),
            ],
            "not clean",
        ),
    }
    for label, (results, needle) in cases.items():
        gaps = generated_failures(_fake_git(results))
        if not gaps:
            failures.append(f"{label} was accepted")
        elif not any(needle in gap for gap in gaps):
            failures.append(f"{label} was not distinguished: {gaps}")
    if atomics_failures(0, ""):
        failures.append("successful atomic audit was rejected")
    sequence_gaps = atomics_failures(1, "audit: x86-64 cmpxchg16b sequence is missing")
    if not sequence_gaps or "missing or invalid sequence" not in sequence_gaps[0]:
        failures.append(f"failed atomic audit was not classified: {sequence_gaps}")
    probe_gaps = atomics_failures(
        1, "audit: x86-64 cmpxchg16b search failed with exit 2"
    )
    if not probe_gaps or "probe/search failed" not in probe_gaps[0]:
        failures.append(f"atomic probe failure was not distinguished: {probe_gaps}")
    if not atomics_failures(ATOMICS_SKIP, "no disassembler"):
        failures.append("required-runner atomic skip was accepted")
    _selftest_kernel(failures)
    return failures


def selftest() -> int:
    """Run the offline guard-policy self-test."""
    failures = _selftest_failures()
    if failures:
        for failure in failures:
            print(f"selftest: {failure}", file=sys.stderr)  # noqa: T201 - CLI output
        return 1
    print(  # noqa: T201 - CLI output
        "ci-guards selftest: ok (exact generated set, separate Git status, "
        "dirty/missing/extra fixtures, atomic sequence and probe/search "
        "failures distinguished, required-runner skip, every NOLINT form "
        "stripped, exact four-site generator allowlist including bare, widened, "
        "missing, and moved directives, exact generated diagnostics)"
    )
    return 0


def main(argv: list[str] | None = None) -> int:
    """Run one guard mode, or the offline self-test."""
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    subparsers = parser.add_subparsers(dest="mode")
    subparsers.add_parser("generated", help="check generated files are clean")
    atomics = subparsers.add_parser("atomics", help="run the atomic audit strictly")
    atomics.add_argument("--cc", required=True, help="C compiler command")
    atomics.add_argument("--root", required=True, help="source root")
    atomics.add_argument("--cflags", default="", help="extra compiler flags")
    diagnostics = subparsers.add_parser(
        "kernel-diagnostics",
        help="audit the generated kernel's site-specific suppressions",
    )
    diagnostics.add_argument(
        "--clang-tidy",
        default="clang-tidy",
        help="clang-tidy executable (default: clang-tidy)",
    )
    diagnostics.add_argument("--root", required=True, help="source root")
    diagnostics.add_argument("--cflags", default="", help="extra compiler flags")
    parser.add_argument(
        "--selftest",
        action="store_true",
        help="run the offline guard-policy self-test",
    )
    args = parser.parse_args(argv)
    if args.selftest:
        return selftest()
    if args.mode == "generated":
        return run_generated()
    if args.mode == "atomics":
        return run_atomics(args.cc, args.root, args.cflags)
    if args.mode == "kernel-diagnostics":
        return run_kernel_diagnostics(args.clang_tidy, args.root, args.cflags)
    parser.error("choose generated, atomics, or kernel-diagnostics, or --selftest")
    return 1


if __name__ == "__main__":
    raise SystemExit(main())
