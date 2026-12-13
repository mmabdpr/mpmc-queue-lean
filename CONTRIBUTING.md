<!--
SPDX-FileCopyrightText: 2026 Mohammad Mahdi Abdollahpour
SPDX-License-Identifier: CPAL-1.0
-->

# Contributing

Contributions are accepted under CPAL-1.0; by submitting a change you agree it
may be distributed under those terms.

See [`LICENSE`](LICENSE) and [`NOTICE`](NOTICE) for the full terms.

## Checks

Run these commands from the repository root. Install the pinned quality tools
once with `tools/quality/install_tools.sh`.

### Build and test

```sh
bazel test -c opt --define=mpmc_strict_warnings=1 //...
bazel test -c opt --define=mpmc_strict_warnings=1 //bench/large_compare/...
```

### Lean and generated files

```sh
lake --wfail build Mpmc mpmc-codegen mpmc-kernel-trace mpmc-lean-tests CheckAxioms
lake --wfail lint --builtin-lint \
  Mpmc Mpmc.Codegen Mpmc.KernelTest Mpmc.CodegenMain Mpmc.KernelTestMain \
  Mpmc.Test CheckAxioms
lake env lean -DwarningAsError=true scripts/CheckAxioms.lean
lake exe mpmc-codegen
lake exe mpmc-kernel-trace
lake exe mpmc-lean-tests
lake exe lean-fmt format --check
python3 tools/check_ci_guards.py generated
python3 tools/check_docs.py
```

### Quality and C/C++

```sh
tools/quality/install_tools.sh  # once
tools/quality.sh
tools/clang_format.sh
python3 tools/clang_tidy.py
tools/coverage.sh gate          # C and C++ at 100% lines and branches
tools/coverage.sh selftest      # proves the gate rejects uncovered fixtures
```

### Python tools and golden hashes

```sh
python3 -m py_compile tools/bench_large_compare.py tools/summarize_large_compare.py tools/clean_shm_sidecars.py
python3 tools/summarize_large_compare.py --selftest
python3 tools/bench_large_compare.py --selftest
tools/test_bench_summary.sh
python3 tools/document_reference.py > "${TMPDIR:-/tmp}/mpmc-document.txt"
grep -q 'aggregate: wire=0x34f3b4e52e57f20b byte=0x238fb2d77ea8c547' "${TMPDIR:-/tmp}/mpmc-document.txt"
grep -q 'chunked-wire: 0x327cc9a6152af18d' "${TMPDIR:-/tmp}/mpmc-document.txt"
```

The document reference check must print the aggregate and chunked hashes above.
The C, C++, Rust, and C# examples run the same golden vectors at startup.

### Rust

```sh
cargo fmt --manifest-path bindings/rust/Cargo.toml --all -- --check
git ls-files '*.rs' | xargs rustfmt --edition 2021 --check
cargo clippy --manifest-path bindings/rust/Cargo.toml --all-targets \
  -- -D warnings -D clippy::all -D clippy::pedantic -D clippy::cargo
RUSTDOCFLAGS='-D warnings' cargo doc --manifest-path bindings/rust/Cargo.toml \
  --no-deps --locked
cargo test --manifest-path bindings/rust/Cargo.toml --all-targets --locked
cargo test --release --locked --manifest-path bench/large_compare/iceoryx2/Cargo.toml
cargo fmt --manifest-path bench/large_compare/iceoryx2/Cargo.toml -- --check
cargo clippy --release --all-targets --locked \
  --manifest-path bench/large_compare/iceoryx2/Cargo.toml \
  -- -D warnings -D clippy::all -D clippy::pedantic -D clippy::cargo
RUSTDOCFLAGS='-D warnings' cargo doc \
  --manifest-path bench/large_compare/iceoryx2/Cargo.toml --no-deps --locked
cargo fmt --manifest-path examples/rust/Cargo.toml -- --check
cargo clippy --manifest-path examples/rust/Cargo.toml --all-targets --locked \
  -- -D warnings -D clippy::all -D clippy::pedantic -D clippy::cargo
RUSTDOCFLAGS='-D warnings' cargo doc \
  --manifest-path examples/rust/Cargo.toml --no-deps --locked
cargo fmt --manifest-path bench/comparators/iceoryx2/Cargo.toml -- --check
cargo clippy --manifest-path bench/comparators/iceoryx2/Cargo.toml \
  --all-targets --locked -- -D warnings -D clippy::all -D clippy::pedantic -D clippy::cargo
RUSTDOCFLAGS='-D warnings' cargo doc \
  --manifest-path bench/comparators/iceoryx2/Cargo.toml --no-deps --locked
cargo test --manifest-path bench/comparators/iceoryx2/Cargo.toml \
  --all-targets --locked
```

