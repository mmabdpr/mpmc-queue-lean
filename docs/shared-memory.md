# Shared-memory channel

`mpmc-lean` also provides a named, same-machine, multi-process channel. A
channel is a bounded MPMC FIFO of fixed-size slots. Producers and consumers are
ordinary processes; there is no broker, daemon, socket, or helper thread. A
handle can both send and receive.

- **Zero-copy receive.** `try_recv` returns a message that reads the payload in
  place from shared memory; releasing the message returns its slot.
- **Optional zero-copy send.** `try_reserve`/`publish`/`cancel` (C and C++) and
  `send_with` (Rust) write directly into a reserved slot. `send`/`try_send`
  copies once.
- **Fixed-size slots.** A channel is configured for one maximum payload size.
  Use separate channels for different size classes.
- **Non-blocking hot path.** Send, reserve, publish, cancel, receive, and
  release do not allocate, take a lock, block on another process, or make an
  explicit syscall. Page faults and user callbacks are outside that statement.
- **No broker.** Every participant maps the same object and runs the same
  generated queue kernel.

The design and rationale are in
[`shared-memory-design.md`](shared-memory-design.md). This page is the user
guide: API shape, rules, lifecycle, and expectations.

## Status and proof boundary

The shared-memory layer is **tested and audited, not proved**. Do not describe
the IPC layer as "verified".

- The queue kernel is Lean-checked within its existing finite
  sequentially-consistent kernel-event scope.
- `Mpmc/ShmLayout.lean` proves the layout arithmetic, and `Mpmc/Shm.lean`
  proves an abstract slot-ownership/FIFO protocol under sequential consistency.
- The C channel core, layout arithmetic in C, OS mapping, cold-path lifecycle,
  init races, weak-memory refinement, 16-byte atomic lowering, cross-process
  coherence, and lock-freedom are validated by audits, tests, and fuzzing but
  are not proved.

See [`proof.md`](proof.md) section 9 and the trusted computing base for the
exact statements and gaps.

## Quick start

### C

`mpmc/shm.h` is a C11 header; the implementation is in `src/mpmc_shm.c` and is
linked from `libmpmc` (unlike the in-process queue, it is not header-only).

```c
#include "mpmc/shm.h"

#include <stdio.h>

int main(void) {
  mpmc_shm_config cfg = {
      .size = sizeof(cfg),
      .slots = 4096,
      .slot_size = 64,
      .peers = MPMC_SHM_PEERS_SAME_UID,
  };
  mpmc_shm_status err = MPMC_SHM_OK;
  mpmc_shm *ch = mpmc_shm_connect("feed", &cfg, &err);
  if (ch == NULL) {
    fprintf(stderr, "connect: %s\n", mpmc_shm_strerror(err));
    return 1;
  }

  if (mpmc_shm_send(ch, "hello", 5) != MPMC_SHM_OK) {
    fprintf(stderr, "send failed\n");
  }

  mpmc_shm_message msg;
  while (mpmc_shm_try_recv(ch, &msg) == MPMC_SHM_OK) {
    /* Read msg.data[0..msg.len) in place. */
    fwrite(msg.data, 1, (size_t)msg.len, stdout);
    mpmc_shm_release(ch, &msg);
  }
  fputc('\n', stdout);

  mpmc_shm_close(ch);
  (void)mpmc_shm_remove("feed", NULL);
  return 0;
}
```

### C++

`mpmc/shm.hpp` is a header-only C++17 RAII wrapper over the C API. It still
requires the C implementation, so link `libmpmc`.

```cpp
#include "mpmc/shm.hpp"

#include <cstdio>

int main() {
  auto ch = mpmc::shm::channel::connect(
      "feed", {4096, 64, mpmc::shm::peers::same_uid});

  if (ch.try_send("hello", 5) != mpmc::shm::status::ok) {
    std::fprintf(stderr, "send failed\n");
  }

  for (;;) {
    mpmc::shm::message msg;
    mpmc::shm::status st = ch.try_recv(msg);
    if (st == mpmc::shm::status::empty ||
        st == mpmc::shm::status::removed) {
      break;
    }
    if (st != mpmc::shm::status::ok) {
      std::fprintf(stderr, "receive: %s\n", mpmc::shm::strerror(st));
      break;
    }
    std::fwrite(msg.data(), 1, static_cast<std::size_t>(msg.size()), stdout);
  }
  std::fputc('\n', stdout);
  return 0;
}
```

