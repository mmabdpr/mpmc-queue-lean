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

Run every measured language and print the Lean policy and the shell
per-script dispositions:

```sh
tools/coverage.sh all
```

Print and verify the shell dispositions alone:

```sh
tools/coverage.sh shell
```

Prove that the threshold gate rejects uncovered lines and branches:

```sh
tools/coverage.sh selftest
```

That command also runs the exact-suppression selftest,
`python3 tools/coverage_summary.py --suppressions-selftest`.

Reports are written under `.coverage/<language>/` as `summary.txt` and
`summary.json`. Set `COVERAGE_OUT` to move the artifact directory, and
`QUALITY_TOOLS_DIR` to reuse another pinned tool directory.

`LLVM_BIN` selects a directory containing matching `clang`, `clang++`,
`llvm-cov`, and `llvm-profdata`. `COVERAGE_CC`, `COVERAGE_CXX`, and `PYTHON`
override the compiler and interpreter. The runner verifies that the clang and
`llvm-cov` major versions match before measuring anything.

## Suppressions and generated code

LLVM 23.1.7 and 18.1.8 ignore `LCOV_EXCL_LINE`, `LCOV_EXCL_BR_LINE`, and
`LCOV_EXCL_START/STOP` in `llvm-cov export -format=lcov`. The runner therefore
applies exact reviewed records itself, after parsing the reports and before any
threshold check.

### Suppression records

`tools/coverage/suppressions.txt` holds one record per line:

```text
path:line:kind:reason
```

| Field    | Contract                                                                                                   |
| -------- | ---------------------------------------------------------------------------------------------------------- |
| `path`   | One exact repository-relative first-party C path under `bindings/c/include/` or `bindings/c/src/`.         |
| `line`   | One positive decimal line number.                                                                          |
| `kind`   | `line` removes that exact uncovered line; `branch` removes the one uncovered branch recorded at that line. |
| `reason` | Required non-empty prose: why the item is unreachable or unobservable, not that a test is missing.         |

Blank lines and `#` comment lines are ignored. The following fail the run:

- a glob, range, absolute, `..`, missing, test-code, or non-first-party path;
- an unknown kind, a missing reason, a duplicate record, or a non-numeric line;
- a stale record whose file, line, or uncovered branch is no longer reported;
- a record for an already covered line, which would shrink the denominator;
- a `branch` record whose line has two or more uncovered branches, because one
  record must name exactly one branch.

Apply records only after proving the item is unreachable or a tool limitation.
Do not use them to hide a missing test, and never replace several records with a
pattern. One exact line or branch per record, with a concrete reason.

### Declared C gap set

`tools/coverage/c-gaps.txt` declares the exact in-scope ranges whose coverage
is enforced. The C lane keeps the generic `--min-lines 0` because its claim is
the declared in-scope set rather than a whole-tree threshold, then runs
`tools/coverage_missed_gate.py` over every report in `.coverage/c/lcov`. The
gate applies the reviewed suppressions and fails,
naming the exact `file:line:kind`, when a line or branch in a declared range is
still missed. Deleting or re-keying a suppression record therefore fails the
lane instead of relying on a reviewer. Each record is `path:start-end:reason`;
ranges are exact and must not overlap. A range that still contains reviewed
suppressions must keep one exact `tools/coverage/suppressions.txt` record per
missed line or branch; a fully covered range records only the range and its
reason, so the two files are updated together.

The current gap set declares the complete extent of all six measured
first-party C files: `mpmc.h`, `detail/atomics.h`, `detail/impl.h`, `shm.h`,
`src/mpmc.c`, and `src/mpmc_shm.c`. Every reviewed suppression has one exact
matching `path:line-line` record; every other line is in a complement range.
Within `src/mpmc_shm.c`, the per-line records span 478-2555; the public hot
path contributes only 3470, 3575, and 3582-3584.
The suppression records cover the unflushed crash-hook `_exit` path, dead
arithmetic and extent guards on the validated geometry, unreachable
wider-uid/`SIZE_MAX`/defensive-pop arms, the concurrent retired-handle
re-probe, and the unobservable inline-copy comment lines in `impl.h`. A new
unsuppressed miss anywhere in those files fails the lane, so the generated
`kernel.inc` is the only measured-path exclusion.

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

Measured on 2026-12-12 on macOS arm64 with the pinned tools listed below.
Unit rows are the preferred baseline. Process rows report cross-process tests
separately; the Rust unit row excludes `cross_process` tests, while the C and
C# process rows are isolated test selections.

| Area         | Scope                                  | Command                    | Lines                | Branches            |
| ------------ | -------------------------------------- | -------------------------- | -------------------- | ------------------- |
| C unit       | `bindings/c/include`, `bindings/c/src` | `tools/coverage.sh c`      | 100.00% (2817/2817)  | 100.00% (1362/1362) |
| C raw        | same paths, suppressions not applied   | `tools/coverage.sh c`      | 98.29% (2817/2866)   | 97.56% (1362/1396)  |
| C process    | `shm_process` only                     | `tools/coverage.sh c`      | 48.98% (1293/2640)   | 28.75% (376/1308)   |
| C++ unit     | `bindings/cpp/include`                 | `tools/coverage.sh cpp`    | 82.71% (1263/1527)   | 72.04% (389/540)    |
| Rust unit    | `bindings/rust/src`                    | `tools/coverage.sh rust`   | 100.00% (1594/1594)  | not emitted         |
| Rust process | `cross_process` tests only             | `tools/coverage.sh rust`   | 11.86% (189/1594)    | not emitted         |
| C# unit      | `bindings/csharp/Mpmc.Lean`            | `tools/coverage.sh csharp` | 77.82% (1133/1456)   | 64.47% (381/591)    |
| C# process   | `ProcessTests` only                    | `tools/coverage.sh csharp` | 16.35% (238/1456)    | 12.18% (72/591)     |
| Python       | `tools/*.py`                           | `tools/coverage.sh python` | 82.49% (11491/13930) | 86.48% (2987/3454)  |
| Lean         | `Mpmc/**`, `verification/**`           | `tools/coverage.sh lean`   | not measured         | not measured        |
| Shell        | 19 tracked `tools/**/*.sh` scripts     | `tools/coverage.sh shell`  | per-script policy    | per-script policy   |