### Packaging and CBMC

```sh
tools/package_rust.sh
tools/test_csharp.sh
tools/test_csharp_static.sh
tools/verify_cbmc.sh
```

### Two-process iceoryx2 odd-tail smoke

The two-process iceoryx2 odd-tail smoke is separate from the Bazel tests:

```sh
bazel build -c opt //bench/large_compare:large_compare
cargo build --release --locked --manifest-path bench/large_compare/iceoryx2/Cargo.toml
bazel-bin/bench/large_compare/large_compare run \
  --adapter=iceoryx2 \
  --iceoryx-binary="$PWD/bench/large_compare/iceoryx2/target/release/large_compare_iceoryx2" \
  --bytes=1048577 --chunk=1048576 --kind=document \
  --track=object --reps=1 --warmup=0 --deadline-ms=60000 \
  --label=odd-tail
```

## What the checks cover

### Quality gate

- `tools/quality.sh` runs in CI on Linux x86_64, Linux arm64, and macOS 15.
- `tools/quality/install_tools.sh` supports those hosts and installs the
  hash-locked Python requirements with `--require-hashes`.
- The same script audits every tracked `Cargo.lock` with pinned `cargo-audit`
  0.23.0 and runs the pinned REUSE 6.3.0 licence lint.

### Coverage

- The `CI` job `Coverage (C and C++)` runs on `macos-15` arm64, the platform
  the 100% C baseline was measured on. First-party feature probes compile out
  different branch outcomes on x86 and arm64, so the job must not move to an
  x86 runner. It installs LLVM 23.1.7, runs `tools/coverage.sh selftest` and
  then `tools/coverage.sh gate`, and fails below 100.0% for C and C++ in-scope
  lines or branches and while `tools/coverage/suppressions.txt` exists.
- Upstream LLVM publishes no macOS release archive for 23.1.7, so the job
  installs the same release from the pinned Homebrew formula
  (`COVERAGE_LLVM_MACOS_FORMULA` in `tools/quality/toolchains.env`). It
  retries the fetch and install, lets Homebrew verify the bottle checksum, and
  then checks the installed `clang`, `llvm-cov`, and `llvm-profdata` versions;
  a formula bump fails the job instead of silently measuring another release.
- To run the gate locally, install the pinned release first:

  ```sh
  brew install llvm@23                                    # macOS
  export LLVM_BIN="$(brew --prefix llvm@23)/bin"
  ```

  On Linux, download `LLVM-23.1.7-Linux-X64.tar.zst` from the `llvmorg-23.1.7`
  release, verify `COVERAGE_LLVM_LINUX_X64_SHA256` from
  `tools/quality/toolchains.env`, unpack it, and set `LLVM_BIN` to its `bin`
  directory.

- `tools/quality.sh` runs the same selftest and gate as a required local
  check, then the Rust branch lane (`tools/coverage/rust_branch.sh`), and the
  pinned LLVM 23 release is its default local prerequisite: install it with
  the recipe above before running the full gate. It resolves the pinned
  release and requires `clang`, `clang++`, `llvm-cov`, and `llvm-profdata` to
  report the exact release, refusing any other major or patch version. When
  the pinned toolchain is missing, the full local run fails closed with a
  named diagnostic that coverage did not run instead of passing with the gate
  skipped. `COVERAGE_ALLOW_SKIP=1` is the only opt-out, for a host that
  genuinely cannot install the pinned release; it keeps a loud, named skip in
  the final summary, and the hosted `Coverage (C and C++)` job and the
  `Rust branch coverage` job still enforce the gates.