`connect` throws `mpmc::shm::error` (a `std::runtime_error` carrying a
`status`) on failure. The non-blocking operations return `status` and do not
throw. A channel and a message are move-only; a message releases its slot in
its destructor. Do not call `try_recv(out)` while `out` already owns a message;
that returns `status::invalid` without modifying `out`.

### Rust

The safe wrapper is `mpmc_lean::shm`. It calls the same C library; the crate's
build script compiles `src/mpmc_shm.c`.

```rust
use mpmc_lean::shm::{Channel, Config, Peers};

fn main() -> Result<(), Box<dyn std::error::Error>> {
    let config = Config::new(4096, 64)?.trust_peers(Peers::SameUid);
    let channel = Channel::connect("feed", config)?;

    channel.try_send(b"hello")?;

    let message = channel.try_recv()?.expect("one message");
    assert_eq!(&*message, b"hello");
    drop(message); // returns the slot to the free queue

    Channel::remove("feed")?;
    Ok(())
}
```

`Config::new` validates the geometry. If the process cannot register the
fork-epoch handler, `connect` fails closed with `UNSUPPORTED` rather than
handing out a handle that cannot detect fork. `trust_peers(Peers::SameUid)` is
required; without it `connect` returns `ConnectError::TrustNotDeclared`. A
`Channel` is `Send + Sync` and not `Clone`; share it with `Arc`. `Message`
borrows the channel and releases on `Drop`.

## Configuration and limits

| Parameter | Rule |
|---|---|
| Slots | Power of two in `[2, 2^24]` (16,777,216). |
| Slot size | `[1, 1 GiB]`; the payload must fit in one slot. |
| Mapping cap | Complete mapping at most 64 GiB by default. The C header accepts a compile-time `MPMC_SHM_MAX_BYTES` override; the Rust configuration uses the 64 GiB default. |
| Public name | 1..200 bytes, no `/` or NUL, and not `.` or `..`. |
| Payload length | `0..=slot_size`; zero-length messages are valid. |

The channel is a fixed pool: at most `slots` messages can be in flight
(reserved, queued, or received) at once. The slot count is also the
backpressure bound. The mapping includes a header, slots, two queue instances,
and guard space; a 4096-slot 4 KiB pool is about 16 MiB plus metadata. Choose
the geometry from the largest payload and the required in-flight depth, not
from average throughput.

All slot bytes must stay **initialized** for the channel lifetime. A C or C++
producer must not copy indeterminate bytes or leave an uninitialized tail in a
reserved slot. A zero-copy sender sees stale but initialized bytes. Rust's
`send_with` exposes the whole slot as `&mut [u8]`, so it relies on this rule.
New shared memory is zeroed.

The public name is hashed into an internal POSIX shm name. Channel scope is the
pair (persistent anchor, shm mount). Peers must resolve the same anchor path
bytes, the same anchor nonce (the same anchor file), and the same shm mount;
two processes that reach the same anchor through different path strings
compute different names and are separate scopes. Deployments that need one
global name must provide a common anchor path, anchor file, and mount. Hash
collisions are resolved by the exact ownership prefix and fail closed rather
than splitting a channel.

## Trust contract

The object is created mode `0600`. Attach verifies that the object and its
sidecars are owned by the effective user and have no group/other permission
bits. Other users cannot join.

Within one user, the API relies on a **protocol-conforming same-UID peer
contract**:

> Every process that can attach uses this library's API, never writes a
> published payload or a live reservation, never forges a token, and never
> mutates channel metadata. All slot bytes remain initialized for the channel
> lifetime.

A malicious or protocol-breaking same-UID process is **outside** the safety
and Rust-soundness guarantee. It can make the channel return wrong bytes,
corrupt a queue, or trigger `SIGBUS`. C and C++ token exactly-once rules are
preconditions, not runtime-checked properties. The Rust `connect` call is safe
only under this contract; the declaration is deliberately visible at the call
site.

