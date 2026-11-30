# C

The C binding has an in-process queue in `mpmc.h` and a named same-machine shared-memory channel in `mpmc/shm.h`. Both are plain C headers; the channel is compiled into `libmpmc`.

## Overview

`mpmc.h` is a bounded MPMC FIFO of 64-bit words. It is header-only for direct
inclusion: the four functions are `static inline`. The same symbols are exported
by `libmpmc`; Bazel consumers use that compiled mode through the transitive
`MPMC_LINKED` define and link the library.
Push and pop never block, allocate, or lock. The design is lock-free; a single call is not wait-free and no liveness theorem is machine-checked.

`mpmc/shm.h` is a named, same-machine, multi-process channel: a bounded MPMC FIFO of fixed-size byte slots with no broker, daemon, or helper thread. A handle can send and receive.
Receive reads in place; `send` copies once; `try_reserve` + `publish` writes directly into a slot. The hot path does not allocate, lock, block on another process, or make an explicit syscall. Page faults and user callbacks are outside that statement.

C++ peers get `mpmc::queue` from `mpmc.h` and `mpmc::shm::channel` from `mpmc/shm.hpp`. Do not depend on layout or internal symbols.

## Requirements and installation

You need a C11 compiler; the channel also needs POSIX shared memory, `mmap`, and `pthread_atfork`. There is no Lean runtime dependency.

The repository builds with Bazel:

```sh
bazel build -c opt //bindings/c:mpmc          # static archive and headers
bazel build -c opt //bindings/c:mpmc_shared   # shared library
bazel build -c opt //bindings/c:mpmc_header_only  # explicit header-only tree (needs -mcx16 on x86-64)
```

`mpmc`/`mpmc_shared` compile both translation units.

### Two Bazel consumption modes

Bazel cannot propagate a library's `copts` to its dependents, so the queue makes the choice explicit:

| Mode | Bazel target | Transitive define | x86-64 compile flag | Implementation |
|---|---|---|---|---|
| Compiled (recommended) | `//bindings/c:mpmc` | `MPMC_LINKED` | none | `libmpmc` |
| Header-only | `//bindings/c:mpmc_header_only` | none | `-mcx16` | your translation unit |
| Direct include | `#include "mpmc.h"` | none | `-mcx16` | your translation unit |

Compiled mode:

```python
cc_binary(
    name = "app",
    srcs = ["app.c"],
    deps = ["//bindings/c:mpmc"],
)
```

`MPMC_LINKED` makes `mpmc.h` declare the four functions as external symbols. Your target links `libmpmc`, which Bazel compiled with the required x86-64 atomic flags. Do not add `-mcx16` here; it is neither needed nor inherited.

Header-only mode:

```python
cc_binary(
    name = "app",
    srcs = ["app.c"],
    copts = ["-mcx16"],  # x86-64 only; omit on arm64
    deps = ["//bindings/c:mpmc_header_only"],
)
```

Here `MPMC_LINKED` is absent and the whole implementation is compiled into `app.c`; every translation unit that includes `mpmc.h` needs the x86-64 flag. The target's `linkopts` still propagate `-latomic` on Linux. A direct `cc -I ...` build is the same header-only mode: add `-mcx16` on x86-64 and `-latomic` on Linux GCC if the linker asks.

`//bindings/c:mpmc_header` is now a compiled alias for `mpmc`. If an existing Bazel target relied on it being header-only, switch that target to `//bindings/c:mpmc_header_only` and add the x86-64 flag.

`tools/install.sh [prefix]` (default `stage`) installs headers under `prefix/include` (`mpmc.h`, `mpmc/shm.h`, `mpmc/shm.hpp`, `mpmc/detail/`), libraries under `prefix/lib`, and pkg-config/CMake metadata under `prefix/lib/pkgconfig` and `prefix/lib/cmake/mpmc`.
Bazel is the repository build system; the metadata is only for consumers.
With `PKG_CONFIG_PATH=prefix/lib/pkgconfig`, use `cc -std=c11 -O2 quick.c $(pkg-config --cflags --libs mpmc) -o quick`.
The pkg-config and CMake packages describe the header-only mode and carry `-mcx16` on x86-64. To use the compiled C ABI from CMake instead, define `MPMC_LINKED` on the consumer target and link `mpmc::mpmc`; the installed library is already built with the required atomic flags.