- `tools/coverage.sh selftest` drives the real C and C++ lanes against an
  uncovered-line fixture, an uncovered-branch fixture, and a fully covered
  control, so removing a threshold or the missed-item gate fails the selftest.
  It also proves the complete C and C++ reports fail on a miss outside every
  declared gap range. CI runs the selftest with a separate `COVERAGE_OUT` so a
  failed production run never publishes a fixture report.
- The C lane enforces 100.00% lines and branches on the complete selected
  first-party report, with no suppression records; the only excluded C path is
  the generated `kernel.inc`. The declared `c-gaps.txt` ranges add named
  `file:line:kind` diagnostics. The C++ lane applies the same 100.00% line and
  branch thresholds to `bindings/cpp/include`, and the declared
  `cpp-gaps.txt` ranges add named diagnostics there too.
- The hosted `Quality` source jobs set `QUALITY_COVERAGE_DELEGATED=1`: the
  source checks and the toolchain-independent suppression policy still run
  there, while the measured 100% coverage runs in the dedicated
  `Coverage (C and C++)` and `Rust branch coverage` jobs.
- `CI` job `Rust branch coverage` enforces 100% lines and branches through
  `tools/coverage/rust_branch.sh`.
- C#, Python, Lean, and shell rows in
  [Coverage baseline](docs/operations/coverage.md) are measured baselines or
  reviewed policy, not 100% gates; the page states each disposition.

### C# and NuGet audit

- The `CI` jobs `C# Linux x64`, `C# Linux arm64 LSE`,
  `C# Linux arm64 baseline`, and `C# static checks`, plus the `macOS CI` job
  `C# macOS arm64`, apply `NuGetAudit` over all direct and transitive packages
  from the shared `bindings/csharp` props and config.
- Those jobs treat `NU1900` and `NU1901`--`NU1905` as errors.
- The C# solution `bindings/csharp/Mpmc.Lean.slnx` includes
  `bench/csharp/Mpmc.Lean.Benchmarks.csproj`,
  `examples/csharp/Mpmc.Lean.Examples.csproj`, and the `Mpmc.Lean.Package`
  packaging project.
- The solution build enables every rule enabled by the SDK's `latest-all`
  analysis level plus IDE0005, with code style in build and warnings as errors.
- `tools/test_csharp_static.sh` restores and builds that solution in Release,
  verifies `dotnet format` over the solution at diagnostic verbosity, and probes
  the effective analyzer, code-style, audit, and warnings-as-errors properties
  in Debug and Release.
- `tools/test_csharp.sh` runs the NUnit suite through Bazel and repeats the
  formatting and negative-fixture checks when static checks are enabled.
- The negative fixture is excluded from the solution. `tools/test_csharp_negative.sh`
  builds its positive control with analyzers and `-warnaserror`, then builds each
  of the three intentionally uncompilable cases with the same analyzer profile.
  The static script probes the fixture's effective properties in Debug and
  Release and rejects any analyzer property declaration.
- `tools/package_smoke.sh` checks the production package separately.

### clang-tidy

`python3 tools/clang_tidy.py` self-tests the enabled Annex-K
`DeprecatedOrUnsafeBufferHandling` check: one probe must report it, and one
line-local suppression must not. It then fails when a tracked first-party source
or header has no compile action, explicit profile, header profile, include path,
or reasoned exclusion. A successful run prints the source and header coverage
counts.

### CodeQL

- CodeQL covers `c-cpp` with manual Bazel extraction over bindings, examples,
  consumers, and bench targets, including the manual `shm_fluent_bench` and
  `compare` targets.
- It covers `csharp` with a manual solution build including the packaging
  project, plus a separate extraction build of the negative fixture's
  positive-control branch.
- It covers `python` and `actions` with no build.
- CodeQL has no Rust analyzer; rustfmt, Clippy, rustdoc, and cargo-audit cover
  Rust instead.
