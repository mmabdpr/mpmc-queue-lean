<!--
SPDX-FileCopyrightText: 2026 Mohammad Mahdi Abdollahpour
SPDX-License-Identifier: CPAL-1.0
-->

# Rust binding

The safe Rust binding for the same C queue and shared-memory channel. It
compiles the production C sources; it is not a second implementation.

|         |                                                                                                  |
| ------- | ------------------------------------------------------------------------------------------------ |
| Queue   | `mpmc_lean::Queue`, a bounded MPMC FIFO of `u64`.                                                |
| Channel | `mpmc_lean::shm::Channel`, a named same-machine channel of fixed-size slots.                     |
| Install | Cargo package `mpmc-lean`; Bazel target `//bindings/rust:mpmc_lean`.                             |
| Proof   | Lean checks the SC kernel core; CBMC checks selected C. The Rust wrapper is audited, not proved. |

## Overview

`Queue::new`, `capacity`, `push`, and `pop` are the queue API. `push` and `pop`
take `&self`, so one queue can be shared with `Arc`. A call may retry after
losing a race; the design is lock-free but not wait-free.

The `shm` module exposes `Config`, `Peers`, `Channel`, and `Message`. Zero-copy
send uses `send_with`; zero-copy receive returns a borrowed `Message`.
`Message` releases its slot on drop, and `Message::release()` reports a recycle
failure explicitly.

Bazel builds the repository; Cargo remains the crates.io packaging and MSRV
path. Both compile the local C sources.

## Requirements and installation

Rust 1.74 or newer (MSRV, edition 2021), a GCC or Clang C11 compiler, and
pthreads. The target must provide lock-free 16-byte compare-exchange.

| Target       | Toolchain                                                                           |
| ------------ | ----------------------------------------------------------------------------------- |
| Linux x86-64 | GCC or Clang with CX16; CI covers both.                                             |
| Linux arm64  | Clang only. Baseline non-LSE shared memory is supported with no lock-freedom claim. |
| macOS arm64  | Apple Clang; arm64 is CI-covered. macOS x86-64 is accepted but not CI-covered.      |
| Other        | Windows/MSVC and non-x86-64/aarch64 targets are rejected.                           |

From the repository root:

```sh
bazel test -c opt //bindings/rust/...
```

From `bindings/rust`:

```sh
cargo test
```

`build.rs` compiles `mpmc.c` and `mpmc_shm.c` from `bindings/c`, or from staged
`native/` sources in the packaged crate. It adds `-mcx16` and links `libatomic`
for GCC on Linux x86-64.

## Quick start

Queue:

```rust
use mpmc_lean::Queue;

fn main() -> Result<(), Box<dyn std::error::Error>> {
    let queue = Queue::new(4)?;
    queue.push(10)?;
    assert_eq!(queue.pop(), Some(10));
    assert_eq!(queue.pop(), None);
    Ok(())
}
```

Channel:

```rust
use mpmc_lean::shm::{Channel, Config, Peers};

fn main() -> Result<(), Box<dyn std::error::Error>> {
    let config = Config::new(4096, 64)?.trust_peers(Peers::SameUid);
    let channel = Channel::connect("quick-start-feed", config)?;
    channel.try_send(b"hello")?;

    let message = channel.try_recv()?.expect("one message");
    assert_eq!(&*message, b"hello");
    Channel::remove("quick-start-feed")?;
    Ok(())
}
```

Channel names are namespace-wide. Real programs should include a PID, time, or
other unique component.

### Fluent consumers

`Channel::consume()` returns a lazy `Consume<'a>` recipe. A terminal reads each
message in place through a callback-scoped `&[u8]`; rejected messages are
released and are unavailable to other consumers.

```rust
use std::ops::ControlFlow;

let outcome = channel
    .consume()
    .keep_if(|bytes: &[u8]| !bytes.is_empty())
    .take(10)
    .try_for_each(|bytes: &[u8]| {
        consume(bytes);
        ControlFlow::<()>::Continue(())
    })?;
```

```rust
use mpmc_lean::shm::Disposition;

let outcome = channel
    .consume()
    .take(10)
    .timeout(std::time::Duration::from_millis(250))
    .try_for_each_disposition(|bytes: &[u8]| {
        if handle(bytes) { Disposition::Ack } else { Disposition::Requeue }
    })?;
```

