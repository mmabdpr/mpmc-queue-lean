<!--
SPDX-FileCopyrightText: 2026 Mohammad Mahdi Abdollahpour
SPDX-License-Identifier: CPAL-1.0
-->

# C binding

Two headers: `mpmc.h` for the in-process queue and `mpmc/shm.h` for the named
same-machine channel. Both are plain C11; the channel is compiled into
`libmpmc`.

|         |                                                                                                                |
| ------- | -------------------------------------------------------------------------------------------------------------- |
| Queue   | Bounded MPMC FIFO of 64-bit words. Compiled under Bazel; header-only for direct include or `mpmc_header_only`. |
| Channel | Bounded MPMC FIFO of fixed-size byte slots shared by processes. No broker or helper thread.                    |
| Install | `//bindings/c:mpmc`, or `tools/install.sh` for headers, libraries, and pkg-config/CMake metadata.              |
| Proof   | Lean checks the SC kernel core; CBMC checks selected C functions. The binding is not proved end to end.        |

## Overview

`mpmc.h` provides four functions: `mpmc_create`, `mpmc_destroy`, `mpmc_push`,
and `mpmc_pop`.

- `mpmc_push` and `mpmc_pop` never block, allocate, or take a lock.
- `mpmc_create` allocates and initializes the queue.
- The design is lock-free; a single call is not wait-free and no liveness
  theorem is machine-checked.

`mpmc/shm.h` provides a named channel with no broker, daemon, or helper thread.

- Receive reads in place; `send` copies once.
- `try_reserve` + `publish` writes directly into a slot.
- The hot path does not allocate, lock, block on another process, or make an
  explicit syscall.

C++ peers get `mpmc::queue` from `mpmc.h` and `mpmc::shm::channel` from
`mpmc/shm.hpp`. Do not depend on layout or internal symbols.

## Requirements and installation

You need a C11 compiler; the channel also needs POSIX shared memory, `mmap`,
and `pthread_atfork`. There is no Lean runtime dependency.

```sh
bazel build -c opt //bindings/c:mpmc          # static archive and headers
bazel build -c opt //bindings/c:mpmc_shared   # shared library
bazel build -c opt //bindings/c:mpmc_header_only  # header-only tree
```

### Two Bazel consumption modes

Bazel does not propagate a library's `copts`, so the queue makes the choice
explicit:

| Mode                   | Bazel target                    | Define        | x86-64 flag | Implementation        |
| ---------------------- | ------------------------------- | ------------- | ----------- | --------------------- |
| Compiled (recommended) | `//bindings/c:mpmc`             | `MPMC_LINKED` | none        | `libmpmc`             |
| Header-only            | `//bindings/c:mpmc_header_only` | none          | `-mcx16`    | your translation unit |
| Direct include         | `#include "mpmc.h"`             | none          | `-mcx16`    | your translation unit |

Compiled mode:

```python
cc_binary(
    name = "app",
    srcs = ["app.c"],
    deps = ["//bindings/c:mpmc"],
)
```

`MPMC_LINKED` makes `mpmc.h` declare the four functions as external symbols.
The target links `libmpmc`, which Bazel compiled with the required x86-64
atomic flags. Do not add `-mcx16` here.

Header-only mode:

```python
cc_binary(
    name = "app",
    srcs = ["app.c"],
    copts = ["-mcx16"],  # x86-64 only; omit on arm64
    deps = ["//bindings/c:mpmc_header_only"],
)
```

Every translation unit that includes `mpmc.h` needs the x86-64 flag. A direct
`cc -I ...` build is the same mode. On Linux GCC, add `-latomic` if the linker
asks for it.

`//bindings/c:mpmc_header` is a compiled alias for `mpmc`. If an existing
target relied on it being header-only, switch to `mpmc_header_only` and add
the x86-64 flag.

`tools/install.sh [prefix]` installs headers, static and shared libraries,
`mpmc.pc`, and consumer CMake metadata. The installed metadata uses header-only
mode and carries `-mcx16` on x86-64. Define `MPMC_LINKED` and link the installed
library to use the compiled ABI instead. See [Build](../operations/build.md).

## Quick start

```c
#include "mpmc.h"
#include <inttypes.h>
#include <stdio.h>

int main(void) {
  mpmc_queue *q = mpmc_create(1024);
  if (q == NULL) return 1;
  for (uint64_t i = 0; i < 8; ++i)
    if (!mpmc_push(q, i)) return 1;
  uint64_t value;
  while (mpmc_pop(q, &value))
    printf("%" PRIu64 "\n", value);
  mpmc_destroy(q);
  return 0;
}
```

Build with the installed metadata:

