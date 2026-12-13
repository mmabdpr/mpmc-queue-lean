<!--
SPDX-FileCopyrightText: 2026 Mohammad Mahdi Abdollahpour
SPDX-License-Identifier: CPAL-1.0
-->

# Coverage baseline

This page records the measured unit line and branch coverage for every
first-party language and the exact commands that reproduce it.

## Commands

Install the pinned Python coverage environment once per checkout:

```sh
tools/coverage.sh install
```

Run one measured language:

```sh
tools/coverage.sh c
tools/coverage.sh cpp
tools/coverage.sh rust
tools/coverage.sh csharp
tools/coverage.sh python
```

Run the merge gate for the languages with a 100% target:

```sh
tools/coverage.sh gate
```

The gate measures C and C++ from the complete selected first-party report and
exits non-zero when either total is below 100.0% lines or branches, when a
declared gap range has a missed item, or when `tools/coverage/suppressions.txt`
exists. Both lanes print the declared `file:line:kind` diagnostics, while the
report threshold covers any miss outside a declared range.

The `CI` job `Coverage (C and C++)` runs on `macos-15` arm64 — the platform the
100% C baseline was measured on — installs the pinned LLVM 23.1.7 release, and
runs the selftest below with its own `COVERAGE_OUT` and then the gate.
`tools/quality.sh` runs the same selftest and gate locally, then the separate
Rust branch lane (`tools/coverage/rust_branch.sh`). The `Rust branch coverage`
job runs the same Rust lane. The hosted `Quality` source jobs set
`QUALITY_COVERAGE_DELEGATED=1`: they still run the suppression policy and
shell dispositions, but the 100% measurement runs in those dedicated jobs.

Run every measured language and print the Lean policy and the shell
per-script dispositions:

```sh
tools/coverage.sh all
```

Print and verify the shell dispositions alone:

```sh
tools/coverage.sh shell
```

Verify the toolchain-independent suppression policy alone:

```sh
tools/coverage.sh policy
```

Prove that the gate rejects uncovered lines and branches:

```sh
tools/coverage.sh selftest
```

The selftest drives the real `run_c` and `run_cpp` lanes against an
uncovered-line fixture, an uncovered-branch fixture, and a fully covered
control. The negative fixtures must fail with a `file:line:kind` diagnostic
(`:line` or `:branch`) and with the aggregate `line coverage` or
`branch coverage` threshold message. Removing a threshold or a missed-item
gate therefore fails the selftest instead of leaving a fixture-only test
green.

The suppression case drives `run_gate` itself with a temporary root, so a
removed or reordered fail-closed check in the gate also fails the selftest.
The selftest also drives the complete-report threshold for both C and C++ with
a declared gap set that excludes the missed line, so a lowered total fails
even when no range names it.

The `COVERAGE_SELFTEST_*` overrides are read only by the selftest command, so a
leaked variable cannot make `gate` measure the fixtures. CI runs the selftest
with `COVERAGE_OUT` set to a separate directory, so a failed production run
never displays or uploads a fixture report as the product report.

The selftest then runs the policy selftest `python3
tools/coverage_summary.py --policy-selftest` and the missed-item gate selftest
`python3 tools/coverage_missed_gate.py --selftest`.

Reports are written under `.coverage/<language>/` as `summary.txt` and
`summary.json`. Set `COVERAGE_OUT` to move the artifact directory, and
`QUALITY_TOOLS_DIR` to reuse another pinned tool directory.

### Installing the pinned LLVM release

The gate measures with the release pinned by `COVERAGE_LLVM_VERSION` in
`tools/quality/toolchains.env`; any other release, including a different patch
of the same major, is refused because it measures a different branch
denominator. Install it before running `tools/coverage.sh gate` or
`tools/quality.sh`:

```sh
# macOS on Apple arm64 (the baseline platform)
brew install llvm@23
export LLVM_BIN="$(brew --prefix llvm@23)/bin"
```

```sh
# Linux; source tools/quality/toolchains.env first for the checksum.
curl -fsSL --retry 5 -o /tmp/LLVM-23.1.7-Linux-X64.tar.zst \
  "https://github.com/llvm/llvm-project/releases/download/llvmorg-23.1.7/LLVM-23.1.7-Linux-X64.tar.zst"
sha256sum --check <<<"$COVERAGE_LLVM_LINUX_X64_SHA256  /tmp/LLVM-23.1.7-Linux-X64.tar.zst"
sudo mkdir -p /opt/LLVM-23.1.7-Linux-X64
zstd -dc /tmp/LLVM-23.1.7-Linux-X64.tar.zst |
  sudo tar -xf - -C /opt/LLVM-23.1.7-Linux-X64 --strip-components=1
export LLVM_BIN=/opt/LLVM-23.1.7-Linux-X64/bin
```