## Tokens and exactly-once

A reservation (`mpmc_shm_ticket`) and a received message (`mpmc_shm_message`)
are single-use tokens.

- `publish` consumes a valid current-process ticket on every outcome it
  accepts, including `TOO_LARGE`, `EXHAUSTED`, and corrupt outcomes.  A
  wrong-owner, out-of-range, or fork-inherited ticket returns
  `INVALID`/`FORKED` without consuming the legitimate token.
- `cancel` and `release` consume a valid current-process token before
  recycling, even if recycling fails.
- Received `data` points at immutable published bytes; a C producer must leave
  every slot byte initialized.
- A stale in-range token cannot be authenticated; exactly-once disposition is
  a caller precondition.
- C permits closing a handle with an outstanding token: the token is
  abandoned, its slot leaks for that generation, and it must never be used
  again.  Using an abandoned token after `close` is a C use-after-free.
  Concurrent `close` with another use of the same handle is also a C
  precondition violation.  The C++ wrapper is stricter: it aborts on close
  with a live message in every build.
- In the C# sessions, parent-channel disposal abandons a Held token unless
  cleanup is explicitly triggered while an operation/callback still holds a
  lease (a session `Dispose` request, a failed acquisition, or a callback
  exception).  A lease by itself is not a cleanup guarantee: a callback that
  returns normally without a session `Dispose` request leaves the token Held,
  and it leaks when the channel closes.  New operations after logical
  disposal are rejected.
- `publish` on `TOO_LARGE` or `EXHAUSTED`, and `cancel`/`release` on an
  exhausted free queue, attempt to recycle the slot. If recycling fails, the
  slot leaks.

In Rust, the borrow checker prevents closing a channel while a `Message` is
usable, and `send_with` uses a drop guard that cancels on panic. `mem::forget`
on a message ends the borrow without releasing the slot: that is safe and
leaks one slot until the channel is closed. The C close path tolerates
abandoned tokens.

## Lifecycle

**Connect** creates the object when none exists and attaches to a compatible
live one otherwise. It validates the name, trust declaration, geometry, ABI,
kernel ABI, and atomic backend. Attaching with a different geometry or identity
returns `MISMATCH`; an incompatible version returns `VERSION_MISMATCH`.

**Close** (`mpmc_shm_close`, the `mpmc::shm::channel` destructor,
`Channel::drop`) releases the handle. The last clean close attempts to unlink
the object with a bounded, non-blocking namespace-lock attempt; if cleanup
cannot run, it returns without error and the next `connect` reclaims the
object. `close` never hangs or panics.

**Remove** (`mpmc_shm_remove`, `mpmc::shm::channel::remove`,
`Channel::remove`) marks the channel for retirement. If no process holds a live
handle, it also unlinks the object. If any holder exists, including the
caller's own handle, it only sets the retirement flag and returns success; the
last close or a later connect finishes cleanup. Removing a name with no object
is `NOT_FOUND` in C and C++, and is treated as success by the Rust wrapper.

After retirement:

- `try_send` and `try_reserve` return `REMOVED` at entry.
- A reservation admitted before retirement may still publish.
- `try_recv` drains queued messages, then returns `REMOVED` after an empty pop
  followed by observing retirement. It then makes one more pop attempt; a
  message found by that attempt is returned instead of the error.
- `REMOVED` is therefore **two observations, not a joint snapshot and not
  terminal**. A final drain requires producer quiescence. Subsequent receives
  may still observe a late publication.

**Crash and reclaim.** A killed process can leak capacity and lose an
in-flight message; it cannot corrupt a cell or wedge the queue kernel. While a
peer remains live, leaked slots are not reclaimed. After the last participant
exits, the next `connect` reclaims the stale channel when the persistent anchor
nonce, `.live` nonce, and frozen ownership prefix authenticate.

