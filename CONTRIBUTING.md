# Contributing

Contributions are accepted under the Common Public Attribution License 1.0
(CPAL-1.0). By submitting a change you agree that it may be distributed under
those terms. See `LICENSE` and `NOTICE`.

## Before sending a change

```sh
bazel test -c opt //...
lake build
lake env lean scripts/CheckAxioms.lean
lake exe mpmc-codegen
lake exe mpmc-kernel-trace
test -z "$(git status --porcelain -- bindings/c/include/mpmc/detail/kernel.inc 'bindings/c/tests/kernel_trace*.txt')"
cargo fmt --manifest-path bindings/rust/Cargo.toml --all -- --check
cargo clippy --manifest-path bindings/rust/Cargo.toml --all-targets -- -D warnings
cargo test --manifest-path bindings/rust/Cargo.toml --all-targets --locked
tools/package_rust.sh
tools/test_csharp.sh
tools/verify_cbmc.sh
```

The C# check uses the .NET 11 SDK and Bazel. It runs the NUnit suite, formatting
check, and the scoped-span negative fixture. The production package is checked
separately by `tools/package_smoke.sh`.

The CBMC checks require CBMC 6.11.0 or newer and consume the production C
translation units. They are source-level checks; the bounded initializer and
kernel rows use an SC atomic-hook verification profile. See
[`docs/operations/verify.md`](docs/operations/verify.md) for the exact rows.

The Lean sources must contain no `sorry` or `admit`, and no new `axiom`
declarations. The axiom audit allows only `propext`, `Quot.sound`, and
`Classical.choice`.

The Rust crate supports Rust 1.74 and newer on Linux x86-64 with GCC or Clang,
Linux arm64 with Clang 18, and macOS with Apple Clang. Bazel itself builds the
Rust targets with 1.74; Cargo tests cover the crate's MSRV and packaging.

## Branches and reviews

Follow [`AGENTS.md`](AGENTS.md): work on `dev/<topic>` from current `main`, keep
the branch green, squash-integrate one reviewed commit, and do not rewrite
published tags. For consequential changes, use independent read-only review and
address every material finding before integration.

## Generated files

`bindings/c/include/mpmc/detail/kernel.inc` and
`bindings/c/tests/kernel_trace*.txt` are generated. Change the Lean IR or trace
generator, then regenerate and commit the result. CI rejects generated-file
drift.

## Scope

The machine-checked result is the SC kernel-event core described in
[`docs/design/proof.md`](docs/design/proof.md). The source-level CBMC checks
and their bounds are recorded in
[`docs/operations/verify.md`](docs/operations/verify.md). The C printer,
compiler/atomic lowering, POSIX lifecycle, weak-memory refinement, the Rust
ownership/FFI wrapper, the C# state machine, and kernel-level progress are
trusted or unmechanized. Do not describe the C code as verified end to end.