The C rows were remeasured on 2026-12-12 after the coverage gaps closed. The
Rust rows were remeasured after the in-crate unit tests landed; the Python row
after the release-helper fixtures landed. The remaining rows are the preceding
full-run snapshot and move on the next `tools/coverage.sh all`.

The C unit row is the **in-scope** claim: its denominator excludes the 49 exact
line and 34 exact branch suppressions in `tools/coverage/suppressions.txt`.
Raw coverage before those suppressions is the C raw row. `kernel.inc` is the
only generated C path and is excluded by `tools/coverage/generated.txt`; no
hand-written C file is skipped or ignored. The per-file table below gives both
raw and in-scope numbers.

The C process test contributes no line or branch that the unit suite does not
already execute, so the full and unit in-scope totals are equal. The C# unit
run excludes the `ProcessTests` class; the process row is the isolated
cross-process run.

Two C# disposal and timeout races can move the total by two lines or one
branch between runs. The committed percentages come from the recorded single
runs; reruns stay within two lines and one branch of the same total.

### C per-file

| File                                       | Raw lines              | Raw branches           | In-scope lines          | In-scope branches       |
| ------------------------------------------ | ---------------------- | ---------------------- | ----------------------- | ----------------------- |
| `bindings/c/include/mpmc.h`                | 100.00% (30/30)        | 100.00% (14/14)        | 100.00% (30/30)         | 100.00% (14/14)         |
| `bindings/c/include/mpmc/detail/atomics.h` | 100.00% (107/107)      | 94.44% (17/18)         | 100.00% (107/107)       | 100.00% (17/17)         |
| `bindings/c/include/mpmc/detail/impl.h`    | 89.54% (137/153)       | 100.00% (64/64)        | 100.00% (137/137)       | 100.00% (64/64)         |
| `bindings/c/include/mpmc/shm.h`            | 100.00% (5/5)          | none                   | 100.00% (5/5)           | none                    |
| `bindings/c/src/mpmc.c`                    | 100.00% (30/30)        | 100.00% (14/14)        | 100.00% (30/30)         | 100.00% (14/14)         |
| `bindings/c/src/mpmc_shm.c`                | 98.70% (2508/2541)     | 97.43% (1253/1286)     | 100.00% (2508/2508)     | 100.00% (1253/1253)     |
| **TOTAL**                                  | **98.29% (2817/2866)** | **97.56% (1362/1396)** | **100.00% (2817/2817)** | **100.00% (1362/1362)** |

Raw counts are the report before applying `tools/coverage/suppressions.txt`;
in-scope counts apply the 83 exact records (49 line, 34 branch) for the
unreachable or unobservable items matched in `tools/coverage/c-gaps.txt`. The
generated `bindings/c/include/mpmc/detail/kernel.inc` is excluded by
`tools/coverage/generated.txt`; every other first-party C file is in scope at
its complete extent.

### C++ per-file

| File                                       | Lines              | Branches         |
| ------------------------------------------ | ------------------ | ---------------- |
| `bindings/cpp/include/mpmc/shm.hpp`        | 94.29% (231/245)   | 79.31% (46/58)   |
| `bindings/cpp/include/mpmc/shm_fluent.hpp` | 80.50% (1032/1282) | 71.16% (343/482) |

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
| `tools/coverage.sh`                 | Gate runner     | `tools/coverage.sh selftest` self-checks it; every measured lane runs it.                 |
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
| LLVM `clang`, `clang++`, `llvm-cov`, `llvm-profdata` | 23.1.7        | C, C++, and Rust source instrumentation                 |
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
`clang` and `llvm-cov` pair is a hard error instead of a silent fallback.

## Limits

- Coverage is local instrumentation, not a correctness, proof, or performance
  claim. It says which executable lines and branches the tests reached.
- Rust reports no branch percentage in this stable line lane because the
  pinned stable toolchain (1.100.1) cannot emit branch regions. The pinned
  nightly lane in [Rust branch coverage](rust-coverage.md) measures branches
  and is currently complete for the crate.
- Counts come from `-O0` instrumented builds. Release optimization can move or
  eliminate lines, so compare runs with the same commands and tool versions.
- LLVM 23.1.7 and 18.1.8 ignore the `LCOV_EXCL_*` markers, so exact suppressions
  and generated exclusions are enforced by `tools/coverage_summary.py`; its
  `--suppressions-selftest` covers valid, stale, unreasoned, and blanket cases.
- The language-wide percentage thresholds are not enabled. The `selftest`
  subcommand still proves that `--min-lines` and `--min-branches` reject an
  uncovered item. The C lane enforces the complete in-scope file set through
  the missed gate described above, so any new unsuppressed C miss fails the
  lane even with the generic threshold at zero.
- Lean and shell remain policy exceptions: no line or branch percentage is
  reported. Lean executable definitions are covered by `mpmc-lean-tests`
  runtime assertions. Shell scripts have an exact per-script disposition above
  instead of a blanket exclusion; neither is counted as 100% or hidden behind
  a synthetic number.