Source `tools/quality/toolchains.env` first to read
`COVERAGE_LLVM_LINUX_X64_SHA256`. LLVM publishes no macOS archive for this
release, so the hosted job uses the Homebrew formula
(`COVERAGE_LLVM_MACOS_FORMULA`); Homebrew verifies the bottle checksum and the
job verifies the installed version. Installing the pinned release is the
default local prerequisite for `tools/quality.sh`: without it the full local
run fails closed with a named diagnostic that coverage did not run rather than
passing with the gate skipped. `COVERAGE_ALLOW_SKIP=1` is the explicit
override for a host that cannot install LLVM 23; it keeps a loud, named skip
in the final summary, and the hosted `Coverage (C and C++)` job still enforces
the gate.

`LLVM_BIN` selects a directory containing matching `clang`, `clang++`,
`llvm-cov`, and `llvm-profdata`. `COVERAGE_CC`, `COVERAGE_CXX`, and `PYTHON`
override the compiler and interpreter. The runner requires all four binaries
to report the exact `COVERAGE_LLVM_VERSION` release from
`tools/quality/toolchains.env` before measuring anything. A different release
is refused because it measures a different branch denominator.

## No-suppression policy and generated code

R-0020 makes coverage suppressions prohibited. A line or branch that no test
can reach is dead code: it is deleted, or the code is refactored for
testability (a seam, an injected failure, a split function, or a build-time
platform boundary) and covered by a real test. Suppression records, baselines,
thresholds, and lane-ignore entries are not permitted.

The C lane fails closed when `tools/coverage/suppressions.txt` exists, even if
the file is empty or stale:

```text
coverage: c: tools/coverage/suppressions.txt must not exist; C coverage suppressions are prohibited; delete the file and cover every line and branch
```

The file is deleted, so there is no mechanism to apply, review, or extend.

### C disposition table

The C set previously carried 83 exact records (49 line, 34 branch). Each one is
removed below; no record was preserved. A refactor preserves observable
behavior, error codes, and the public API.

| Former records in `tools/coverage/suppressions.txt`     | Count | Disposition and covering test or mechanism                                                                                                                                                                                                                                               |
| ------------------------------------------------------- | ----- | ---------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| `bindings/c/src/mpmc_shm.c:478-480`                     | 3     | Refactor: coverage builds (`MPMC_COVERAGE_PROFILE`) flush the LLVM profile before the crash hook `_exit`; `test_creator_crash_points` and `test_crash_after_requeue` execute the hook.                                                                                                   |
| `bindings/c/src/mpmc_shm.c:488`                         | 1     | Build-time boundary: fallocate-failure injection exists only under `MPMC_SHM_TESTING`; `test_allocation_rollback` and `test_create_attempt_edges` exercise both failure seams.                                                                                                           |
| `bindings/c/src/mpmc_shm.c:797`                         | 1     | Deleted the redundant `#ifdef ENOTSUP` directive around `case ENOTSUP:`; `test_status_from_errno` covers the errno mapping.                                                                                                                                                              |
| `bindings/c/src/mpmc_shm.c:846-905`                     | 34    | Deleted dead checked arithmetic and extent guards on already validated geometry (slot stride, data and queue offsets, total, `INT64_MAX`, extent consistency); `test_layout_edge_cases`, `test_layout_golden`, and `test_validate_config_edges` cover the surviving formulas and bounds. |
| `bindings/c/src/mpmc_shm.c:1588-1590`                   | 3     | Deleted the unreachable wider-than-32-bit uid guard: `uid_t` is 32 bits on every supported target; create and crash tests cover the path.                                                                                                                                                |
| `bindings/c/src/mpmc_shm.c:1716`                        | 1     | Build-time boundary: the `SIZE_MAX < UINT64_MAX` check exists only on 32-bit builds, so the 64-bit branch is absent from the measured build (`#if` moved to compile time).                                                                                                               |
| `bindings/c/src/mpmc_shm.c:1807`                        | 1     | Deleted the redundant `header_bytes > st_size` term; `prefix_valid` and `test_create_attempt_edges` cover header validation.                                                                                                                                                             |
| `bindings/c/src/mpmc_shm.c:2101-2104`                   | 3     | Deleted the impossible free-queue seed push failure check; `test_layout_golden` and creation tests seed the queue.                                                                                                                                                                       |
| `bindings/c/src/mpmc_shm.c:2428-2431`, `2506-2509`      | 8     | Deleted redundant `version` and `prefix_bytes` guards after `prefix_valid` succeeds; attach and reclaim tests cover the surviving checks.                                                                                                                                                |
| `bindings/c/src/mpmc_shm.c:2544-2546`                   | 3     | Deleted redundant anchor, live, and generation `memcmp` terms already checked by `header_prefix_matches`; attach tests cover identity checks.                                                                                                                                            |
| `bindings/c/src/mpmc_shm.c:2553-2555`                   | 3     | Deleted the redundant `size < layout->total_bytes` guard; `test_create_attempt_edges` covers mapping bounds.                                                                                                                                                                             |
| `bindings/c/src/mpmc_shm.c:3470`                        | 1     | Deleted the unreachable `kernel_status != MPMC_KERNEL_OK` term; producer tests cover the success path.                                                                                                                                                                                   |
| `bindings/c/src/mpmc_shm.c:3575`                        | 1     | Refactor: a testing-only retired re-probe hook injects the second-pop edge; `test_retired_reprobe_sees_published_descriptor` covers it.                                                                                                                                                  |
| `bindings/c/src/mpmc_shm.c:3582-3584`                   | 3     | Deleted the unreachable non-OK status arm; receive and release tests cover every reachable return.                                                                                                                                                                                       |
| `bindings/c/include/mpmc/detail/impl.h:254,264,402-453` | 16    | Refactor: `NOLINTNEXTLINE` comment lines became trailing `NOLINT` directives on the code line, and one blank region line was removed; `test_layout` and `test_basic` cover the code lines.                                                                                               |
| `bindings/c/include/mpmc/detail/atomics.h:250`          | 1     | Refactor: the conditional operator became a C/C++ build-time branch with no branch at run time; `test_atomic_backend_class` covers the probe.                                                                                                                                            |

