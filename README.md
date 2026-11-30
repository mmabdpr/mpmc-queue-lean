# mpmc-lean

[![CI](https://github.com/mmabdpr/mpmc-queue-lean/actions/workflows/ci.yml/badge.svg)](https://github.com/mmabdpr/mpmc-queue-lean/actions/workflows/ci.yml)

A bounded multi-producer/multi-consumer queue and a named shared-memory
channel for C11, C++17, Rust, and C# 15/.NET 11. The queue core is a 16-byte
atomic cell with a Lean-checked sequentially-consistent kernel-event model; the
shared-memory channel adds fixed slots, zero-copy receive, and a crash-aware
lifecycle.

The repository is built with **Bazel**. Cargo and the .NET SDK are packaging
tools for the published crate and NuGet package; the Lean proofs are built with
Lake.

## Features

- Bounded MPMC queue, non-blocking `push`/`pop`, 64-bit payload.
- Capacity `2..2^24`, power of two.
- x86-64, Linux arm64 (LSE and baseline non-LSE), and macOS arm64.
- Named same-machine shared-memory channel with fixed slots.
- Zero-copy receive and optional zero-copy send.
- Same-UID trust contract, explicit removal, crash recovery, fork detection.
- C, C++, Rust, and C# bindings with the same five example scenarios.

## Quick start

```c
#include "mpmc.h"

mpmc_queue *q = mpmc_create(1024);
if (q != NULL && mpmc_push(q, 42)) {
  uint64_t value;
  if (mpmc_pop(q, &value) && value == 42) {
    /* ok */
  }
}
mpmc_destroy(q);
```

```sh
bazel test -c opt //...
tools/install.sh /usr/local
```

See [Getting started](docs/getting-started.md) for the first queue and channel
in all four languages.

## Documentation

- [Documentation index](docs/index.md)
- [Queue concepts](docs/concepts/queue.md)
- [Shared-memory concepts](docs/concepts/shared-memory.md)
- [Portability](docs/concepts/portability.md)
- [Bindings](docs/bindings/index.md): [C](docs/bindings/c.md),
  [C++](docs/bindings/cpp.md), [Rust](docs/bindings/rust.md),
  [C#](docs/bindings/csharp.md)
- [Examples](examples/) — five runnable scenarios per language
- [Build](docs/operations/build.md), [test](docs/operations/test.md),
  [benchmark](docs/operations/benchmark.md), [verify](docs/operations/verify.md),
  [release](docs/operations/release.md)
- [Proof design](docs/design/proof.md)

## Repository layout

```
bindings/c/        canonical C API, implementation, generated kernel, tests
bindings/cpp/      C++17 shared-memory wrapper and tests
bindings/rust/     safe Rust crate and tests
bindings/csharp/   safe C#/.NET package and tests
examples/          five scenarios per language
docs/              structured concepts, binding, operations, and design docs
Mpmc/              Lean proof and code generator
verification/cbmc/ CBMC harnesses over the production C
tools/             install, package, benchmark, and verification scripts
MODULE.bazel       Bazel module and pinned dependencies
```

## Verification boundary

The Lean development proves FIFO and linearizability for the
sequentially-consistent kernel-event core. CBMC checks selected production C
functions over their full input domains, plus bounded initializer/kernel
checks. The C printer, compiler and 16-byte atomic lowering, allocation, POSIX
lifecycle, weak-memory refinement, the Rust FFI wrapper, the C# state machine,
and progress remain trusted or tested, not proved. See
[the verification boundary](docs/concepts/verification-boundary.md).

## Platforms

| Platform | Queue | Shared memory |
|---|---|---|
| Linux x86-64, GCC or Clang | yes | yes |
| Linux arm64, Clang | yes | yes, LSE and baseline |
| macOS arm64, Apple Clang | yes | yes |
| Windows / MSVC | no | no |

## License

CPAL-1.0. See [`LICENSE`](LICENSE) and [`NOTICE`](NOTICE).