Include `mpmc.h` for the queue and `mpmc/shm.h` for the channel with `prefix/include` on the path. The queue needs no library; the channel, C++ wrapper, and FFI callers link `-lmpmc`.

| Target | Status | Notes |
|---|---|---|
| Linux x86-64, GCC or Clang | Supported and tested | CPU needs CX16. Direct header-only builds pass `-mcx16`; Bazel consumers link the compiled target and do not need it. Linux links `-latomic`. |
| Linux arm64, Clang | Supported | Channel: LSE uses `caspal`; baseline uses `ldaxp`/`stlxp` (no lock-freedom claim). |
| Linux arm64, GCC | Rejected for the channel | Outlined atomics and runtime dispatch are not accepted; use Clang. |
| macOS arm64, Apple Clang | Supported and tested | No libatomic. |
| Windows, 32-bit, big-endian | Unsupported | Required atomics and POSIX lifecycle are absent. |

All POSIX builds use `-pthread` (required on Linux for `pthread_atfork`; harmless on macOS). Compiling the header by hand on x86-64 needs `-mcx16`, plus `-latomic` on Linux if the compiler asks.
An LSE-compiled binary requires an LSE-capable CPU. The installed pkg-config metadata carries the compile and link flags; the CMake package carries the include path, threads, and the x86-64 compile option.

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

Build it with the installed metadata (or add the flags above by hand):

```sh
cc -std=c11 -O2 quick.c $(pkg-config --cflags --libs mpmc) -o quick
```

The output is `0` through `7`. `mpmc_push` returns `false` when the queue is full, and `mpmc_pop` returns `false` when it is empty or the output pointer is `NULL`.

## Queue API

| Function | Result |
|---|---|
| `mpmc_queue *mpmc_create(uint64_t capacity)` | New queue, or `NULL`. |
| `void mpmc_destroy(mpmc_queue *q)` | Frees the queue; `NULL` is a no-op. |
| `bool mpmc_push(mpmc_queue *q, uint64_t value)` | `true` if published; `false` if full or `q` is unusable. |
| `bool mpmc_pop(mpmc_queue *q, uint64_t *value)` | `true` and writes `*value`; `false` if empty, `q` is unusable, or `value` is `NULL`. |

`capacity` must be a power of two in `[2, 2^24]` (16,777,216). An invalid capacity returns `NULL` without allocating.
`mpmc_create` also returns `NULL` if allocation fails or the target cannot perform a lock-free 16-byte compare-exchange. The queue is ready for concurrent use when the call returns.
It allocates `384 + 128 * capacity` bytes and touches every slot during initialization.

`mpmc_destroy` requires quiescence: no other thread may still be inside `mpmc_push` or `mpmc_pop`, and no later operation may use the handle. Destroying a queue in use is undefined behavior.

`mpmc_push` and `mpmc_pop` are non-blocking. `push` fails when the queue is full or its publication horizon (`2^63 - capacity`, not configurable and unreachable in practice) is reached.
`pop` leaves `*value` untouched when it returns `false`. Successful pushes are totally ordered, and values are popped in that order. The queue stores and returns one 64-bit word; it never dereferences the value.

For direct header-only use, include `mpmc.h` and compile normally; no `-lmpmc`
is needed. On x86-64 pass `-mcx16` (and `-latomic` on Linux if needed). Bazel
consumers use `//bindings/c:mpmc` and do not need that flag. The installed
include tree must contain `mpmc/detail/` because the header includes it.
Linking `libmpmc` is only needed for the exported C ABI (FFI, dynamic loading, or a deliberate out-of-line call).
The C++ `mpmc::queue` wrapper is declared in the same header and throws `std::invalid_argument` for a bad capacity and `std::runtime_error` for allocation or atomic-support failure.