### Declared C gap set

`tools/coverage/c-gaps.txt` declares the exact in-scope ranges and supplies
the named `file:line:kind` diagnostics. The C lane enforces 100.0% lines and
branches on the complete selected report with `coverage_summary.py`, then runs
`tools/coverage_missed_gate.py` over every report in `.coverage/c/lcov`. A
miss outside a declared range still fails the report threshold; a miss inside
one fails both the threshold and the named diagnostic. There is no suppression
input to re-key or delete. Each record is `path:start-end:reason`; ranges are
exact and must not overlap.

The current gap set declares the complete extent of all six measured
first-party C files: `mpmc.h`, `detail/atomics.h`, `detail/impl.h`, `shm.h`,
`src/mpmc.c`, and `src/mpmc_shm.c`. Any new miss anywhere in those files fails
the lane, so the generated `kernel.inc` is the only measured-path exclusion.

### Declared C++ gap set

`tools/coverage/cpp-gaps.txt` declares the complete extent of every measured
first-party C++ header in the same `path:start-end:reason` format.
`tools/coverage.sh cpp` enforces 100.0% lines and branches on the complete
selected report with `coverage_summary.py`, then runs
`tools/coverage_missed_gate.py` with the `bindings/cpp/include/` path prefix
and the `cpp-gaps` label over every report in `.coverage/cpp/lcov`. A miss
inside a declared range fails both checks and names its exact
`file:line:kind`; a miss outside every range still fails the 100% report
threshold. There is no suppression input and no exclusion.

The current gap set declares the complete extent of both measured first-party
C++ files: `mpmc/shm.hpp` and `mpmc/shm_fluent.hpp`. A new header under
`bindings/cpp/include` remains measured by the 100% report threshold, so it
cannot lower the lane total without failing.

### Generated code

`tools/coverage/generated.txt` holds one exact generated path per line:

```text
path:reason
```

The same exact-path, no-glob, existing-file, and non-empty-reason rules apply,
and an unused path fails the run. Add a path only after proving a generator
reproduces it byte for byte and the checked-in copy is not hand-edited; the
reason must name the generator and why its output cannot carry a hand-written
test. There is no broad generated-file glob.

`bindings/c/include/mpmc/detail/kernel.inc` is the only current entry.
`lake exe mpmc-codegen` emits it from `Mpmc/Kernel.lean`, CI regenerates and
diffs it, and its `default: __builtin_trap();` tails are unreachable from the
generated state machine.

## Baseline

Measured on 2026-12-12 on an Apple arm64 macOS host with the pinned tools
listed below. The `Coverage (C and C++)` job runs on `macos-15` arm64 with the
same LLVM 23.1.7 release, because first-party feature probes compile out
different branch outcomes on x86 and arm64. Unit rows are the preferred
baseline. Process rows report cross-process tests separately; the Rust unit
row excludes `cross_process` tests, while the C and C# process rows are
isolated test selections.