- The C/C++ cell writes an execution log from the extraction build and runs
  `python3 tools/check_codeql_alerts.py --inventory --execution-log ... --execution-root ...`.
  Every tracked first-party C/C++ file must appear as a source or an actually
  included header in an executed `CppCompile` action, or be a reasoned
  exclusion (the five CBMC harnesses).
- The arm64-only `bindings/c/tests/test_lse_gate.c` compiles natively on the
  arm64 CodeQL runner, so its compile action is required in the inventory.
  Cached or failed actions and declared-only inputs are not accepted.

### Large-object benchmarks

- `//bench/large_compare/...` covers the golden selftest, the barrier and
  synchronized four-stream smokes, and the mpmc
  exact/odd-tail/transport/boundary/one-chunk/three-chunk/prezero smokes.
- The macOS job adds the two-process iceoryx2 odd-tail smoke above.

### CBMC

- CBMC 6.11.0 or newer is required.
- The checks consume the production C translation units; see
  [`docs/operations/verify.md`](docs/operations/verify.md).

### Lean

Lean sources must contain no `sorry` or `admit`, and no new `axiom`
declarations. The audit allows only `propext`, `Quot.sound`, and
`Classical.choice`.

### Rust toolchain

- The Rust crate supports 1.74+ on Linux x86-64 (GCC or Clang), Linux arm64
  (Clang 18), and macOS (Apple Clang).
- Bazel builds Rust with 1.74; Cargo covers the crate's MSRV and packaging.
- The `examples/rust` manifest also declares 1.74 and Bazel builds it with that
  toolchain.
- Both comparator crates pin `iceoryx2` 0.10.1, which requires Rust 1.89, so
  their Cargo checks run only on the pinned Rust 1.89.0 lanes, whose check names
  still contain `stable`.

## Tests

Every test in every language follows Arrange-Act-Assert. Reviewers enforce
this for new and changed tests.

- **Arrange**: set up fixtures, inputs, and expected values. Do not invoke the
  behavior under test or assert in this phase.
- **Act**: invoke the behavior once, as one cohesive operation.
- **Assert**: check outcomes only after the Act. Do not interleave assertions
  with setup.

Explicit `Arrange`/`Act`/`Assert` comments are optional when the phases are
visually separated, and Given/When/Then naming is acceptable.

Stress, property, and fault-injection loops that cannot follow AAA exactly must
separate generation and setup from the exercised operation, assert outcomes at
the end, and document the deliberate exception in the test file.

## Branches and reviews

Follow [`AGENTS.md`](AGENTS.md): work on `dev/<topic>` from current `main`, keep
the branch green, squash-integrate one reviewed commit, and do not rewrite
published tags. For consequential changes, use independent read-only review and
address every material finding before integration.

Push the development branch so `CI`, `macOS CI`, `Quality`, and `CodeQL` run on
the exact branch head, and open a pull request so they also run against the
merge result. The merge gate uses the push run for the branch head and the PR
run for the merge result; record both before integration.

## Docs style

- Lead with the answer or the command. One idea per paragraph, at most three
  sentences.
- Use tables for rules, limits, and status mappings; bullets for independent
  facts; code blocks for anything runnable.
- Keep one authoritative page per fact and link to it instead of repeating it.
- Use “queue” for the in-process FIFO and “channel” for shared memory. Do not
  use “verified” without a qualifier.
- See [`docs/style.md`](docs/style.md) for the full documentation rules.

## Generated files

`bindings/c/include/mpmc/detail/kernel.inc` and
`bindings/c/tests/kernel_trace*.txt` are generated. Change the Lean IR or trace
generator, regenerate, and commit the result. CI rejects drift.

## Scope

The machine-checked result is the SC kernel-event core in
[`docs/design/proof.md`](docs/design/proof.md). CBMC checks and their bounds are
in [`docs/operations/verify.md`](docs/operations/verify.md). The C printer,
compiler/atomic lowering, POSIX lifecycle, weak-memory refinement, the Rust FFI
layer, the C# state machine, and progress are trusted or unmechanized. Do not
describe the C code as verified end to end.