## Shared-memory API

The channel is same-machine only; it is not a network transport and has no broker. A handle is an opaque `mpmc_shm *`.

| Function | Behavior |
|---|---|
| `mpmc_shm_connect(name, config, error)` | Create or attach; stores `OK` on success, `NULL` on failure with the status in `*error`. |
| `mpmc_shm_close(channel)` | Release a handle; no token or other call may use it concurrently. |
| `mpmc_shm_remove(name, error)` | Mark retirement and unlink when no process holds a live handle. |
| `mpmc_shm_recover(name, error)` | Explicit recovery for a creator that died after the witness but before the prefix commit. |
| `mpmc_shm_send(channel, data, len)` | Copy and publish; `NULL`/`0` is a valid empty message, `NULL` with nonzero `len` is `INVALID`. |
| `mpmc_shm_try_reserve(channel, &buffer, &capacity, &ticket)` | Reserve a slot; `buffer` is non-NULL, `capacity` is the slot size, `ticket` is single-use. |
| `mpmc_shm_publish(channel, &ticket, len)` | Publish `len <= slot_size`; consumes the ticket on accepted outcomes including `TOO_LARGE`/`EXHAUSTED`. |
| `mpmc_shm_cancel(channel, &ticket)` | Return a reservation without publishing; consumes a valid ticket. |
| `mpmc_shm_try_recv(channel, &message)` | Receive in publication order; `data` is non-NULL and immutable until release. |
| `mpmc_shm_release(channel, &message)` | Return a received slot; consumes the token, clears `owner`/`data` on success, and may leak the slot if recycling fails. |
| `mpmc_shm_capacity`, `mpmc_shm_slot_size`, `mpmc_shm_generation` | Slot count, slot size, and generation nonce; zero/zero nonce for `NULL`. |
| `mpmc_shm_kernel_abi`, `mpmc_shm_kernel_abi64`, `mpmc_shm_atomic_abi` | 32-bit versioned hash, full 64-bit hash, and this build's atomic-backend bitset; deterministic. |
| `mpmc_shm_strerror(status)` | Static text for every status, including unknown values; never `NULL`. |

`connect` validates the name, trust declaration, geometry, version, kernel ABI, and atomic backend. It creates the object when none exists and attaches to a compatible live one otherwise.
A different geometry or identity is `MISMATCH`; an incompatible version is `VERSION_MISMATCH`; an unauthenticated or foreign object fails closed with `CORRUPT` or `NAME_COLLISION`.
`remove` and `recover` store the same status they return through the optional `error` argument.

The caller must explicitly declare `MPMC_SHM_PEERS_SAME_UID`; the C++ wrapper spells this `mpmc::shm::peers::same_uid`, and the Rust API `Peers::SameUid`. `MPMC_SHM_PEERS_NONE` is not an opt-out: `connect` returns `TRUST_NOT_DECLARED`.
The same-UID contract is a precondition, not a runtime sandbox. Every attaching process must use this library's API, keep every slot byte initialized, and never forge a token or mutate channel metadata.
A malicious or protocol-breaking same-UID peer is outside the guarantee.

`send` fails with `NO_BUFFER` when no slot is free and `TOO_LARGE` when the payload exceeds the slot size. `try_reserve` returns `NO_BUFFER` for a full channel; its buffer may contain stale but initialized bytes, so a zero-copy producer must initialize every byte up to the length it publishes.
A too-large `publish` attempts to recycle the slot; if recycling fails, the slot leaks. `cancel`/`release` consume the ticket and can leak the slot when recycling fails.
`try_recv` returns `EMPTY` when nothing is available and leaves `message` unmodified on failure. A zero-length message has `len == 0` and a non-NULL `data` pointer.