```sh
cc -std=c11 -O2 quick.c $(pkg-config --cflags --libs mpmc) -o quick
```

The output is `0` through `7`. `mpmc_push` returns `false` when full;
`mpmc_pop` returns `false` when empty or when the output pointer is `NULL`.
Run `tools/install.sh` first if `pkg-config` cannot find `mpmc`.

For a first channel, see [First channel](../getting-started.md#first-channel).
It shows a complete C send/receive example and its build command.

## Queue API

| Function                                        | Behavior                                                                                    |
| ----------------------------------------------- | ------------------------------------------------------------------------------------------- |
| `mpmc_queue *mpmc_create(uint64_t capacity)`    | New queue, or `NULL`.                                                                       |
| `void mpmc_destroy(mpmc_queue *q)`              | Frees the queue; `NULL` is a no-op.                                                         |
| `bool mpmc_push(mpmc_queue *q, uint64_t value)` | `true` if published; `false` if full or the handle is unusable.                             |
| `bool mpmc_pop(mpmc_queue *q, uint64_t *value)` | `true` and writes `*value`; `false` if empty, the handle is unusable, or `value` is `NULL`. |

Capacity must be a power of two in `[2, 2^24]`; an invalid value returns `NULL`
without allocating. `mpmc_create` also returns `NULL` on allocation failure or
when the target cannot perform a lock-free 16-byte compare-exchange. It
allocates `384 + 128 * capacity` bytes and touches every slot.

`mpmc_destroy` requires quiescence: no thread may be inside `mpmc_push` or
`mpmc_pop`, and no later operation may use the handle. Destroying a queue in
use is undefined behavior.

`push` and `pop` are non-blocking. `push` fails when full or when the
publication horizon (`2^63 - capacity`) is reached; the horizon is not
configurable and is unreachable in practice. `pop` leaves `*value` untouched on
failure. Successful pushes are totally ordered, and values are popped in that
order.

The C++ `mpmc::queue` wrapper throws `std::invalid_argument` for a bad capacity
and `std::runtime_error` for allocation or atomic-support failure.

## Shared-memory API

The channel is same-machine only. A handle is an opaque `mpmc_shm *` and can
send and receive.

| Function                                                              | Behavior                                                                                                                      |
| --------------------------------------------------------------------- | ----------------------------------------------------------------------------------------------------------------------------- |
| `mpmc_shm_connect(name, config, error)`                               | Create or attach; stores the status in `*error`.                                                                              |
| `mpmc_shm_close(channel)`                                             | Release a handle; no token or other call may use it concurrently.                                                             |
| `mpmc_shm_remove(name, error)`                                        | Retire the name and unlink when no process holds a live handle.                                                               |
| `mpmc_shm_recover(name, error)`                                       | Recover a creator that died before committing the ownership prefix.                                                           |
| `mpmc_shm_remove_if_generation(name, expected, error)`                | Retire only the named generation; `MISMATCH` leaves a replacement untouched.                                                  |
| `mpmc_shm_send(channel, data, len)`                                   | Copy and publish. `NULL`/`0` is a valid empty message.                                                                        |
| `mpmc_shm_try_reserve(channel, &buffer, &capacity, &ticket)`          | Reserve a slot; the ticket is single-use.                                                                                     |
| `mpmc_shm_publish(channel, &ticket, len)`                             | Publish `len <= slot_size`; consumes the ticket on accepted outcomes.                                                         |
| `mpmc_shm_cancel(channel, &ticket)`                                   | Return a reservation without publishing.                                                                                      |
| `mpmc_shm_try_recv(channel, &message)`                                | Receive in publication order; `data` is immutable until release.                                                              |
| `mpmc_shm_release(channel, &message)`                                 | Consume the token, then return the slot; failure may leak the slot.                                                           |
| `mpmc_shm_requeue(channel, &message)`                                 | Consume the token and append the same descriptor as a new publication event; no payload copy.                                 |
| `mpmc_shm_capacity`, `mpmc_shm_slot_size`, `mpmc_shm_generation`      | Geometry and generation nonce.                                                                                                |
| `mpmc_shm_atomic_backend_class()`                                     | Runtime observation of the compiled 16-byte atomic backend.                                                                   |
| `mpmc_shm_fork_epoch()`                                               | Read-only process epoch pointer for fast fork checks; `NULL` if `pthread_atfork` registration failed. Never write through it. |
| `mpmc_shm_kernel_abi`, `mpmc_shm_kernel_abi64`, `mpmc_shm_atomic_abi` | ABI fingerprints for this build.                                                                                              |
| `mpmc_shm_strerror(status)`                                           | Static text for every status; never `NULL`.                                                                                   |

### Connect and trust

`connect` validates the name, trust declaration, geometry, version, kernel ABI,
and atomic backend. It creates the object when none exists and attaches to a
compatible live one otherwise.

- A different geometry or identity is `MISMATCH`.
- An incompatible version is `VERSION_MISMATCH`.
- An unauthenticated object fails closed with `CORRUPT`.
- An exclusive-create collision can be `NAME_COLLISION`.

The caller must declare `MPMC_SHM_PEERS_SAME_UID`. `MPMC_SHM_PEERS_NONE` is not
an opt-out: `connect` returns `TRUST_NOT_DECLARED`. The contract is a
precondition, not a runtime sandbox: every attaching process must use this API,
keep every slot byte initialized, and never forge a token or mutate metadata.

### Names and geometry

Names are 1..200 bytes, with no `/` or NUL, and are not exactly `.` or `..`.
The name is hashed into a POSIX shm name. Scope is the pair (per-user anchor,
shm mount); peers must resolve the same anchor path bytes, anchor nonce, and
mount.

### Send and receive

`send` returns `NO_BUFFER` when no slot is free and `TOO_LARGE` when the payload
exceeds the slot size. `try_reserve` returns `NO_BUFFER` for a full channel; its
buffer may contain stale but initialized bytes, so a zero-copy producer must
initialize every byte it publishes. A too-large `publish` attempts to recycle
the slot; if recycling fails, the slot leaks. `cancel`/`release` consume the
ticket and can leak the slot when recycling fails.

`try_recv` returns `EMPTY` when nothing is available and leaves `message`
unmodified on failure. A zero-length message has `len == 0` and a non-NULL
`data` pointer. Do not reuse a `mpmc_shm_message` that already owns a token;
release it first.

### Requeue and fenced removal

`requeue` is a cooperative retry, not crash recovery. It is allowed after
retirement for a token already issued, appends a new tail publication event,
and may deliver the same bytes again. It never copies the payload and never
falls back to release after a failed disposition. A consumer that dies before
requeue loses the message; the channel does not reclaim a dead consumer's
loan. See [cooperative disposition](../design/disposition.md).

`remove_if_generation` checks the authenticated generation under the namespace
lock and rejects an unready or incompatible object rather than inheriting
`remove`'s orphan cleanup. It fences cooperating supervisors; it is not a
defense against an external unlink/replace racing the lock.

### Remove and recover

`mpmc_shm_remove` marks the channel for retirement. If no process holds a live
handle, it also unlinks. If any holder exists, including the caller, it returns
`MPMC_SHM_OK` and leaves unlinking to the last close or a later connect.
Removing a missing name is `NOT_FOUND`; a foreign object fails closed and is
left in place.

`mpmc_shm_remove_if_generation` applies the same lifecycle but checks the
authenticated generation first. A stale generation returns `MISMATCH`; a
matching unready or incompatible object returns `BUSY` or `VERSION_MISMATCH`
without mutation.

After retirement, `send` and `try_reserve` return `REMOVED` at entry. A
reservation admitted before retirement may still publish. `try_recv` drains
queued messages, then returns `REMOVED` after an empty pop, observed
retirement, and one more empty pop. `REMOVED` is not a joint snapshot and is
not terminal; a final drain requires publisher and requeuer quiescence.

`mpmc_shm_recover` handles a creator that died after writing its object-bound
witness but before committing the ownership prefix. It requires:

- the namespace and `.live` locks;
- an object owned by the effective user;
- a `.live` record that is `CREATING` for this channel;
- a witness matching the live nonce, anchor nonce, and public-name hash;
- no prefix magic.

A ready or authenticated generation is never touched; use `remove`. A missing
object is `NOT_FOUND`, a live creator or holder is `BUSY`, and a missing,
foreign, or mismatched witness is `MISMATCH`.

## Lifetime and concurrency

### Queue

Any number of threads may call `mpmc_push` and `mpmc_pop` concurrently. A
handle must outlive every operation. Publish a new handle to other threads with
a happens-before edge; do not share a partially initialized one. A popped
value's ownership transfers to the caller.

### Tokens

A `mpmc_shm_ticket` and a `mpmc_shm_message` are single-use tokens.

- `publish`, `cancel`, `release`, and `requeue` consume a valid current-process
  token.
- `publish` consumes on every accepted outcome, including `TOO_LARGE`,
  `EXHAUSTED`, and corrupt outcomes. `requeue` consumes on `OK`, `EXHAUSTED`,
  and defensive `CORRUPT` outcomes.
- A wrong-owner, out-of-range, or fork-inherited token returns
  `INVALID`/`FORKED` without consuming the legitimate token.
- A stale in-range token cannot be authenticated: exactly-once disposition is a
  caller precondition.

### Close with a token

C permits closing a handle with an outstanding ticket or message. The token is
abandoned, its slot is a capacity leak for that generation, and the token must
never be used again. Using it after close is a use-after-free. Do not call
`mpmc_shm_close` concurrently with any other use of the same handle. The last
clean close attempts to unlink.

### Fork

Inherited handles and tokens are not usable in a child. Operations return
`FORKED` and leak any inherited reservation. After a multithreaded fork, the
child must `exec` or `_exit`; a single-threaded child may close the inherited
handle and connect again.

## Errors and limits

| Item           | Rule                                                               |
| -------------- | ------------------------------------------------------------------ |
| Queue capacity | Power of two in `[2, 2^24]`; one 64-bit payload per slot.          |
| Queue memory   | `384 + 128 * capacity` bytes; about 2 GiB at maximum.              |
| Channel slots  | Power of two in `[2, 2^24]`; also the in-flight bound.             |
| Slot size      | `[1, 1 GiB]`; the payload must fit in one slot.                    |
| Payload length | `0..slot_size`; zero-length messages are valid.                    |
| Mapping cap    | 64 GiB by default; `MPMC_SHM_MAX_BYTES` overrides at compile time. |
| Public name    | 1..200 bytes; no `/` or NUL; not `.` or `..`.                      |

Neither API reports errors through `errno`. `mpmc_create` returns `NULL`;
`mpmc_push`/`mpmc_pop` return `false`. The channel returns an
`mpmc_shm_status`; `connect`, `remove`, and `recover` also store it through an
optional `error` parameter.

| Status           | Meaning                                                                                      | Status               | Meaning                                                     |
| ---------------- | -------------------------------------------------------------------------------------------- | -------------------- | ----------------------------------------------------------- |
| `OK`             | Success.                                                                                     | `EMPTY`              | No message now; retry.                                      |
| `NO_BUFFER`      | No free slot now; transient.                                                                 | `TOO_LARGE`          | Payload exceeds the slot size.                              |
| `EXHAUSTED`      | Queue horizon reached; normally unreachable.                                                 | `REMOVED`            | Retirement observed; sends stop, receives may drain.        |
| `CORRUPT`        | State, descriptor, object, or prefix is inconsistent.                                        | `FORKED`             | Inherited across `fork`; unusable in the child.             |
| `INVALID`        | Bad argument, null handle, or wrong-owner/out-of-range token. Stale copies are not detected. | `INVALID_NAME`       | Empty/too long, `/` or NUL, or `.`/`..`.                    |
| `INVALID_CONFIG` | Bad `size`, geometry, or peers value.                                                        | `TRUST_NOT_DECLARED` | `SAME_UID` was not declared.                                |
| `TIMEOUT`        | Namespace or `.live` lock wait timed out.                                                    | `BUSY`               | Creator or holder is busy; retry.                           |
| `MISMATCH`       | Different geometry/identity, or failed authentication.                                       | `VERSION_MISMATCH`   | Incompatible version or ABI.                                |
| `PERMISSION`     | Wrong owner or mode bits.                                                                    | `IO`                 | I/O or mapping failure.                                     |
| `UNSUPPORTED`    | Required 16-byte atomics unavailable.                                                        | `NO_SPACE`           | Backing store is full.                                      |
| `NOT_FOUND`      | No object for the name.                                                                      | `NAME_COLLISION`     | Name collision during creation; not proof of another scope. |

Each name is prefixed `MPMC_SHM_` in C. `NO_BUFFER`, `EMPTY`, `BUSY`, and
`TIMEOUT` are retryable. `TOO_LARGE`, `REMOVED` for sends, `CORRUPT`, `FORKED`,
`INVALID`, `MISMATCH`, `VERSION_MISMATCH`, `PERMISSION`, and `IO` are not
retryable as the same operation. There is no blocking send or receive: spin,
yield, or sleep and retry. A dead consumer leaks its received slot until the
channel is reclaimed.

## Examples

Six runnable C examples are in `examples/c/`; each is a Bazel test. Start with
`01_job_queue` for the queue, `03_ping_pong` for two-process shared memory, and
`06_large_object` for a streamed 4/8 GiB object. See the
[examples overview](https://github.com/mmabdpr/mpmc-queue-lean/blob/main/examples/README.md).

## Verification boundary

Lean checks FIFO, linearizability, the cell protocol, finite global runs, and
the shared-memory layout/ownership model under sequential consistency. It does
not prove the printed C. CBMC checks three full-domain functions and two bounded
capacity-2 rows under an SC atomic-hook profile. The printer, compiler, atomic
lowering, weak memory, POSIX lifecycle, and progress are trusted or tested. See
[the verification boundary](../concepts/verification-boundary.md).
