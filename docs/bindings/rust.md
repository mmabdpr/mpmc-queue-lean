# Rust

## Overview

`mpmc-lean` is the safe Rust binding for mpmc-lean, a bounded MPMC queue
whose kernel is modeled in Lean 4 and generated into C. It compiles the same
generated C kernel as the C and C++ APIs and is not a second implementation.

It exposes `mpmc_lean::Queue`, an in-process FIFO of `u64` values, and
`mpmc_lean::shm`, named same-machine channels for ordinary processes with
fixed-size byte slots. `push`, `pop`, `try_send`, `send_with`, and `try_recv`
are non-blocking and do not allocate. With lock-free 16-byte atomics, `Queue`
takes no lock or syscall; the channel has no broker, daemon, socket, or helper
thread.

Bazel builds the repository; Cargo remains the crates.io packaging and MSRV
path. Both compile the local C sources and need no installed native library.

## Requirements and installation

Rust 1.74 or newer (MSRV, edition 2021), a GCC or Clang C11 compiler, and
pthreads are required. The target must provide lock-free 16-byte
compare-exchange; x86-64 needs CX16, and GCC on Linux x86-64 links `libatomic`.

| Target | Toolchain |
|---|---|
| Linux x86-64 | GCC or Clang with CX16; CI-covered with both. |
| Linux arm64 | Clang only; GCC is rejected. Baseline (non-LSE) LDXP/STXP is experimental for shared memory with no lock-freedom claim; CI uses LSE. |
| macOS | Apple Clang; arm64 is CI-covered, x86-64 is accepted but not CI-covered. |
| Other | Windows/MSVC and non-x86-64/aarch64 targets are rejected. |

From the repository root, `bazel test -c opt //bindings/rust/...` builds
`//bindings/rust:mpmc_lean` against `//bindings/c:mpmc` and runs `unit_tests`,
`rust_api`, and `shm_rust` (`shm_rust` is `no-sandbox`).

From `bindings/rust`, run `cargo test`. `build.rs` compiles `mpmc.c` and
`mpmc_shm.c` from the repository's `bindings/c` tree, or from staged `native/`
sources in the packaged crate. It adds `-mcx16`, links `libatomic` for GCC on
Linux x86-64, and rejects unsupported targets; no separate native build is needed.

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

Shared-memory channel:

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

Channel names are namespace-wide; real programs should include a PID, time, or other unique component.

## Queue API

`Queue::new(capacity: usize) -> Result<Queue, CreateError>`,
`capacity(&self) -> usize`, `push(&self, value: u64) -> Result<(), PushError>`,
and `pop(&self) -> Option<u64>` are the whole API.

`Queue::new` requires a power-of-two capacity in `[MIN_CAPACITY, MAX_CAPACITY]`
(= `[2, 2^24]`); an invalid capacity returns `InvalidCapacity` before C, and
`Unavailable` means allocation failed or lock-free 16-byte atomics are
unavailable. It allocates about `384 + 128 * capacity` bytes (about 2 GiB at
the maximum).

`push` is non-blocking and returns `PushError::Full` when the value was not
published (full queue, or the practically unreachable publication horizon).
`pop` is non-blocking and returns `None` when empty. Values are FIFO; each
entry is one `u64`, and ownership of a popped value transfers to the caller.
The queue never dereferences the value, so encode pointers or larger records yourself.

`Queue` is `Send + Sync` (through explicit unsafe impls), is not `Clone`, and
is shared with `Arc`; `push` and `pop` take `&self`. A call may retry after
losing a race. The C implementation is designed to be lock-free, but no
machine-checked lock-freedom or liveness theorem is claimed. Dropping a
`Queue` requires quiescence; Rust's borrow rules enforce that for all safe
uses.

## Shared-memory API

`mpmc_lean::shm` is a named, same-machine, multi-process channel: a bounded
MPMC FIFO of fixed-size byte slots. It is not a network transport, and a name
is not a filesystem path. Messages survive while a handle is open; the channel
is ephemeral across a gap with no live handles.

### Configuration, trust, and names

`Config::new(slots: u64, slot_size: u64) -> Result<Config, ConfigError>`
requires a power-of-two slot count in `[2, 2^24]`, slot size in `[1, 1 GiB]`,
and a mapping within the 64 GiB default cap (`i64::MAX` also applies).
`trust_peers(Peers::SameUid)` declares the required contract; `SameUid` is the
only v1 mode, and an undeclared config fails `connect` with
`TrustNotDeclared`.

