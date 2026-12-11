<!--
SPDX-FileCopyrightText: 2026 Mohammad Mahdi Abdollahpour
SPDX-License-Identifier: CPAL-1.0
-->

# Tests

Run the full Bazel suite, then the binding-specific, sanitizer, and proof
checks you need.

## Full suite

```sh
bazel test -c opt //... --test_output=errors
```

This runs the C and C++ suites, Rust unit and integration tests, the C# NUnit
suite, and all examples. Shared-memory process tests run without the Bazel
sandbox because POSIX shared memory is a host-global namespace. Names and
anchors are unique per run and cleaned up.

## Per-binding commands

```sh
# C and C++
bazel test -c opt //bindings/c/... //bindings/cpp/...

# Fluent consumers (C++20 header, Rust, C#)
bazel test -c opt //bindings/cpp/tests:shm_fluent_cpp \
  //bindings/cpp/tests:shm_fluent_compile_fail \
  //bindings/rust:shm_fluent_rust \
  //bindings/csharp:Mpmc.Lean.Tests

# Rust through Bazel
bazel test -c opt //bindings/rust/...

# Rust through Cargo, including the MSRV
cargo test --manifest-path bindings/rust/Cargo.toml --all-targets --locked
cargo test --manifest-path bindings/rust/Cargo.toml --release --all-targets --locked
cargo test --manifest-path bindings/rust/Cargo.toml --doc --locked

# C# suite, formatting, and the scoped-span negative fixture
tools/test_csharp.sh

# Production package
tools/package_smoke.sh
```

## C# negative fixture

The C# negative fixture first runs an offline parser self-test, then compiles a
positive control without a negative define, then builds three negative cases:

- a returned scoped `ReadOnlySpan<byte>` (CS8352);
- a returned scoped `ShmBorrow` (CS8352);
- a captured `ShmBorrow` (CS9108 or CS8175).

Diagnostics are parsed with file, line, and column. Each negative build must
report an allowed compiler code at the fixture's `Program.cs` on a line inside
that case's preprocessor region, and every parsed compiler error in the build
must use an allowed code, including errors from the referenced project or
generated files. A clean build, an unrelated diagnostic, or a build that fails
only with MSBuild/NETSDK errors fails the check.

The C++ compile-fail test invokes the matrix `CXX` and checks both the negative
diagnostic and a positive reference-escape control.
`tools/test_csharp_static.sh` runs the solution build, `dotnet format`, the
negative fixture, and the publish analysis in a separate Linux x64 job; the C#
test lanes set `MPMC_CSHARP_STATIC_CHECKS=0` and run the suite only.

## CI workflows

Every development-branch push runs `CI`, `macOS CI`, `Quality`, and `CodeQL`.
Pull requests targeting `main` run the same four workflows, and CodeQL also
runs on a weekly schedule. The merge gate records the push run for the branch
head and the pull request run for the merge result.

CI also parses every `tools/*.py` with CPython 3.11 in the Lean job, so a
3.12-only syntax cannot replace the documented Python 3.11 minimum.
`tools/quality.sh` additionally parses and lints every `PY` heredoc and
single-line `python3 -c` argument embedded in the tracked shell inputs and
workflow `run:` blocks; see [source quality](quality.md).

## Sanitizers

```sh
bazel test -c dbg --config=asan //bindings/c/... //bindings/cpp/...
bazel test -c dbg --config=tsan //bindings/c/... //bindings/cpp/...
```

The jobs set the same runtime options as CI. Clang sanitizers may need a
reduced `vm.mmap_rnd_bits` on Linux runners; CI applies the sysctl workaround.
Bazel's C++ link step uses the C compiler driver, so the sanitizer configs pass
`-fsanitize-link-c++-runtime`; C++ UBSan checks, including `vptr`, stay enabled.

## Non-LSE arm64

Local baseline validation has used QEMU Cortex-A72. That evidence is
functional only: it is not part of CI and does not prove lock-freedom or
real-hardware progress. The LSE fail-closed test builds the real translation
units with an LSE target and forces the runtime capability query false, so it
runs on ordinary LSE-capable CI hosts.

## Generated files and proof audit

```sh
lake build
lake exe mpmc-lean-tests
lake env lean scripts/CheckAxioms.lean
lake exe mpmc-codegen
lake exe mpmc-kernel-trace
python3 tools/check_ci_guards.py generated
```

`check_ci_guards.py generated` compares the exact generator-owned set --
`kernel.inc` plus the eight trace files -- with a NUL-separated `git ls-files`
listing, rejecting a missing or unexpected entry. It then checks the separate
`git status` exit status and output; a failed Git call can no longer pass as a
clean command substitution.

The audit rejects `sorry`, `admit`, new axioms, and unexpected axiom
dependencies. See [verification](verify.md).

## See also

- [Build](build.md)
- [Benchmarks](benchmark.md)
- [Release](release.md)