**Pre-prefix recovery.** A creator that dies after `shm_open` but before
committing the ownership prefix leaves an unauthenticated object. Creation
writes a 64-byte object-bound witness in the reserved first page at offset
1024 immediately after the single `ftruncate` and the Linux prefix-page
reservation; it contains the `.live` nonce, anchor nonce, public-name hash, and
a checksum.  It sits after the prefix and header struct, so committing the
prefix cannot destroy it. Automatic reclaim deliberately fails closed there. Stop all
participants and call `mpmc_shm_recover(name)` / `Channel::recover(name)`:
under the namespace and `.live` locks it unlinks only an object owned by the
effective user whose `.live` record is `CREATING`, whose witness matches that
nonce, anchor, and name hash, and which has no ownership prefix. A missing,
foreign, or mismatched witness is never unlinked. It never touches a
ready/authenticated generation (use `remove` for that). A crash before the
witness, a replaced anchor or sidecar, or a lost witness still requires
manual cleanup; do not delete a sidecar while a channel using it is live.

**Thread cancellation.** Do not cancel a thread inside `connect`, `attach`,
`close`, `remove`, `recover`, or a last-close cleanup.  Those cold paths hold
namespace/`.live` locks across filesystem I/O; POSIX releases the descriptors
and `flock`s when a canceled thread exits, but the library's rollback/unlink
steps do not run.  The result can be an uncommitted object and a diagnostic
`.live` record, which `mpmc_shm_recover` may recover after the exact object
witness, or which may require manual cleanup.  The hot path (`send`,
`try_send`, `try_recv`, `release`, `cancel`) is not a cancellation point and
must not be canceled mid-operation.

**Fork.** Inherited handles and tokens are not usable in a child. Operations
return `FORKED`/`status::forked`/`Error::Forked` and leak any inherited
reservation. After a multithreaded fork the child must `exec` or `_exit` (only
async-signal-safe functions are safe there), so it must not connect or close.
A single-threaded child may instead close the inherited handle (which only
unmaps and closes inherited descriptors) and connect again. The child must not pin inherited locks. A stale-epoch close
never releases a slot, performs last-close cleanup, or unlocks `.live`.

## Performance expectations

- Receive is zero-copy: the consumer reads the payload in the mapping while it
  holds the message.
- `send`/`try_send` copies once. `try_reserve` + `publish` and Rust
  `send_with` avoid that copy; the producer writes directly into the slot.
- No locks, allocations, or explicit syscalls on the hot path. The atomic cell
  operations are the cost; first touches of payload pages fault.
- No waiting: there is no blocking send or receive. The caller spins or yields
  and retries `NO_BUFFER`, `EMPTY`, or a transient `BUSY`.
- The in-flight bound is the slot count, not a byte count. A small-slot channel
  with many in-flight messages can consume more metadata and cache than a
  large-slot channel with few messages.
- Guidance: use 64 B for small control messages, 4 KiB for page-sized
  records, and 1 MiB for bulk transfers. Slots must hold the whole payload;
  size the pool to the producer/consumer imbalance you need to absorb.
- No shared-memory channel benchmark result is included in this release. The
  multi-process harness is `bench/shm/shm_bench.cpp`; the preregistered
  comparison protocol is in
  [`shared-memory-design.md`](shared-memory-design.md) sections 3 and 12. Do
  not claim a win against another system without a tracked, preregistered run.

The design is lock-free in the same sense as the in-process kernel, but no
machine-checked lock-freedom or liveness theorem is claimed. A thread that is
never scheduled is not guaranteed to complete.

## Sizing and backpressure

There is no blocking API. The expected pattern is:

```c
#include <sched.h>

static int send_spinning(mpmc_shm *ch, const void *data, uint64_t len) {
  for (;;) {
    mpmc_shm_status st = mpmc_shm_send(ch, data, len);
    if (st == MPMC_SHM_OK) return 0;
    if (st != MPMC_SHM_NO_BUFFER) {
      /* TOO_LARGE, REMOVED, CORRUPT, FORKED, ... are not retryable. */
      return 1;
    }
    sched_yield(); /* or spin, then yield */
  }
}
```

Rust has the same shape:

```rust
use mpmc_lean::shm::{Channel, TrySendError};

fn send_spinning(channel: &Channel, payload: &[u8]) -> Result<(), TrySendError> {
    loop {
        match channel.try_send(payload) {
            Ok(()) => return Ok(()),
            Err(TrySendError::NoBuffer) => std::hint::spin_loop(),
            Err(error) => return Err(error),
        }
    }
}
```