The ABI getters are deterministic for a build and do not fail. Attach, reclaim, and remove compare the full `kernel_abi64`; a 32-bit collision cannot admit a different kernel or layout.
`mpmc_shm_kernel_abi` puts the scheme in the top four bits and the hash below. `mpmc_shm_atomic_abi` identifies the backend with one of `INPROCESS`, `X86_64_CMPXCHG16B`, `ARM64_LSE_CASPAL`, or `ARM64_BASELINE_LLSC` (`NONE` is zero), and an attacher requires its own bit in the creator's header.

| Type | Fields and use |
|---|---|
| `mpmc_shm_config` | `size`, `peers`, `slots`, `slot_size`; set `size = sizeof(cfg)` (larger is accepted). |
| `mpmc_shm_status` | Status enum; values below. |
| `mpmc_shm_peers` | `MPMC_SHM_PEERS_NONE`, `MPMC_SHM_PEERS_SAME_UID`. |
| `mpmc_shm_nonce` | `lo`, `hi`; generation identity. |
| `mpmc_shm_ticket` | `owner` (originating handle), `slot`; one writable reservation. |
| `mpmc_shm_message` | `owner` (originating handle), `slot`, `len`, `const uint8_t *data`; one received message. |

Names are 1..`MPMC_SHM_NAME_MAX` (200) bytes, with no `/` or NUL, and are not exactly `.` or `..`. The name is hashed into a POSIX shm name.
Scope is the pair (per-user anchor, shm mount), so peers must resolve the same anchor path bytes, the same anchor nonce, and the same mount; different path strings are different scopes.
Hash collisions fail closed rather than splitting a channel. Linux objects live in POSIX shared memory, normally `/dev/shm`; macOS backing-store exhaustion can surface as `SIGBUS`.

```c
#include "mpmc/shm.h"
#include <stdio.h>

int main(void) {
  mpmc_shm_config cfg = {.size = sizeof(cfg), .slots = 64, .slot_size = 64,
                         .peers = MPMC_SHM_PEERS_SAME_UID};
  mpmc_shm_status err;
  mpmc_shm *ch = mpmc_shm_connect("demo", &cfg, &err);
  if (!ch) return 1;
  if (mpmc_shm_send(ch, "hello", 5) != MPMC_SHM_OK) return 1;
  mpmc_shm_message msg;
  while (mpmc_shm_try_recv(ch, &msg) == MPMC_SHM_OK) {
    fwrite(msg.data, 1, (size_t)msg.len, stdout);
    mpmc_shm_release(ch, &msg);
  }
  mpmc_shm_close(ch);
  (void)mpmc_shm_remove("demo", NULL);
  return 0;
}
```

For zero-copy send, call `mpmc_shm_try_reserve`, write into the returned buffer, then pass the ticket to `mpmc_shm_publish`; call `mpmc_shm_cancel` instead if the reservation is not published. A reserved slot is not visible to consumers until publish succeeds.

## Lifetime and concurrency

**Queue.** Any number of threads may call `mpmc_push` and `mpmc_pop` concurrently, in any mix, without an external lock. A handle must outlive every operation on it, and `mpmc_destroy` requires that no thread is still inside a call.
Publish a new handle to other threads with a happens-before edge; do not share a partially initialized one. A popped value's ownership transfers to the caller.

**Tokens and exactly-once.** A `mpmc_shm_ticket` and a `mpmc_shm_message` are single-use tokens. `publish`, `cancel`, and `release` consume a valid current-process token; `publish` does so on every outcome it accepts, including `TOO_LARGE`, `EXHAUSTED`, and corrupt outcomes.
A wrong-owner, out-of-range, or fork-inherited token returns `INVALID`/`FORKED` without consuming the legitimate token. A stale in-range token cannot be authenticated or detected: exactly-once disposition is a C precondition.
Do not reuse a `mpmc_shm_message` that already owns a token: `try_recv` overwrites it and leaks the old slot; release it first.

