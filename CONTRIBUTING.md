# Contributing

Contributions are accepted under CPAL-1.0. By submitting a change you agree it
may be distributed under those terms. See `LICENSE` and `NOTICE`.

## Checks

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

- The C# check runs the NUnit suite, formatting, and the scoped-span negative
  fixture. `tools/package_smoke.sh` checks the production package separately.
- CBMC 6.11.0 or newer is required. The checks consume the production C
  translation units; see [`docs/operations/verify.md`](docs/operations/verify.md).
- Lean sources must contain no `sorry` or `admit`, and no new `axiom`
  declarations. The audit allows only `propext`, `Quot.sound`, and
  `Classical.choice`.
- The Rust crate supports 1.74+ on Linux x86-64 (GCC or Clang), Linux arm64
  (Clang 18), and macOS (Apple Clang). Bazel builds Rust with 1.74; Cargo
  covers the crate's MSRV and packaging.

## Branches and reviews

Follow [`AGENTS.md`](AGENTS.md): work on `dev/<topic>` from current `main`, keep
the branch green, squash-integrate one reviewed commit, and do not rewrite
published tags. For consequential changes, use independent read-only review and
address every material finding before integration.

## Docs style

- Lead with the answer or the command. One idea per paragraph, at most three
  sentences.
- Use tables for rules, limits, and status mappings; bullets for independent
  facts; code blocks for anything runnable.
- Keep one authoritative page per fact and link to it instead of repeating it.
- Use “queue” for the in-process FIFO and “channel” for shared memory. Do not
  use “verified” without a qualifier.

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
