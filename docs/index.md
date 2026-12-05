<!--
SPDX-FileCopyrightText: 2026 Mohammad Mahdi Abdollahpour
SPDX-License-Identifier: CPAL-1.0
-->

# Documentation

New here? Read [Getting started](getting-started.md). It builds the repository
and runs a first queue and channel.

## Choose a path

| I want to...                       | Read                                                                      |
| ---------------------------------- | ------------------------------------------------------------------------- |
| Use the queue or channel from C    | [C binding](bindings/c.md)                                                |
| Use C++                            | [C++ binding](bindings/cpp.md)                                            |
| Use Rust                           | [Rust binding](bindings/rust.md)                                          |
| Use C# / .NET                      | [C# binding](bindings/csharp.md)                                          |
| Understand the semantics           | [Queue](concepts/queue.md) and [shared memory](concepts/shared-memory.md) |
| Check platform support             | [Portability](concepts/portability.md)                                    |
| Know what is proved                | [Verification boundary](concepts/verification-boundary.md)                |
| Run the examples                   | [Examples](https://github.com/mmabdpr/mpmc-queue-lean/tree/main/examples) |
| Build, test, benchmark, or release | [Operations](operations/build.md)                                         |
| See why it works                   | [Design](design/proof.md)                                                 |

## Reference

- [Bindings overview](bindings/index.md): operation matrix and language pages.
- [Build](operations/build.md), [test](operations/test.md),
  [benchmark](operations/benchmark.md), [verify](operations/verify.md),
  [quality](operations/quality.md), [release](operations/release.md).
- [Algorithm](design/algorithm.md), [proof](design/proof.md),
  [shared-memory design](design/shared-memory-design.md),
  [cooperative disposition](design/disposition.md),
  [C# design](design/csharp-design.md).

## Status

The queue is checked in Lean for the sequentially-consistent kernel-event core.
Selected C functions are checked by CBMC. The compiler, 16-byte atomic
lowering, POSIX lifecycle, weak memory, the Rust FFI layer, the C# state
machine, and progress are trusted or tested. Read the
[verification boundary](concepts/verification-boundary.md) before relying on a
proof claim.

## License

CPAL-1.0. See [`LICENSE`](../LICENSE) and [`NOTICE`](../NOTICE).
