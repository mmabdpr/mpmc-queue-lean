# mpmc-lean

`mpmc-lean` is a bounded multi-producer/multi-consumer queue and a named
shared-memory channel for C11, C++17, Rust, and C# 15/.NET 11. The queue core
is a 16-byte atomic cell with a Lean-checked sequentially-consistent
kernel-event model; the shared-memory channel adds fixed slots, zero-copy
receive, and a crash-aware lifecycle.

The repository is built with **Bazel**. Cargo and the .NET SDK are used only
to package the published crates and NuGet assets; the Lean proofs are built
with Lake.

## Start here

- [Getting started](getting-started.md) — build the repository and run a first
  queue and channel.
- [Concepts](concepts/queue.md) — semantics shared by all four bindings.
- [Bindings](bindings/index.md) — one page per language, in the same order.
- [Examples](../examples/) — five runnable scenarios per language.
- [Operations](operations/build.md) — build, test, benchmark, verify, release.
- [Design](design/proof.md) — algorithm, proof, and the trusted boundary.

## Status

The machine-checked result covers the sequentially-consistent kernel-event
core. Source-level CBMC checks cover selected production C functions. The C
printer, compiler and 16-byte atomic lowering, POSIX lifecycle, weak-memory
refinement, the Rust FFI wrapper, the C# state machine, and kernel-level
progress remain trusted or tested. See
[the verification boundary](concepts/verification-boundary.md).

## Platforms

| Platform | Queue | Shared memory | Notes |
|---|---|---|---|
| Linux x86-64, GCC or Clang | yes | yes | `-mcx16`; GCC may need `-latomic` |
| Linux arm64, Clang | yes | yes | LSE and baseline non-LSE builds |
| macOS arm64, Apple Clang | yes | yes | |
| Windows / MSVC | no | no | not supported |

## Repository layout

```
bindings/c/        canonical C API, implementation, generated kernel, tests
bindings/cpp/      C++17 shared-memory wrapper and tests
bindings/rust/     safe Rust crate and tests
bindings/csharp/   safe C#/.NET package and tests
examples/          five scenarios per language
docs/              this documentation set
Mpmc/              Lean proof and code generator
verification/cbmc/ CBMC harnesses over the production C
tools/             install, package, benchmark, and verification scripts
MODULE.bazel       Bazel module and pinned dependencies
```

## License

CPAL-1.0. See [`LICENSE`](../LICENSE) and [`NOTICE`](../NOTICE).