`Disposition::{Ack, AckAndStop, Requeue}` adds a zero-copy retry terminal. A
successful requeue returns `DrainStatus::Requeued` and appends a new tail
publication event; a failed requeue returns `DrainError::Requeue` with a
`DrainSnapshot` of the counters reached before the failure and is never retried
as a release. `RequeueError` distinguishes exhausted, corrupt, invalid, forked,
and unexpected native outcomes. `deadline(Instant)` and `timeout(Duration)` add cooperative
attempt-boundary deadlines; `DrainStatus::TimedOut` is a normal observation.
`take` counts matches, `attempt_budget` bounds scans, and `stop_flag` checks a
shared `AtomicBool` between attempts. `try_for_each` is non-blocking;
`for_each` blocks with yield/backoff. `DrainOutcome` reports attempts, receives,
matches, releases, take satisfaction, and the `ControlFlow::Break` value;
`DrainError` distinguishes receive, release, requeue, and combined
stop/release failure.
`Channel::recycle_failures()` counts failed native recycles and requeues,
including a failure observed while a panic unwinds. The disposition terminals
return `DispositionOutcome`, which adds successful `requeues`; on a normal
return, receives equal releases plus requeues. Requeue is a cooperative retry,
not crash recovery or exactly-once. The callback's higher-ranked lifetime
prevents retaining the slice in safe code. Safe code can still call `as_ptr()`
to obtain a raw address, but dereferencing it requires `unsafe`; that is the
explicit boundary, not a compiler-enforced non-escape of the address. `Message`
remains the explicit manual zero-copy API. See
[the fluent design](../design/fluent-api.md) and [cooperative
disposition](../design/disposition.md).

## Queue API

| Item                   | Behavior                                 |
| ---------------------- | ---------------------------------------- |
| `Queue::new(capacity)` | Power-of-two capacity in `[2, 2^24]`.    |
| `capacity()`           | Fixed slot count.                        |
| `push(value)`          | `Err(PushError::Full)` if not published. |
| `pop()`                | `Some(value)` or `None`.                 |

`Queue::new` returns `InvalidCapacity` before calling C. `Unavailable` means
allocation failed or lock-free 16-byte atomics are unavailable. The queue
allocates about `384 + 128 * capacity` bytes.

Values are FIFO; ownership of a popped value transfers to the caller. The queue
never dereferences the payload. `Queue` is `Send + Sync`, not `Clone`, and is
shared with `Arc`; `push` and `pop` take `&self`. Dropping requires quiescence;
Rust's borrow rules enforce that for safe uses.

## Shared-memory API

`shm` is a named, same-machine channel of fixed-size byte slots. It is not a
network transport, and a name is not a filesystem path.

### Configuration and trust

`Config::new(slots, slot_size)` requires a power-of-two slot count in
`[2, 2^24]`, slot size in `[1, 1 GiB]`, and a mapping within the 64 GiB default
and `i64::MAX`. `trust_peers(Peers::SameUid)` declares the required contract;
`SameUid` is the only v1 mode. An undeclared config fails with
`TrustNotDeclared`. `Config` is `Clone` but not `Copy`; `Channel::connect`
takes it by value, so clone it when one configuration is reused.

The contract: every process that can attach is protocol-conforming. It uses this
API, never writes a published payload or live reservation, never forges a token,
never mutates metadata, and keeps every slot byte initialized. Mode `0600` and
the ownership check keep other users out.

Names are 1..200 bytes, contain no `/` or NUL, and are neither `.` nor `..`.
`connect` creates or attaches; another geometry or identity gives `Mismatch`,
an incompatible version gives `VersionMismatch`, and a creation name collision
gives `NameCollision` (not proof of another scope).

### Lifecycle

`Channel::connect(name, config)` returns one bidirectional handle.
`Channel::remove(name)` retires it; with no live handle it also unlinks. New
sends return `Removed` at entry, while an earlier reservation may still publish.
`try_recv` drains queued messages before returning `Removed`; that is
nonterminal, and a final drain needs publisher and requeuer quiescence. Removing a missing
name is success.

`Channel::remove_if_generation(name, generation)` retires only the named
generation; a stale supervisor gets `Mismatch` and leaves a replacement
untouched. Unlike C/C++/C#, a missing name is `Ok(())` in Rust, matching
`Channel::remove`. `atomic_backend()` reports the compiled backend after the runtime CPU
gate; it is an observation, not a progress theorem.

`Channel::recover(name)` handles a creator that died after creating the object
but before committing its ownership prefix. It requires the effective user's
object, a `.live` record that is `CREATING` for this channel, matching
live/anchor nonces and name hash, and no prefix. It never touches a ready or
authenticated channel; use `remove`. A missing, foreign, or mismatched witness
fails closed.

### Send and receive

| Call                        | Behavior                                                                                      |
| --------------------------- | --------------------------------------------------------------------------------------------- |
| `try_send(&[u8])`           | Copy once. Empty is valid; over `slot_size` is `TooLarge`; no slot is `NoBuffer`.             |
| `send_with(f)`              | `f(&mut [u8]) -> (usize, T)` writes into the slot and returns the prefix length and a result. |
| `try_recv()`                | `Ok(None)` when empty, or `Ok(Some(Message))`.                                                |
| `Message::requeue()`        | Consume the token and append the same descriptor as a new tail event; no payload copy.        |
| `capacity()`, `slot_size()` | Geometry.                                                                                     |
| `generation()`              | 128-bit nonce; informational.                                                                 |