| Area         | Scope                                  | Command                    | Lines                | Branches            |
| ------------ | -------------------------------------- | -------------------------- | -------------------- | ------------------- |
| C unit (raw) | `bindings/c/include`, `bindings/c/src` | `tools/coverage.sh c`      | 100.00% (2802/2802)  | 100.00% (1334/1334) |
| C process    | `shm_process` only                     | `tools/coverage.sh c`      | 49.18% (1264/2570)   | 28.32% (350/1236)   |
| C++ unit     | `bindings/cpp/include`                 | `tools/coverage.sh cpp`    | 100.00% (1515/1515)  | 100.00% (518/518)   |
| Rust unit    | `bindings/rust/src`                    | `tools/coverage.sh rust`   | 100.00% (1594/1594)  | not emitted         |
| Rust process | `cross_process` tests only             | `tools/coverage.sh rust`   | 11.86% (189/1594)    | not emitted         |
| C# unit      | `bindings/csharp/Mpmc.Lean`            | `tools/coverage.sh csharp` | 77.82% (1133/1456)   | 64.47% (381/591)    |
| C# process   | `ProcessTests` only                    | `tools/coverage.sh csharp` | 16.35% (238/1456)    | 12.18% (72/591)     |
| Python       | `tools/*.py`                           | `tools/coverage.sh python` | 82.49% (11491/13930) | 86.48% (2987/3454)  |
| Lean         | `Mpmc/**`, `verification/**`           | `tools/coverage.sh lean`   | not measured         | not measured        |
| Shell        | 19 tracked `tools/**/*.sh` scripts     | `tools/coverage.sh shell`  | per-script policy    | per-script policy   |

The C rows were remeasured on 2026-12-12 after the suppressions were
eliminated. The Rust rows were remeasured after the in-crate unit tests landed;
the Python row after the release-helper fixtures landed. The remaining rows are
the preceding full-run snapshot and move on the next `tools/coverage.sh all`.

The C unit row is raw coverage: its denominator is every executable line and
branch in the six first-party files, with no suppression applied. There is no
second in-scope denominator. `kernel.inc` is the only generated C path and is
excluded by `tools/coverage/generated.txt`; no hand-written C file is skipped
or ignored. The per-file table below reports the same measured totals.

The C process test contributes no line or branch that the unit suite does not
already execute, so the complete union remains 100.00% even though the
isolated process row is lower. The C# unit run excludes the `ProcessTests`
class; the process row is the isolated cross-process run.

Two C# disposal and timeout races can move the total by two lines or one
branch between runs. The committed percentages come from the recorded single
runs; reruns stay within two lines and one branch of the same total.

The C++ row and per-file table use LLVM 23.1.7. That release reports one
branch region per source location across template instantiations; LLVM 18
reports one region per instantiation, which changes the denominator rather
than exposing a different missed branch. The coverage gate therefore pins
`COVERAGE_LLVM_VERSION=23.1.7` and refuses any other release, including a
different patch of the same major, and does not reuse the 18.1.8 analysis
archive.

### C per-file

| File                                       | Lines                   | Branches                |
| ------------------------------------------ | ----------------------- | ----------------------- |
| `bindings/c/include/mpmc.h`                | 100.00% (30/30)         | 100.00% (14/14)         |
| `bindings/c/include/mpmc/detail/atomics.h` | 100.00% (108/108)       | 100.00% (16/16)         |
| `bindings/c/include/mpmc/detail/impl.h`    | 100.00% (141/141)       | 100.00% (64/64)         |
| `bindings/c/include/mpmc/shm.h`            | 100.00% (5/5)           | none                    |
| `bindings/c/src/mpmc.c`                    | 100.00% (30/30)         | 100.00% (14/14)         |
| `bindings/c/src/mpmc_shm.c`                | 100.00% (2488/2488)     | 100.00% (1226/1226)     |
| **TOTAL**                                  | **100.00% (2802/2802)** | **100.00% (1334/1334)** |

Every first-party C file is measured at its complete extent. There are no
suppression records and no in-scope subset. The generated
`bindings/c/include/mpmc/detail/kernel.inc` is excluded by
`tools/coverage/generated.txt`; every other first-party C file is fully
covered.

### C++ per-file

| File                                       | Lines               | Branches          |
| ------------------------------------------ | ------------------- | ----------------- |
| `bindings/cpp/include/mpmc/shm.hpp`        | 100.00% (245/245)   | 100.00% (58/58)   |
| `bindings/cpp/include/mpmc/shm_fluent.hpp` | 100.00% (1270/1270) | 100.00% (460/460) |

### Rust per-file

| File                       | Lines               | Branches    |
| -------------------------- | ------------------- | ----------- |
| `bindings/rust/src/lib.rs` | 100.00% (87/87)     | not emitted |
| `bindings/rust/src/shm.rs` | 100.00% (1507/1507) | not emitted |

`bindings/rust/src/shm_ffi.rs` contains declarations only and has no
instrumented lines, so it does not appear in the selected report.

Rust line coverage is complete for the crate. This stable line lane still
reports no branch percentage because `-Zcoverage-options=branch` is
nightly-only. Branch coverage is measured by the separate pinned nightly lane
documented in [Rust branch coverage](rust-coverage.md); it reports 100% lines
and branches for `bindings/rust/src` without changing this line baseline.
The Rust examples, benchmarks, and integration tests remain out of scope as
test or sample code; the unit tests that reach the crate live in `src/lib.rs`
and `src/shm.rs`.

