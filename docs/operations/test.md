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

## Per binding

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

The C# negative fixture compiles three separate cases: a returned scoped
`ReadOnlySpan<byte>`, a returned scoped `ShmBorrow`, and a captured
`ShmBorrow`. Each must fail with the expected compiler diagnostic; a clean
build fails the check. The C++ compile-fail test invokes the matrix `CXX` and
checks both the negative diagnostic and a positive reference-escape control. CI runs formatting and the negative fixture in a separate Linux x64 job; the
C# test lanes set `MPMC_CSHARP_STATIC_CHECKS=0` and run the suite only.

Development pushes run the Linux `CI` workflow. Pull requests to `main` and
`main` pushes also run `.github/workflows/macos.yml`; that macOS result is a
merge gate, not a per-push job.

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
lake env lean scripts/CheckAxioms.lean
lake exe mpmc-codegen
lake exe mpmc-kernel-trace
test -z "$(git status --porcelain -- bindings/c/include/mpmc/detail/kernel.inc 'bindings/c/tests/kernel_trace*.txt')"
```

The audit rejects `sorry`, `admit`, new axioms, and unexpected axiom
dependencies. See [verification](verify.md).

## See also

- [Build](build.md)
- [Benchmarks](benchmark.md)
- [Release](release.md)