The contract: every process that can attach is protocol-conforming. It uses
this library's API, never writes a published payload or live reservation,
never forges a token, never mutates metadata, and keeps all slot bytes
initialized. The object is mode `0600` and attach checks ownership, so other
users cannot join. The same-UID boundary is not a sandbox: a malicious
same-UID peer is outside the guarantee and can cause wrong bytes, corruption,
or `SIGBUS`.

Names are 1 to 200 bytes, contain no `/` or NUL, and are neither `.` nor `..`.
`connect` creates or attaches to a compatible channel; another geometry or
identity gives `Mismatch`, an incompatible version gives `VersionMismatch`, and
a name held by another channel scope gives `NameCollision`.

### Lifecycle, sending, and receiving

`Channel::connect(name: &str, config: Config) -> Result<Channel, ConnectError>`
returns one bidirectional handle. `remove(name: &str) -> Result<(),
RemoveError>` retires it; with no live handle it also unlinks. New sends and
reservations then return `Removed` at entry, while an earlier reservation may
still publish. `try_recv` drains queued messages before reporting
`TryRecvError::Removed`; that is nonterminal, and a final drain needs producer
quiescence. Removing a missing name is success.

`recover(name: &str) -> Result<(), RemoveError>` is the operator escape hatch
for a creator that died after creating the object but before committing its
ownership prefix. It requires the effective user's object, a `.live` record
that is `CREATING` for this channel, matching live/anchor nonces and name hash,
and no prefix; a missing, foreign, or mismatched witness fails closed. It never
touches a ready or authenticated channel; use `remove`. The last clean `Drop`
tries to unlink; the next `connect` reclaims a crashed object only when its
prefix authenticates, otherwise `Corrupt` may require manual recovery.

`try_send(&self, data: &[u8]) -> Result<(), TrySendError>` copies once and is
non-blocking. Empty data is valid; over `slot_size` is `TooLarge`; no free slot
is `NoBuffer`. `send_with<T, F>(&self, f: F) -> Result<T, TrySendError>` with
`F: for<'a> FnOnce(&'a mut [u8]) -> (usize, T)` is the zero-copy send path. The
closure gets the whole slot (length `slot_size`), may read stale but
initialized bytes, and returns the prefix length plus `T`; the higher-ranked
borrow prevents escape. A length over `slot_size` returns `TooLarge` and
recycles (or leaks) the slot; zero publishes an empty message. A panic cancels
through a drop guard, so no partial message is published.

The safe API hides raw tickets. `send_with` calls C `try_reserve`, then
`publish`; the private guard calls `cancel` on unwind. Publish and cancel
disarm the guard first because C consumes a valid ticket on every path. A
failed recycle leaks the slot by design.

`try_recv(&self) -> Result<Option<Message<'_>>, TryRecvError>` returns
`Ok(None)` when empty or `Ok(Some(Message))` when delivered. `Message` is
move-only, dereferences to `[u8]`, and reads in place. Dropping it calls the C
release and returns the slot on success. There is no `recv_with` callback;
`to_vec()` is the copy-out option. A defensive bad descriptor returns `Corrupt`
and leaks the popped slot.

`capacity() -> u64` and `slot_size() -> u64` report the geometry.
`generation() -> u128` changes when the channel is recreated; it is
informational, and an `is_current` check cannot prevent a concurrent reclaim.

## Lifetime and concurrency

`Channel` is `Send + Sync`, all instance operations take `&self`, and one handle
works both ways. It is not `Clone`; connect again for an independent lifetime,
and use `Arc` to share. `Message<'a>` borrows its `Channel`, so the mapping cannot
be released while it is usable. It uniquely owns one receive token; dropping
it releases that token and slot. `mem::forget(message)` is safe: the borrow ends, the slot leaks until
the channel closes, and `NoBuffer` may arrive earlier. The C close path
tolerates abandoned tokens, so dropping the channel later is legal. The safe
API cannot forge, reuse, or mis-own a token.

Dropping a `Channel` closes it; the last clean close tries to unlink. A
reservation is owned by the `send_with` guard and is published or cancelled
exactly once. `Queue`'s `Drop` also requires quiescence.

After `fork`, inherited handles are unusable in the child: operations report
`Forked`, and an inherited reservation leaks. A multithreaded fork child must
`exec` or `_exit` because connect and destruction are not async-signal-safe; a
single-threaded child may close the inherited handle and reconnect. Inherited
descriptors pin the `.live` lock until then.

The same-UID contract covers every shared-memory operation; a protocol-breaking
same-UID peer stays outside the guarantee.