### C# per-file

| File                                                       | Lines            | Branches         |
| ---------------------------------------------------------- | ---------------- | ---------------- |
| `bindings/csharp/Mpmc.Lean/Interop/NativeHandles.cs`       | 85.71% (24/28)   | 50.00% (2/4)     |
| `bindings/csharp/Mpmc.Lean/Interop/NativeLibraryLoader.cs` | 37.50% (33/88)   | 36.36% (20/55)   |
| `bindings/csharp/Mpmc.Lean/Interop/NativeMethods.cs`       | 100.00% (33/33)  | none             |
| `bindings/csharp/Mpmc.Lean/MpmcQueue.cs`                   | 93.33% (42/45)   | 91.67% (11/12)   |
| `bindings/csharp/Mpmc.Lean/ShmChannel.cs`                  | 82.29% (316/384) | 60.37% (99/164)  |
| `bindings/csharp/Mpmc.Lean/ShmFluent.cs`                   | 75.56% (306/405) | 71.60% (116/162) |
| `bindings/csharp/Mpmc.Lean/ShmNative.cs`                   | 74.36% (29/39)   | 62.50% (10/16)   |
| `bindings/csharp/Mpmc.Lean/ShmSessions.cs`                 | 80.10% (326/407) | 68.75% (121/176) |
| `bindings/csharp/Mpmc.Lean/ShmTypes.cs`                    | 88.89% (24/27)   | 100.00% (2/2)    |

### Python per-file

| File                               | Lines              | Branches         |
| ---------------------------------- | ------------------ | ---------------- |
| `tools/bench_iox2_summary.py`      | 0.00% (0/65)       | 0.00% (0/20)     |
| `tools/bench_large_compare.py`     | 37.00% (431/1165)  | 14.53% (50/344)  |
| `tools/bench_large_summary.py`     | 0.00% (0/25)       | 0.00% (0/8)      |
| `tools/bench_summary.py`           | 74.14% (195/263)   | 67.31% (70/104)  |
| `tools/check_analyzer_set.py`      | 80.02% (733/916)   | 73.02% (295/404) |
| `tools/check_ci_guards.py`         | 70.75% (254/359)   | 60.94% (78/128)  |
| `tools/check_codeql_alerts.py`     | 84.28% (1094/1298) | 71.77% (267/372) |
| `tools/check_config.py`            | 74.65% (592/793)   | 69.21% (209/302) |
| `tools/check_docs.py`              | 86.15% (398/462)   | 77.42% (144/186) |
| `tools/check_embedded_python.py`   | 77.60% (807/1040)  | 68.66% (287/418) |
| `tools/check_yaml_shell.py`        | 71.43% (265/371)   | 61.40% (70/114)  |
| `tools/clang_tidy.py`              | 0.00% (0/813)      | 0.00% (0/312)    |
| `tools/clean_shm_sidecars.py`      | 0.00% (0/225)      | 0.00% (0/74)     |
| `tools/coverage_summary.py`        | 67.13% (194/289)   | 49.12% (56/114)  |
| `tools/document_reference.py`      | 100.00% (128/128)  | 96.43% (27/28)   |
| `tools/package_rust_cargo.py`      | 0.00% (0/21)       | 0.00% (0/6)      |
| `tools/parse_nats_varz.py`         | 70.83% (51/72)     | 63.64% (14/22)   |
| `tools/release.py`                 | 100.00% (499/499)  | 100.00% (88/88)  |
| `tools/summarize_large_compare.py` | 59.92% (453/756)   | 46.36% (153/330) |

## Exclusions

