# Tests

## Full suite

```sh
bazel test -c opt //... --test_output=errors
```

This runs the C and C++ suites, Rust unit and integration tests, the C# NUnit
suite, and all examples. Shared-memory process tests run without the Bazel
sandbox because POSIX shared memory is a host-global namespace; the native
anchor and names are still unique and cleaned up.

## Binding-specific checks

```sh
# C and C++
bazel test -c opt //bindings/c/... //bindings/cpp/...

# Rust through Bazel
bazel test -c opt //bindings/rust/...

# Rust through Cargo, including the MSRV
cargo test --manifest-path bindings/rust/Cargo.toml --all-targets --locked
cargo test --manifest-path bindings/rust/Cargo.toml --release --all-targets --locked
cargo test --manifest-path bindings/rust/Cargo.toml --doc --locked

# C#: Bazel suite, dotnet format, and the scoped-span negative fixture
tools/test_csharp.sh

# Production managed/native package
tools/package_smoke.sh
```

The C# negative fixture intentionally fails to compile with `CS8352`; a clean
build is treated as a failure of the check.

## Sanitizers

```sh
bazel test -c dbg --config=asan //bindings/c/... //bindings/cpp/...
bazel test -c dbg --config=tsan //bindings/c/... //bindings/cpp/...
```

The ASan/UBSan and TSan jobs set the same runtime options as CI. Clang
sanitizers may need a reduced `vm.mmap_rnd_bits` on Linux runners; CI applies
the same sysctl workaround as the previous build.

## Non-LSE arm64

The baseline configuration runs the functional shared-memory tests under QEMU
Cortex-A72 in the release evidence workflow. That evidence is functional only:
it does not prove lock-freedom or real-hardware progress. The LSE fail-closed
test builds the real translation units with an LSE target and forces the
runtime capability query false, so it runs on ordinary LSE-capable CI hosts.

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

## Related

- [Build](build.md)
- [Benchmarks](benchmark.md)
- [Release](release.md)
