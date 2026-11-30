# Getting started

## Build the repository

Bazel 9.3 or newer and a C11/C++17 compiler are required. The build is pinned
by `.bazelversion`; Bazelisk downloads the matching Bazel release.

```sh
bazel test -c opt //...
```

The C, C++, and Rust targets need no CMake. The C# targets use the .NET 11
SDK that `rules_dotnet` downloads as part of the Bazel toolchain. The Lean
proofs use Lake:

```sh
lake build
lake exe mpmc-codegen
lake exe mpmc-kernel-trace
```

## First queue

### C

```c
#include "mpmc.h"

#include <stdio.h>

int main(void) {
  mpmc_queue *q = mpmc_create(1024);
  if (q == NULL) {
    return 1;
  }
  if (!mpmc_push(q, 42)) {
    mpmc_destroy(q);
    return 1;
  }
  uint64_t value = 0;
  if (!mpmc_pop(q, &value) || value != 42) {
    mpmc_destroy(q);
    return 1;
  }
  mpmc_destroy(q);
  puts("queue: ok");
  return 0;
}
```

Build it in one of two modes:

```sh
# Bazel compiled mode (recommended; no -mcx16 needed):
#   deps = ["//bindings/c:mpmc"]

# Direct header-only mode on x86-64:
cc -std=c11 -mcx16 -I bindings/c/include first_queue.c -o first_queue

# Direct header-only mode on arm64 (omit -mcx16):
cc -std=c11 -I bindings/c/include first_queue.c -o first_queue
```

On Linux GCC, add `-latomic` if the linker asks for it. The direct command
compiles the queue into your translation unit. Bazel's `//bindings/c:mpmc`
target instead defines `MPMC_LINKED`, declares the four functions externally,
and links the compiled library; `//bindings/c:mpmc_header_only` is the explicit
header-only Bazel target. See the [C binding](bindings/c.md#two-bazel-consumption-modes)
for the full table.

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

### C#

```csharp
using Mpmc.Lean;

using var queue = new MpmcQueue(1024);
if (!queue.TryPush(42) || !queue.TryPop(out ulong value) || value != 42)
{
    return 1;
}
return 0;
```

The C# package loads `libmpmc` from `runtimes/<rid>/native`; for a local build
point `MPMC_LIBRARY_PATH` at the Bazel-built shared library.

## First shared-memory channel

Shared memory is same-machine only. Both peers must run under the same UID and
must explicitly declare the same-UID trust contract.

```c
#include "mpmc/shm.h"

#include <stdio.h>
#include <string.h>

int main(void) {
  mpmc_shm_config config = {
      .size = sizeof(config),
      .peers = MPMC_SHM_PEERS_SAME_UID,
      .slots = 16,
      .slot_size = 64,
  };
  mpmc_shm_status error = MPMC_SHM_OK;
  mpmc_shm *channel = mpmc_shm_connect("getting-started", &config, &error);
  if (channel == NULL) {
    fprintf(stderr, "connect: %s\n", mpmc_shm_strerror(error));
    return 1;
  }

  const char *payload = "hello";
  mpmc_shm_status status =
      mpmc_shm_send(channel, payload, strlen(payload));
  if (status != MPMC_SHM_OK) {
    fprintf(stderr, "send: %s\n", mpmc_shm_strerror(status));
    mpmc_shm_close(channel);
    return 1;
  }

  mpmc_shm_message message;
  status = mpmc_shm_try_recv(channel, &message);
  if (status != MPMC_SHM_OK) {
    fprintf(stderr, "recv: %s\n", mpmc_shm_strerror(status));
    mpmc_shm_close(channel);
    return 1;
  }
  printf("%.*s\n", (int)message.len, (const char *)message.data);
  mpmc_shm_release(channel, &message);
  mpmc_shm_close(channel);
  mpmc_shm_remove("getting-started", NULL);
  return 0;
}
```

The same scenario is available in C++, Rust, and C# on the binding pages.
See [shared-memory concepts](concepts/shared-memory.md) for the lifecycle,
token ownership, and crash-recovery rules.

## Install the C/C++ SDK

```sh
tools/install.sh /usr/local
```

This installs the headers, `libmpmc.a`, the shared library, `mpmc.pc`, and a
consumer-side `mpmc::mpmc` CMake package. The repository itself is still built
by Bazel; the CMake file only describes the installed artifact.

## Next steps

- Run the [examples](../examples/): `bazel test -c opt //examples/...`.
- Read the [binding page](bindings/index.md) for your language.
- Review [the verification boundary](concepts/verification-boundary.md) before
  relying on the proof claims.