| Path or pattern                                                                                    | Kind               | Reason                                                                                             |
| -------------------------------------------------------------------------------------------------- | ------------------ | -------------------------------------------------------------------------------------------------- |
| `bindings/c/tests/kernel_trace*.txt`                                                               | Generated input    | Trace vectors emitted by `lake exe mpmc-kernel-trace`; they are test input, not code.              |
| `bindings/c/include/mpmc/detail/kernel.inc`                                                        | Generated code     | Exact path in `tools/coverage/generated.txt`; emitted by `lake exe mpmc-codegen` and diff-checked. |
| `bindings/c/tests`, `bindings/cpp/tests`, `bindings/rust/tests`, `bindings/csharp/Mpmc.Lean.Tests` | Test code          | Tests drive the reports; including them would inflate product coverage.                            |
| `bindings/c/test_support`                                                                          | Test support       | Headers and helpers used only by test translation units.                                           |
| `bindings/csharp/Mpmc.Lean.NegativeFixture`                                                        | Test fixture       | Intentionally uncompilable analyzer fixture, checked by `tools/test_csharp_negative.sh`.           |
| `bindings/csharp/Mpmc.Lean.Package`, `bindings/csharp/Mpmc.Lean.PackageConsumer`                   | Packaging fixture  | Placeholder package and external consumer, checked by the package smoke tests.                     |
| `bindings/csharp/Mpmc.Lean.ProcessHarness`                                                         | Process harness    | Standalone peer process for the C# process tests, not library code.                                |
| `examples`                                                                                         | Examples           | User-facing samples; they demonstrate the API rather than implement it.                            |
| `bench`                                                                                            | Benchmarks         | Measurement code, comparisons, and adapters; not part of the shipped bindings.                     |
| `tests/consumer`                                                                                   | Installed consumer | Exercises installed packages as a consumer; covered by package smoke tests, not unit coverage.     |
| `verification/cbmc`                                                                                | Proof harnesses    | CBMC proof inputs; they are not linked into product tests.                                         |
| `Mpmc`, `scripts/CheckAxioms.lean`                                                                 | Proof and model    | Lean proof modules, reference model, and axiom checker; see the Lean policy below.                 |
| `**/bin`, `**/obj`, `bindings/rust/target`                                                         | Build output       | Compiler and test build artifacts.                                                                 |

No line or branch suppression exists in any language. The only C exclusion is
the exact generated `kernel.inc` path above.

Shell scripts are not excluded by pattern: each tracked `tools/**/*.sh` file
has one exact disposition in Shell tooling policy.

No vendored first-party source is counted. `bench/comparators` and
`bench/reference` contain comparison and reference stubs, not shipped library
code.

## Lean policy

Lean 4.36.0 has no line or branch instrumentation, so this baseline does not
invent a percentage for `Mpmc/**` or `verification/**`. `tools/coverage.sh lean`
prints the policy below; it does not emit a coverage number.

### Lean executable surface

Lean proof terms are checked by the elaborator and the kernel, not executed by
a product. The executable surface is the reference queue model, the shared
memory layout arithmetic, the kernel interpreter, the differential trace model,
and the C renderer. Those definitions are covered by runtime assertions in
`Mpmc/Test.lean`:

```sh
lake exe mpmc-lean-tests
```

The target runs in the Lean CI job and in the local Lean checks. A failed
assertion exits nonzero. The renderer also carries compile-time `#guard`
assertions, and its output is regenerated and diff-checked in CI.

| Module                 | Executable definitions                                                                              | Check                                                                                           |
| ---------------------- | --------------------------------------------------------------------------------------------------- | ----------------------------------------------------------------------------------------------- |
| `Mpmc/Kernel.lean`     | `eval`, `execOp`, `execOps`, `step`, `run`, `initState`, `pushProgram`, `popProgram`                | Every expression and operation constructor, branch/trap/return, fuel exhaustion, push/pop paths |
| `Mpmc/Codegen.lean`    | renderers, register read/write sets, liveness, annotated output, digests                            | Runtime assertions, existing `#guard`s, and the generated-file diff                             |
| `Mpmc/KernelTest.lean` | `initialCells`, `initialKState`, `initialModel`, `stepSeed`, `genOps`, models, `runTrace`           | Model unit checks plus `lake exe mpmc-kernel-trace` and its generated-file diff                 |
| `Mpmc/Abstract.lean`   | `initial`, `pushLabels`, `popLabels`, `popValues`                                                   | Label and value projections                                                                     |
| `Mpmc/View.lean`       | `slotQ`, `slotPos`                                                                                  | Slot arithmetic for several `R`, `j`, and `C` values                                            |
| `Mpmc/Protocol.lean`   | `emptyCell`, `fullCell`, `cellPos`, `cellReady`, `viewCell`, `Mem.setCell`, `pushState`, `popState` | Cell encodings, readiness, view selection, and store/state transitions                          |
| `Mpmc/ShmLayout.lean`  | `alignUp`, layout constants, stride/offset formulas, `encodeDescriptor`, `decodeSlot`, `decodeLen`  | Pinned constants and offsets, alignment, and descriptor round trips                             |

The rule for inclusion is whether the definition is part of the reference
semantics that the generated C and its tests are checked against. A computable
definition that appears only in theorem statements or proof terms is
proof-support, not executable product code.

The `Except.error` arms of `go` and `runTrace` are differential diagnostics:
with a correct interpreter and model they are unreachable, and they fire only
when a regression makes the two disagree. They are excluded as unreachable
diagnostic paths rather than untested behavior.

### Lean exclusions

