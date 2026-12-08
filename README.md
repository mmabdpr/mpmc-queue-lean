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

A bounded job queue in C# 15 / .NET 11. `TryPush` and `TryPop` never block: a
full push or an empty pop returns `false` immediately.

```csharp
using System;
using Mpmc.Lean;

using MpmcQueue queue = new(1024);
for (ulong jobId = 0; jobId < 1024; jobId++)
{
    if (!queue.TryPush(jobId)) throw new InvalidOperationException("queue full");
}

if (queue.TryPush(9_999)) throw new InvalidOperationException("a full queue accepted a push");

while (queue.TryPop(out ulong jobId))
{
    Console.WriteLine($"job {jobId}");
}
```

The same contract in C++17. `mpmc::queue::push` and `pop` return `false` when
the queue is full or empty, and never block or allocate.

```cpp
#include "mpmc.h"

#include <cstdint>
#include <cstdio>

int main() {
  mpmc::queue jobs(1024);
  for (std::uint64_t job = 0; job < 1024; ++job) {
    if (!jobs.push(job)) return 1;
  }
  if (jobs.push(9'999)) return 1;  // full: reject, do not block

  std::uint64_t job = 0;
  while (jobs.pop(job)) {
    std::printf("job %llu\n", static_cast<unsigned long long>(job));
  }
  return 0;
}
```

The Rust binding uses `Result` and `Option`. A push at capacity returns
`Err(PushError::Full)`.

```rust
use mpmc_lean::{PushError, Queue};

fn main() -> Result<(), Box<dyn std::error::Error>> {
    let queue = Queue::new(1024)?;
    for job in 0..1024 {
        queue.push(job)?;
    }
    assert_eq!(queue.push(9_999), Err(PushError::Full));

    while let Some(job) = queue.pop() {
        println!("job {job}");
    }
    Ok(())
}
```

Capacity must be a power of two in `[2, 2^24]`. C, C++, Rust, and C# share one
C ABI; the C queue and shared-memory first-run snippets are in
[Getting started](docs/getting-started.md).

Build the snippets with the flags in [Getting started](docs/getting-started.md).
Verify the repository:

```sh
bazel test -c opt //...
```

## Three languages, one channel

Queues are in-process. The channel is named shared memory: a C# 15 / .NET 11
process, a C++17 process, and a Rust process can attach to the same channel and
exchange fixed-size slots. There is no broker, daemon, or helper thread.

The planned
[`examples/cross_language/`](https://github.com/mmabdpr/mpmc-queue-lean/tree/main/examples/cross_language)
(in progress) will run those three binaries against one channel. Until it lands,
[Getting started](docs/getting-started.md) has the C channel snippet, and each
binding page maps the same operations.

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
- [Examples](examples/): six runnable scenarios per language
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