## Errors and limits

All error types are `#[non_exhaustive]`, derive `Debug`, `Clone`, `Copy`,
`PartialEq`, `Eq`, and implement `Display` and `Error`.

| Type | Returned by | Variants |
|---|---|---|
| `CreateError` | `Queue::new` | `InvalidCapacity(usize)`, `Unavailable` |
| `PushError` | `Queue::push` | `Full` |
| `ConfigError` | `Config::new` | `InvalidSlots(u64)`, `InvalidSlotSize(u64)`, `MappingTooLarge` |
| `ConnectError` | `Channel::connect` | `InvalidName`, `InvalidConfig`, `TrustNotDeclared`, `Timeout`, `Busy`, `Mismatch`, `VersionMismatch`, `Permission`, `Io`, `Unsupported`, `NoSpace`, `Corrupt`, `NameCollision` |
| `TrySendError` | `try_send`, `send_with` | `NoBuffer`, `TooLarge`, `Exhausted`, `Removed`, `Corrupt`, `Forked` |
| `TryRecvError` | `try_recv` | `Exhausted`, `Removed`, `Corrupt`, `Forked` |
| `RemoveError` | `remove`, `recover` | `InvalidName`, `Timeout`, `Busy`, `Mismatch`, `VersionMismatch`, `Permission`, `Io`, `Unsupported`, `NoSpace`, `Corrupt`, `NameCollision` |

C statuses are not exposed as a Rust enum: `EMPTY` becomes `Ok(None)` for
`try_recv`, `NOT_FOUND` is success for `remove`/`recover`, and `INVALID` or
unexpected statuses fold into `Corrupt` or `Io`. `NoBuffer` is transient;
`Exhausted` is a practically unreachable horizon. There is no blocking API.

- `Queue`: capacity `[2, 2^24]`, one `u64` per entry, about 2 GiB maximum; no size, peek, clear, or SPSC mode.
- Shared memory: slots `[2, 2^24]`, slot size `[1, 1 GiB]`, mapping at most 64 GiB by default; fixed-size slots are not a general allocator. Names are at most 200 bytes and `remove` is idempotent.
- Shared memory is same-machine only, not a network or cross-host transport.

## Examples

The Bazel-only examples in `examples/rust` are:

- `01_job_queue` (`bazel run //examples/rust:01_job_queue`) fills a 1024-slot queue, checks full/empty edges, and drains FIFO.
- `02_worker_pool` (`...:02_worker_pool`) shares one `Queue` across two producers and three consumers and checks exactly-once delivery.
- `03_ping_pong` (`...:03_ping_pong`) runs a re-executed child over two named channels and retries `Busy`/`Timeout` connects.
- `04_zero_copy` (`...:04_zero_copy`) sends frames with `send_with` and validates borrowed `Message` views.
- `05_backpressure` (`...:05_backpressure`) observes `NoBuffer`, drains, retires, and reconnects.

Examples 03-05 use system shared memory, so their tests are `no-sandbox`.

## Verification boundary

The Lean theorems cover the sequentially consistent kernel-event core: cell
protocol, stage simulation, finite global runs, FIFO, real invocation/response
positions, caller-visible outputs, exact statuses, and authenticated tags. The
full statement, hypotheses, and TCB are in
[`../design/proof.md`](../design/proof.md).

Trusted or unmechanized, exactly as for C: the C printer and compiler; 16-byte
atomic lowering and platform atomics; allocation, initialization, layout, and
validation; the C11/C++ memory-model refinement; kernel-level progress and
lock-freedom; and this wrapper's ownership, lifetime, and `Send`/`Sync` reasoning.

The Rust layer is a hand-written FFI wrapper tested for FIFO, capacity, errors,
and concurrent exactly-once delivery; it is not part of the Lean proof. CBMC
checks selected C functions over stated bounds, not this wrapper or the whole
library. `shm` adds a second wrapper over `bindings/c/src/mpmc_shm.c`. Its
layout and slot-ownership/FIFO models are checked under sequential consistency,
while the C channel core, OS mapping, lifecycle, initialization races,
weak-memory refinement, 16-byte lowering, cross-process coherence, fork/exec,
and reclaim are tested or audited, not proved.

No lock-freedom, wait-freedom, or fair-scheduler liveness is claimed for either
API; test deadlines bound retry loops rather than proving progress. Do not call
the shared-memory layer verified. For labels see
[`../concepts/verification-boundary.md`](../concepts/verification-boundary.md);
to reproduce checks see [`../operations/verify.md`](../operations/verify.md).