**Close while holding a token.** C permits closing a handle with an outstanding ticket or message. The token is abandoned, its slot is a capacity leak for that generation, and the token must never be used again; using it after close is a use-after-free.
Do not call `mpmc_shm_close` concurrently with any other use of the same handle. The last clean close attempts to unlink; if cleanup cannot run, a later connect reclaims the object. The C++ wrapper is stricter and aborts on close with a live message.

**Remove.** `mpmc_shm_remove` marks the channel for retirement. If no process holds a live handle, it also unlinks the object.
If any holder exists, including the caller's own handle, it marks retirement, returns `MPMC_SHM_OK`, and leaves unlinking to the last close or a later connect. Removing a name with no object is `NOT_FOUND`; a foreign or unauthenticated object fails closed and is left in place.

After retirement, `send` and `try_reserve` return `REMOVED` at entry. A reservation admitted before retirement may still publish.
`try_recv` drains queued messages, then returns `REMOVED` after an empty pop, observed retirement, and one more empty pop. `REMOVED` is not a joint snapshot and is not terminal: a later receive may still observe a late publication. A final drain requires producer quiescence.

**Recover.** `mpmc_shm_recover` handles only a creator that died after writing its object-bound witness but before committing the ownership prefix.
It succeeds under the namespace and `.live` locks only when the object is owned by the effective user, the `.live` record is `CREATING` and names this channel, the witness matches the live nonce, anchor nonce, and public-name hash, and no prefix magic is present. It then unlinks the pre-prefix object.
A ready or authenticated generation is never touched; use `remove` for that. A missing object is `NOT_FOUND`, a live creator or holder is `BUSY`, and a missing, foreign, or mismatched witness is `MISMATCH` with the object left in place.
A crash before the witness, a replaced anchor or sidecar, or a lost witness requires manual cleanup. Do not cancel a thread inside connect/close/remove/recover; those cold paths hold locks across filesystem I/O.

**Fork.** Inherited handles and tokens are not usable in a child. Operations return `FORKED` and leak any inherited reservation.
After a multithreaded fork, the child must `exec` or `_exit` because only async-signal-safe functions are safe there; do not connect or close.
A single-threaded child may close the inherited handle (which only unmaps and closes inherited descriptors) and connect again. A stale-epoch close never releases a slot, performs last-close cleanup, or unlocks `.live`.

## Errors and limits

| Item | Rule |
|---|---|
| Queue capacity | Power of two in `[2, 2^24]`; one 64-bit payload per slot. |
| Queue memory | `384 + 128 * capacity` bytes; about 2 GiB at the maximum. |
| Channel slots | Power of two in `[2, 2^24]`; also the in-flight bound. |
| Slot size | `[1, 1 GiB]`; the payload must fit in one slot. |
| Payload length | `0..slot_size`; zero-length messages are valid. |
| Mapping cap | 64 GiB by default; `MPMC_SHM_MAX_BYTES` is a compile-time override. |
| Public name | 1..200 bytes; no `/` or NUL; not `.` or `..`. |
| Queue horizon | `2^63 - capacity`, not configurable; unreachable in practice. |

Neither API reports errors through `errno`. `mpmc_create` returns `NULL`; `mpmc_push`/`mpmc_pop` return `false`. The channel's status-returning calls return an `mpmc_shm_status`; `mpmc_shm_connect` returns `NULL` on failure, and `connect`, `remove`, and `recover` store the status through their optional `error` parameter.