`NO_BUFFER`/`NoBuffer` is transient and retryable. `EXHAUSTED` is a per-queue
publication horizon; production horizons are `2^63 - capacity`, so it is
unreachable in practice and is exposed for tests and defensive handling. A
`REMOVED` drain needs producer quiescence. A dead consumer leaks its received
slot until the channel is reclaimed.

## Platform support

| Target | Shared-memory channel |
|---|---|
| Linux x86-64, Clang | Supported and tested. Inline `lock cmpxchg16b` backend. |
| Linux x86-64, GCC | Supported and tested. Same inline backend; no libatomic on the shm path. |
| Linux aarch64, Clang | Supported. LSE builds use `caspal`; baseline builds use `ldaxp`/`stlxp`. |
| macOS arm64, Apple Clang | Supported and tested. |
| Linux aarch64, GCC | **Rejected** at compile time. GCC's outlined/out-of-line atomics and runtime LSE dispatch are not accepted for shared memory. Use `CC=clang`. |
| Windows, 32-bit, big-endian, unaudited atomics | Unsupported. |

On x86-64 the create/attach path gates CX16 (`cmpxchg16b`). On arm64 it gates
LSE when the build uses LSE. Mappings must be writable because the 16-byte cell
load is a read-modify-write operation on some backends.

**Baseline arm64 is experimental.** The non-LSE backend cannot claim
lock-freedom yet. The marker-only pre-check and the split marker/payload read
lemma that would license it are not implemented or proved. Two producers can
invalidate each other's `stlxp` reservation, and payload stores can share an
exclusive-reservation granule with queue cells. A passing stress test does not
rule out the livelock schedule. LSE builds do not have this qualification.

Functional baseline validation was run under QEMU TCG on an emulated
`cortex-a72` (ARMv8.0, no `atomics`/LSE in `/proc/cpuinfo`), Ubuntu 24.04.5,
Clang 18.1.3, and glibc 2.39: the 31 CTest cases and the full Rust suite
(9 in-process + 14 shared-memory tests, one ignored cross-process entry point)
passed in debug and release. This is functional instruction-path evidence, not
bare-metal timing or progress evidence; the livelock qualification above
stands.

**Linux `/dev/shm`.** On Linux the object lives in POSIX shared memory, normally
`/dev/shm`. Creation uses `posix_fallocate` for the prefix page before mapping,
so a full tmpfs returns `NO_SPACE`/`NoSpace` with rollback instead of
`SIGBUS`.

**macOS backing store.** macOS POSIX shm is not `/dev/shm`; the mapping is
sparse, and exhausting the backing store can raise `SIGBUS` on first touch of a
page (including a prefix-page touch). A truncated or shrunken object can
`SIGBUS` for the same reason. This is a documented failure mode outside the
protocol-conforming contract.

## Security

- Object and sidecars are mode `0600`; the directory is `0700`.
- Attach checks the effective-UID owner and rejects group/other permission
  bits. Other users cannot create a channel with a name you will later attach
  to.
- Only same-UID peers are supported. A malicious same-UID process, debugger,
  or buggy C peer is outside the guarantee; mode and owner checks are not a
  sandbox against it.
- The persistent coordination anchor is per-user:
  `$HOME/.mpmc/anchor` on Linux and
  `$HOME/Library/Application Support/mpmc/anchor` on macOS, with the home
  directory resolved from the effective UID. A non-local (network) anchor
  filesystem fails closed.
- `.live`/lock sidecars live beside the anchor. v1 does not sweep them; the
  names include the boot identity, so a reboot (or `remove` of an arbitrary
  name) can leave small sidecar files beside the anchor. They are inert and
  can be removed manually when no channel uses them.
- Recovery after a post-witness, pre-prefix creator death uses the explicit
  `mpmc_shm_recover`/`Channel::recover` call; it never unlinks an
  authenticated generation. A replaced anchor or `.live` sidecar still
  requires manual cleanup. The library never unlinks an object it cannot
  authenticate.