| Scope                                                                                                                                                                                                                                                                                                 | Kind                  | Reason                                                                                                                                             |
| ----------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- | --------------------- | -------------------------------------------------------------------------------------------------------------------------------------------------- |
| `Mpmc/**` `Prop`-valued definitions and every theorem proof                                                                                                                                                                                                                                           | Proof-only            | Checked by the elaborator and kernel; no built artifact executes them. `lake build` and the axiom audit cover them.                                |
| `Mpmc/Concurrent`, `Effect`, `History`, `KernelBuild`, `KernelClassify`, `KernelConcurrent`, `KernelEffect`, `KernelLinearize`, `KernelLoadObs`, `KernelObserve`, `KernelProgress`, `KernelRef`, `KernelSim`, `KernelTrace`, `Linearizable`, `Observed`, `ObsHistory`, `Potential`, `Progress`, `Shm` | Proof-support helpers | Computable helpers used only to state or discharge proofs; no shipped executable evaluates them.                                                   |
| `scripts/CheckAxioms.lean`                                                                                                                                                                                                                                                                            | Verification driver   | Prints axiom dependencies. The Lean CI audit enforces its result count and allowed-axiom set, and the lint control proves it fails on a violation. |
| `bindings/c/include/mpmc/detail/kernel.inc`, `bindings/c/tests/kernel_trace*.txt`                                                                                                                                                                                                                     | Generated             | Emitted by `lake exe mpmc-codegen` and `lake exe mpmc-kernel-trace`; CI regenerates and rejects drift.                                             |
| `verification/cbmc`                                                                                                                                                                                                                                                                                   | CBMC harnesses        | C proof inputs; see the exclusions table above.                                                                                                    |

These exclusions are categorical, not line-local suppressions. They do not
weaken a gate: the proof audit, lint gate, generated-file diff, and CBMC checks
still run on every change.

`Mpmc/CodegenMain.lean` and `Mpmc/KernelTestMain.lean` are the only executable
entry points besides the test target; each is a one-line wrapper, and CI runs
the `mpmc-codegen` and `mpmc-kernel-trace` binaries and diff-checks their
output. `Mpmc.lean` contains imports only.

## Shell tooling policy

Shell line and branch coverage is not collected. `bashcov` 4.0.3 requires Ruby
3.2 or newer (this host has 2.6.10), `kcov` is not installed on macOS, and
sampling install, packaging, and benchmark paths would mutate the host or
require an opt-in benchmark run. Every tracked `tools/**/*.sh` script instead
has exactly one disposition:

- **Executable test**: the file is itself a test, and its exit status is the assertion.
- **Gate runner**: a deterministic checker executed by the named CI or quality step.
- **Integration**: an end-to-end build, install, pack, or release driver run by the named workflow.
- **Benchmark**: an opt-in measurement driver with no correctness claim.

The 20 tracked scripts are enumerated below. `tools/coverage.sh shell` prints
this table and fails if the tracked `tools/*.sh` and `tools/**/*.sh` paths no
longer match the listed rows, so a new script cannot arrive without a
disposition. There is no blanket `tools/*.sh` exclusion and no shell threshold.

| Script                              | Disposition     | Executable check or exact reason                                                          |
| ----------------------------------- | --------------- | ----------------------------------------------------------------------------------------- |
| `tools/bench_csharp.sh`             | Benchmark       | Manual driver for the C# `SafeHandle` lease; no correctness gate.                         |
| `tools/bench_large_objects.sh`      | Benchmark       | Manual large-object driver; `LARGE=1` rows are opt-in and not in CI.                      |
| `tools/bench_shm.sh`                | Benchmark       | Manual shared-memory driver; preregistered runs are opt-in.                               |
| `tools/check_shm_atomics.sh`        | Gate runner     | `python3 tools/check_ci_guards.py atomics` in the Linux and macOS workflows.              |
| `tools/clang_format.sh`             | Gate runner     | Pinned `clang-format` check in the Quality workflow.                                      |
| `tools/coverage.sh`                 | Gate runner     | `tools/coverage.sh gate` in CI and `tools/quality.sh`; `selftest` proves misses fail.     |
| `tools/coverage/rust_branch.sh`     | Gate runner     | Rust branch coverage lane in CI; enforces 100% line and branch coverage.                  |
| `tools/install.sh`                  | Integration     | Install step in the Linux, macOS, and release workflows.                                  |
| `tools/pack_csharp.sh`              | Integration     | Invoked by `tools/package_smoke.sh` and the C# package lane.                              |
| `tools/package_rust.sh`             | Integration     | Packaging step in the Linux, macOS, and release workflows.                                |
| `tools/package_smoke.sh`            | Executable test | Packaging integration test in the Linux and macOS workflows.                              |
| `tools/quality.sh`                  | Gate runner     | The Quality workflow runs it directly.                                                    |
| `tools/quality/gcc_compile.sh`      | Gate runner     | `tools/quality.sh` runs it; it compiles first-party C/C++ with a pinned GCC 13 image.     |
| `tools/quality/lane_lock.sh`        | Gate runner     | `tools/quality.sh` runs its `--selftest`; the container lanes exec it to serialize.       |
| `tools/quality/linux_clang_tidy.sh` | Gate runner     | `tools/quality.sh` runs it; it analyzes first-party C/C++ against the Linux header model. |
| `tools/quality/linux_run.sh`        | Gate runner     | `tools/quality.sh` runs it; it executes the C and C++ tests in pinned GCC 13.             |
| `tools/quality/install_tools.sh`    | Gate runner     | The Quality workflow setup step runs it directly.                                         |
| `tools/test_bench_summary.sh`       | Executable test | Fixture assertions in `tools/coverage.sh python` and CI.                                  |
| `tools/test_csharp.sh`              | Executable test | Bazel NUnit suite in the Linux and macOS workflows.                                       |
| `tools/test_csharp_negative.sh`     | Executable test | Negative-fixture builds run by `tools/test_csharp.sh` and `tools/test_csharp_static.sh`.  |
| `tools/test_csharp_publish.sh`      | Executable test | Publish trim and SingleFile analyzer test run by `tools/test_csharp_static.sh`.           |
| `tools/test_csharp_static.sh`       | Executable test | Formatting, negative fixture, and publish checks in CI.                                   |
| `tools/verify_cbmc.sh`              | Gate runner     | CBMC proof runner in the CI verification lane.                                            |