| Status | Meaning | Status | Meaning |
|---|---|---|---|
| `OK` | Success. | `EMPTY` | No message now; retry. |
| `NO_BUFFER` | No free slot now; transient. | `TOO_LARGE` | Payload exceeds the slot size. |
| `EXHAUSTED` | Queue horizon reached; normally unreachable. | `REMOVED` | Retirement observed; sends stop, receives may drain. |
| `CORRUPT` | State, descriptor, object, or prefix is inconsistent. | `FORKED` | Inherited across `fork`; unusable in the child. |
| `INVALID` | Bad argument, null handle, wrong-owner, or token re-entry. | `INVALID_NAME` | Empty/too long, `/` or NUL, or `.`/`..`. |
| `INVALID_CONFIG` | Bad `size`, geometry, or peers value. | `TRUST_NOT_DECLARED` | `SAME_UID` was not declared. |
| `TIMEOUT` | Namespace or `.live` lock wait timed out. | `BUSY` | Creator or holder is busy; retry. |
| `MISMATCH` | Different geometry/identity, or failed authentication. | `VERSION_MISMATCH` | Incompatible version or ABI. |
| `PERMISSION` | Wrong owner or mode bits. | `IO` | I/O or mapping failure. |
| `UNSUPPORTED` | Required 16-byte atomics unavailable. | `NO_SPACE` | Backing store is full. |
| `NOT_FOUND` | No object for the name; removal is idempotent. | `NAME_COLLISION` | Hashed name belongs to a different scope. |

Each name is prefixed `MPMC_SHM_` in C.

`NO_BUFFER` and `EMPTY` are transient. `BUSY` and `TIMEOUT` are retryable cold-path results.
`TOO_LARGE`, `REMOVED` for sends, `CORRUPT`, `FORKED`, `INVALID`, `MISMATCH`, `VERSION_MISMATCH`, `PERMISSION`, and `IO` are not retryable as the same operation.
There is no blocking send or receive: spin, yield, or sleep and retry. A dead consumer leaks its received slot until the channel is reclaimed.

## Examples

Five runnable C examples are in `examples/c/`; each is also a Bazel test.

| Example | Shows |
|---|---|
| [`01_job_queue`](../../examples/c/01_job_queue.c) | Single-threaded FIFO, full/empty behavior, and ring wraparound. |
| [`02_worker_pool`](../../examples/c/02_worker_pool.c) | Two producers and three consumers on one queue. |
| [`03_ping_pong`](../../examples/c/03_ping_pong.c) | Two processes, two channels, fork, and reconnect. |
| [`04_zero_copy`](../../examples/c/04_zero_copy.c) | `try_reserve`/`publish`/`cancel` and in-place receive. |
| [`05_backpressure`](../../examples/c/05_backpressure.c) | `NO_BUFFER`, retry policy, and remove while a handle is live. |

Run one with `bazel run //examples/c:01_job_queue`, or see its output with `bazel test //examples/c:01_job_queue --test_output=all`. Examples 03–05 use the real per-user anchor (and `/dev/shm` on Linux), so they are tagged `no-sandbox`.

## Verification boundary

The Lean development proves the in-process queue in a sequentially consistent kernel-event model: the abstract FIFO/invariant, the cell protocol, the executable kernel IR, event composition, finite global runs, and real-invocation linearizability for finite schedules.
It also proves the shared-memory layout arithmetic and an abstract slot-ownership/FIFO protocol under sequential consistency. It does not prove the C text users compile.

CBMC checks selected production C functions: `mpmc_queue_bytes` over the full 64-bit capacity domain, `mpmc_shm_compute_layout` over the full 64-bit geometry domain, `mpmc_shm_validate_name` over the name-length domain, and bounded concrete runs of `mpmc_init_in_place` and the printed kernel's push/pop.
These are source-level checks with the stated bounds, not a proof of the library.

The C printer, compiler, in-process atomic lowering, the hand-written shared-memory atomic backend, weak-memory refinement, POSIX lifecycle and mapping behavior (connect/close/remove/recover, locks, `mmap`, `SIGBUS`, fork), and progress/lock-freedom are trusted or tested, not proved.
The shared-memory channel is therefore tested and audited, not verified. Do not describe it or this binding as "verified".

See the [verification boundary](../concepts/verification-boundary.md), the [proof document](../design/proof.md), and the [verification operations guide](../operations/verify.md) for the exact statements and gaps.
