<!--
SPDX-FileCopyrightText: 2026 Mohammad Mahdi Abdollahpour
SPDX-License-Identifier: CPAL-1.0
-->

# Getting started

Build the repository, run a queue in each language, then run a shared-memory
channel.

## Prerequisites

| Requirement        | Notes                                                             |
| ------------------ | ----------------------------------------------------------------- |
| Bazel 9.3 or newer | Bazelisk downloads the pinned Bazel release from `.bazelversion`. |
| C11/C++17 compiler | Builds the native bindings and examples.                          |
| .NET 11 SDK        | Downloaded by `rules_dotnet` for the C# targets.                  |
| Lake               | Builds the Lean proofs and runs the code generators.              |

The C, C++, and Rust targets need no CMake.

## Build and test

Run the full Bazel suite:

```sh
bazel test -c opt //...
```

The Lean proofs use Lake; the code generators regenerate the checked
artifacts:

```sh
lake build
lake exe mpmc-codegen
lake exe mpmc-kernel-trace
```

## First queue

The queue stores one 64-bit value per slot. Capacity must be a power of two in
`[2, 2^24]`. `push` and `pop` are non-blocking.

### C

```c
#include "mpmc.h"
#include <stdio.h>

int main(void) {
  mpmc_queue *q = mpmc_create(1024);
  if (q == NULL) return 1;
  if (!mpmc_push(q, 42)) return 1;

  uint64_t value;
  if (mpmc_pop(q, &value) && value == 42) puts("queue: ok");
  mpmc_destroy(q);
  return 0;
}
```

Build it in one of two modes:

```sh
# Bazel compiled mode (recommended): deps = ["//bindings/c:mpmc"]
# Direct header-only mode on x86-64:
cc -std=c11 -mcx16 -I bindings/c/include first_queue.c -o first_queue

# Direct header-only mode on arm64:
cc -std=c11 -I bindings/c/include first_queue.c -o first_queue
```

On Linux GCC, add `-latomic` if the linker asks for it. Bazel's
`//bindings/c:mpmc` target defines `MPMC_LINKED` and links the compiled
library. `//bindings/c:mpmc_header_only` is the explicit header-only target.
See the [C binding](bindings/c.md#two-bazel-consumption-modes) for the full
table.

### C++

```cpp
#include "mpmc.h"
#include <cstdint>

int main() {
  mpmc::queue q(1024);
  q.push(42);
  std::uint64_t value;
  return q.pop(value) && value == 42 ? 0 : 1;
}
```

### Rust

```rust
use mpmc_lean::Queue;

fn main() -> Result<(), Box<dyn std::error::Error>> {
    let queue = Queue::new(1024)?;
    queue.push(42)?;
    assert_eq!(queue.pop(), Some(42));
    Ok(())
}
```

### C\#

```csharp
using Mpmc.Lean;

using var queue = new MpmcQueue(1024);
if (!queue.TryPush(42) || !queue.TryPop(out ulong value) || value != 42)
{
    return 1;
}
return 0;
```

The C# package loads `libmpmc` from `runtimes/<rid>/native`. For a local build,
point `MPMC_LIBRARY_PATH` at the Bazel-built shared library.

## First channel

A channel is same-machine only. Every peer must declare the same-UID,
protocol-conforming-peer contract.

Build the example against the compiled library:

```sh
bazel build -c opt //bindings/c:mpmc
cc -std=c11 -O2 -DMPMC_LINKED -I bindings/c/include first_channel.c \
  bazel-bin/bindings/c/libmpmc.a -lpthread -o first_channel
```

On Linux x86-64, add `-latomic` if the linker asks for it.

```c
#include "mpmc/shm.h"
#include <stdio.h>
#include <string.h>

int main(void) {
  mpmc_shm_config cfg = {
      .size = sizeof(cfg),
      .peers = MPMC_SHM_PEERS_SAME_UID,
      .slots = 16,
      .slot_size = 64,
  };
  mpmc_shm_status error;
  mpmc_shm *ch = mpmc_shm_connect("getting-started", &cfg, &error);
  if (ch == NULL) {
    fprintf(stderr, "connect: %s\n", mpmc_shm_strerror(error));
    return 1;
  }

  if (mpmc_shm_send(ch, "hello", 5) != MPMC_SHM_OK) {
    mpmc_shm_close(ch);
    return 1;
  }

  mpmc_shm_message msg;
  if (mpmc_shm_try_recv(ch, &msg) != MPMC_SHM_OK) {
    mpmc_shm_close(ch);
    mpmc_shm_remove("getting-started", NULL);
    return 1;
  }

  printf("%.*s\n", (int)msg.len, (const char *)msg.data);
  mpmc_shm_release(ch, &msg);
  mpmc_shm_close(ch);
  mpmc_shm_remove("getting-started", NULL);
  return 0;
}
```

The expected output is `hello`.

The same scenario is available in C++, Rust, and C# on the binding pages.
Read [shared-memory concepts](concepts/shared-memory.md) for token ownership,
lifecycle, and crash recovery.

## Install the C/C++ SDK

```sh
tools/install.sh /usr/local
```

This installs headers, `libmpmc.a`, the shared library, `mpmc.pc`, and a
consumer-side `mpmc::mpmc` CMake package. CMake describes the installed
artifact; Bazel still builds the repository.

## Next steps

- Run the [examples](https://github.com/mmabdpr/mpmc-queue-lean/tree/main/examples):
  `bazel test -c opt //examples/...`.
- Open the [binding page](bindings/index.md) for your language.
- Read [the verification boundary](concepts/verification-boundary.md) before
  relying on proof claims.
