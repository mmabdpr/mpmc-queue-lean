<!--
SPDX-FileCopyrightText: 2026 Mohammad Mahdi Abdollahpour
SPDX-License-Identifier: CPAL-1.0
-->

# mpmc-lean

A bounded MPMC queue and a named shared-memory channel for C11, C++17, Rust,
and C# 15 / .NET 11.

|             |                                                                                                                         |
| ----------- | ----------------------------------------------------------------------------------------------------------------------- |
| **Queue**   | Bounded FIFO of 64-bit values. Any thread may push or pop; calls never block.                                           |
| **Channel** | Same-machine, multi-process FIFO of fixed-size byte slots. Zero-copy receive; optional zero-copy send.                  |
| **Build**   | Bazel. Cargo and the .NET SDK only package the published artifacts.                                                     |
| **Proof**   | Lean checks the sequentially-consistent kernel core; CBMC checks selected C functions. This is not an end-to-end proof. |

## Quick start

```c
#include "mpmc.h"

int main(void) {
  mpmc_queue *q = mpmc_create(1024);
  if (q == NULL) return 1;

  mpmc_push(q, 42);
  uint64_t value;
  if (mpmc_pop(q, &value) && value == 42) {
    mpmc_destroy(q);
    return 0;
  }

  mpmc_destroy(q);
  return 1;
}
```

Build the snippet with the flags in [Getting started](docs/getting-started.md).
Verify the repository:

```sh
bazel test -c opt //...
```

For the channel, the other bindings, and install steps, start with
[Getting started](docs/getting-started.md).

## Platforms

Linux x86-64, Linux arm64 (Clang), and macOS arm64. Windows and 32-bit targets
are not supported. See [Portability](docs/concepts/portability.md) for compiler,
atomic, and package details.

## Documentation

- [Getting started](docs/getting-started.md)
- [Concepts](docs/concepts/queue.md): [queue](docs/concepts/queue.md),
  [shared memory](docs/concepts/shared-memory.md),
  [portability](docs/concepts/portability.md),
  [verification boundary](docs/concepts/verification-boundary.md)
- [Bindings](docs/bindings/index.md): [C](docs/bindings/c.md),
  [C++](docs/bindings/cpp.md), [Rust](docs/bindings/rust.md),
  [C#](docs/bindings/csharp.md)
- [Examples](examples/): six runnable scenarios per language, plus a
  [C++/C#/Rust shared-memory interop demo](examples/cross_language/README.md)
- [Operations](docs/operations/build.md): build, test, benchmark, verify, quality, release
- [Design](docs/design/proof.md): algorithm, proof, shared-memory, C# design,
  [fluent consumers](docs/design/fluent-api.md),
  [cooperative disposition](docs/design/disposition.md)

## Verification

The Lean development proves FIFO and linearizability for the
sequentially-consistent kernel-event core. CBMC checks selected production C
functions over their full input domains, plus bounded initializer and kernel
checks. The printer, compiler and 16-byte atomic lowering, POSIX lifecycle,
weak-memory refinement, the Rust FFI layer, the C# state machine, and progress
are trusted or tested, not proved.

See [the verification boundary](docs/concepts/verification-boundary.md) for
the exact claims.

## License

CPAL-1.0. See [`LICENSE`](LICENSE) and [`NOTICE`](NOTICE).