## Tool versions

| Tool                                                 | Version       | Role                                                    |
| ---------------------------------------------------- | ------------- | ------------------------------------------------------- |
| LLVM `clang`, `clang++`, `llvm-cov`, `llvm-profdata` | 23.1.7        | C, C++, and Rust coverage measurement                   |
| LLVM `clang`, `clang-tidy`                           | 18.1.8        | Pinned analysis archive; not used for coverage          |
| `rustc`, `cargo`                                     | 1.100.1       | Rust build and test execution                           |
| .NET SDK                                             | 11.0.100      | C# build and test execution                             |
| `coverlet.collector`                                 | 6.0.4         | C# line and branch collector                            |
| `coverage.py`                                        | 7.18.0        | Python line and branch measurement                      |
| PyYAML                                               | 6.0.4         | Python tool selftest dependency                         |
| `ruff`                                               | 0.17.6        | Embedded Python snippet selftest dependency             |
| Lean and Lake                                        | 4.36.0        | Elaboration, proof checking, and executable model tests |
| `bashcov`                                            | 4.0.3         | Shell measurement option; not usable with the host Ruby |
| `kcov`                                               | not installed | Shell measurement option; unavailable on this host      |

Python pins live in `tools/coverage/requirements.txt` and are installed into
`.quality-tools/coverage-venv`. The runner does not modify system Python or
system-wide packages. C, C++, and Rust use the same LLVM tools, so a mismatched
`clang` and `llvm-cov` pair is a hard error instead of a silent fallback. The
runner requires `clang`, `clang++`, `llvm-cov`, and `llvm-profdata` to report
the exact `COVERAGE_LLVM_VERSION` release from
`tools/quality/toolchains.env`, because a different release—including a
different patch of the same major—measures a different branch denominator.

## Limits

- Coverage is local instrumentation, not a correctness, proof, or performance
  claim. It says which executable lines and branches the tests reached.
- Rust reports no branch percentage in this stable line lane because the
  pinned stable toolchain (1.100.1) cannot emit branch regions. The pinned
  nightly lane in [Rust branch coverage](rust-coverage.md) measures branches
  and is currently complete for the crate.
- Counts come from `-O0` instrumented builds. Release optimization can move or
  eliminate lines, so compare runs with the same commands and tool versions.
- LLVM 23.1.7 and 18.1.8 ignore the `LCOV_EXCL_*` markers. This repository
  does not use them: `tools/coverage.sh c` fails closed when
  `tools/coverage/suppressions.txt` exists, and every missed line or branch
  must be deleted or covered by a real test.
- The C and C++ lanes are merge gates: `tools/coverage.sh gate` enforces
  100.0% lines and branches on the complete selected C and C++ reports, runs
  each declared-gap missed gate for named `file:line:kind` diagnostics, and
  fails when `tools/coverage/suppressions.txt` exists. Both exit non-zero and
  name the miss (or fail when no branch data is measured).
  `tools/coverage.sh selftest` drives those same lanes against uncovered
  fixtures for both languages, including a miss outside the declared gap set,
  so removing a threshold fails the selftest.
  `tools/quality.sh` runs that selftest and gate locally and then the Rust
  branch lane. C#, Python, Lean, and shell keep the dispositions above:
  measured baselines, reviewed policy, or per-script classification rather
  than a synthetic 100% number.
- Lean and shell remain policy exceptions: no line or branch percentage is
  reported. Lean executable definitions are covered by `mpmc-lean-tests`
  runtime assertions. Shell scripts have an exact per-script disposition above
  instead of a blanket exclusion; neither is counted as 100% or hidden behind
  a synthetic number.