`send_with` gets the whole slot, may read stale initialized bytes, and returns
the prefix length. The higher-ranked borrow prevents escape. A length over
`slot_size` returns `TooLarge`; zero publishes an empty message. A panic
cancels through a drop guard, so no partial message is published. The safe API
hides raw tickets: it calls `try_reserve`, then `publish`, and the guard calls
`cancel` on unwind.

`Message` is move-only, dereferences to `[u8]`, and reads in place. Dropping it
calls C `release`, but `Drop` cannot return the status: a failed recycle leaks
the slot for that generation and is not reported. `Message::release(self)`
performs the same consuming release and returns `Result<(), ReleaseError>`;
use it when a failed recycle must fail the caller, as the large-object example
does on every chunk. `Message::requeue(self)` consumes the wrapper and returns
`Result<(), RequeueError>`; it is never retried as a release. A definite slot
leak is limited to accepted `Exhausted`/`Corrupt`; `Invalid`/`Forked` are
rejected without consuming the native token, and `Other` leaves consumption
unknown. A consumer that dies before requeue loses its message; this is not
crash recovery. There is no `recv_with` callback; `to_vec()` is the copy-out
option. A defensive bad descriptor returns `Corrupt` and leaks the popped
slot.

## Lifetime and concurrency

- `Channel` is `Send + Sync`; all operations take `&self`. It is not `Clone`;
  connect again for an independent lifetime, or share with `Arc`.
- `Message<'a>` borrows its channel, so the mapping cannot be released while it
  is usable. It owns one receive token and releases it on drop.
- `mem::forget(message)` is safe: the borrow ends, the slot leaks until the
  channel closes, and `NoBuffer` may arrive earlier.
- Dropping a `Channel` closes it; the last clean close tries to unlink.
- `send_with` owns its reservation and publishes or cancels exactly once.
- After `fork`, inherited handles are unusable: operations report `Forked`, and
  an inherited reservation leaks. A multithreaded child must `exec` or `_exit`;
  a single-threaded child may close and reconnect.

## Errors and limits

All error types are `#[non_exhaustive]`, implement `Display` and `Error`, and
derive `Debug`, `Clone`, `Copy`, `PartialEq`, and `Eq`.

| Type           | Variants                                                                                                                                                                       |
| -------------- | ------------------------------------------------------------------------------------------------------------------------------------------------------------------------------ |
| `CreateError`  | `InvalidCapacity(usize)`, `Unavailable`                                                                                                                                        |
| `PushError`    | `Full`                                                                                                                                                                         |
| `ConfigError`  | `InvalidSlots(u64)`, `InvalidSlotSize(u64)`, `MappingTooLarge`                                                                                                                 |
| `ConnectError` | `InvalidName`, `InvalidConfig`, `TrustNotDeclared`, `Timeout`, `Busy`, `Mismatch`, `VersionMismatch`, `Permission`, `Io`, `Unsupported`, `NoSpace`, `Corrupt`, `NameCollision` |
| `TrySendError` | `NoBuffer`, `TooLarge`, `Exhausted`, `Removed`, `Corrupt`, `Forked`                                                                                                            |
| `TryRecvError` | `Exhausted`, `Removed`, `Corrupt`, `Forked`                                                                                                                                    |
| `RemoveError`  | `InvalidName`, `Timeout`, `Busy`, `Mismatch`, `VersionMismatch`, `Permission`, `Io`, `Unsupported`, `NoSpace`, `Corrupt`, `NameCollision`                                      |

C statuses are mapped: `EMPTY` becomes `Ok(None)`; `NOT_FOUND` is success for
`remove`/`recover`; unexpected statuses fold into `Corrupt` or `Io`.
`NoBuffer` is transient; `Exhausted` is an unreachable horizon. There is no
blocking API.

Limits: queue capacity `[2, 2^24]`; channel slots `[2, 2^24]`; slot size
`[1, 1 GiB]`; mapping at most 64 GiB by default; names at most 200 bytes.
Fixed-size slots are not a general allocator.

## Examples

Six Bazel examples under `examples/rust/`: `01_job_queue`, `02_worker_pool`,
`03_ping_pong`, `04_zero_copy`, `05_backpressure`, and `06_large_object`. Run one with
`bazel run //examples/rust:01_job_queue`. Examples 03–06 use system shared
memory and are `no-sandbox`.

## Verification boundary

Lean proves the sequentially consistent kernel-event core: cell protocol, stage
simulation, finite global runs, FIFO, real invocation/response positions, and
caller-visible outputs. The full statement and TCB are in
[`../design/proof.md`](../design/proof.md).

The printer, compiler, 16-byte atomic lowering, weak memory, allocation, POSIX
lifecycle, progress, and this Rust wrapper are tested and audited, not proved.
CBMC checks selected C functions over stated bounds, not this wrapper. The
shared-memory channel is tested and audited; do not call it verified. See
[the verification boundary](../concepts/verification-boundary.md).
