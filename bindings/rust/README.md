# mpmc-lean

Safe Rust bindings for **mpmc-lean**, a bounded multi-producer/multi-consumer
queue whose kernel core is modeled in Lean 4 and generated into C. The crate
compiles the same generated C kernel that the C and C++ APIs use; it is not a
second implementation.

```rust
use mpmc_lean::Queue;

let queue = Queue::new(4).expect("queue");
queue.push(10).expect("space");
queue.push(20).expect("space");

assert_eq!(queue.pop(), Some(10));
assert_eq!(queue.pop(), Some(20));
assert_eq!(queue.pop(), None);
```

The crate has two APIs:

- `mpmc_lean::Queue`: the in-process bounded MPMC queue of 64-bit values.
- `mpmc_lean::shm`: named, same-machine, multi-process channels of fixed-size
  byte slots.

The rest of this page documents `Queue`, then the shared-memory module. Both
compile the same generated C kernel; the proof boundary below applies to both.

## Properties

- Bounded ring with a power-of-two capacity from 2 to 2^24.
- One `u64` payload per entry.
- FIFO order.
- `push` and `pop` are non-blocking and never allocate. On a platform where
  the 16-byte atomic operation is lock-free, they do not take a lock or make
  a syscall.
- The queue is `Send + Sync`; share it with `Arc` for MPMC use.
- Dropping the queue frees it. Rust ownership ensures no safe operation races
  with `Drop`.

`Queue::new` returns `CreateError::InvalidCapacity` for a capacity outside the
supported range. `CreateError::Unavailable` means creation failed: allocation
failed, the C constructor rejected the platform, or the required 16-byte
lock-free operations are unavailable.

`Queue::push` returns `PushError::Full` when the queue has no space. The C API
maps the practically unreachable publication-horizon case to the same result.
`Queue::pop` returns `None` when the queue is empty.

## Platform and build requirements

The crate is tested on Linux x86-64 with GCC and Clang, Linux arm64 with
Clang 18, and macOS arm64 with Apple Clang. It requires:

- a GCC or Clang C11 compiler;
- 16-byte lock-free compare-exchange on the target CPU;
- on x86-64, CX16 (`cmpxchg16b`) and, for GCC, the GNU libatomic runtime;
- on Linux arm64, Clang 18. GCC arm64 is rejected at build time because its
  16-byte libatomic implementation is only guaranteed lock-free on newer
  runtimes. Clang's baseline lowering uses LDXP/STXP, inline or outlined
  depending on compiler configuration; it uses LSE only if a user explicitly
  adds an LSE `-march` through `CFLAGS`.

The build script adds `-mcx16` on x86-64, leaves Linux arm64 at its baseline
instruction set, links `libatomic` for GCC on Linux x86-64, and rejects GCC on
Linux arm64 with an instruction to set `CC=clang`. Clang 18 is the tested
Clang version. The script compiles `src/mpmc.c`, `src/mpmc_shm.c`, and the
generated headers from the crate package, so no separate CMake build or
installed C library is needed. Windows/MSVC and other targets are rejected
with a build error.
macOS x86-64 is accepted by the build script but is not covered by CI.

The shared-memory module uses the same compiler profile with stricter atomic
requirements. It is supported on Linux x86-64 (GCC or Clang), Linux arm64
(Clang only), and macOS arm64. GCC arm64 is a compile error for shared memory
even if the in-process path could work: the shm backend rejects outlined
atomic helpers and runtime LSE dispatch. The shm translation unit uses its own
audited inline backend, not libatomic: x86-64 uses `lock cmpxchg16b`/`lock
cmpxchgq`; LSE arm64 uses `caspal`; baseline arm64 uses `ldaxp`/`stlxp`.
Baseline arm64 is **experimental** and makes no lock-freedom claim; the
split-read lemma that would license the marker-first path is not proved. See
[`shared-memory.md`](shared-memory.md#platform-support).

The required architecture and atomic flags are part of the supported build
profile. Overriding them through `CFLAGS`, `-mcpu`, or a stronger `RUSTFLAGS`
baseline can invalidate the lock-free or linkage assumptions; the crate does
not attempt to repair an unsupported compiler configuration. The CI arm64
runners provide LSE, so the baseline LDXP/STXP execution path is not exercised
on non-LSE hardware; the compiler/runtime atomic lowering remains trusted
rather than machine-checked.

## Concurrency

`Queue` is safe to move between threads and to call concurrently. The test
suite covers debug and optimized builds, FIFO, randomized status transitions,
and mixed-role stress:

```rust
use std::sync::Arc;
use mpmc_lean::Queue;

let queue = Arc::new(Queue::new(2).expect("queue"));
let producer = {
    let queue = Arc::clone(&queue);
    std::thread::spawn(move || {
        for value in 0..100 {
            loop {
                match queue.push(value) {
                    Ok(()) => break,
                    Err(_) => std::hint::spin_loop(),
                }
            }
        }
    })
};

for expected in 0u64..100 {
    loop {
        if let Some(value) = queue.pop() {
            assert_eq!(value, expected);
            break;
        }
        std::hint::spin_loop();
    }
}
producer.join().expect("producer");
```

A push or pop can retry after losing a race. The C queue is designed to be
lock-free, but the Lean development does not contain a machine-checked
lock-freedom or fair-scheduler liveness theorem (see below). The test
deadlines bound the retry loops in this crate's tests; a C operation that
never returns is bounded only by the CI job timeout, because the C API has no
operation timeout.

## Shared-memory channel (`mpmc_lean::shm`)

A named channel shared by ordinary processes on one machine: a bounded MPMC
FIFO of fixed-size byte slots. Receive reads in place; a reservation sends
without the intermediate copy. There is no broker or daemon. The high-level
rules are in [`shared-memory.md`](shared-memory.md), and the design record is
[`shared-memory-design.md`](shared-memory-design.md).

- Bounded MPMC FIFO with 2 … 2²⁴ fixed slots and payloads up to 1 GiB.
- Named channels: `Channel::connect` creates or attaches; the last clean close
  attempts to unlink; the next connect reclaims an authenticated crashed
  object.
- Zero-copy receive (`try_recv` returns a `Message` view) and optional
  zero-copy send (`send_with`).
- Non-blocking hot path with no allocation, locks, or explicit syscalls.
- `Channel` is `Send + Sync`; `Message` borrows the channel and releases on
  `Drop`.
- No broker, socket, or helper thread.

```rust
use mpmc_lean::shm::{Channel, Config, Peers};

fn main() -> Result<(), Box<dyn std::error::Error>> {
    let config = Config::new(4096, 64)?.trust_peers(Peers::SameUid);
    let channel = Channel::connect("feed", config)?;

    channel.try_send(b"hello")?; // one copy

    let message = channel.try_recv()?.expect("message");
    assert_eq!(&*message, b"hello");
    drop(message); // returns the slot to the free queue

    Channel::remove("feed")?;
    Ok(())
}
```

`Config::new(slots, slot_size)` requires a power-of-two slot count in
`[2, 2^24]`, a slot size in `[1, 1 GiB]`, and a total mapping within the
64 GiB default cap. `trust_peers(Peers::SameUid)` declares the required trust
contract; without it `connect` returns `ConnectError::TrustNotDeclared`.
`Channel` is `Send + Sync` and not `Clone`; share it with `Arc`. One handle
supports both directions.

### Trust contract

The object is mode `0600` and attach checks ownership, so other users cannot
join. The same-user boundary is not a sandbox:

> Safe `connect` is sound only under a protocol-conforming same-UID peer
> contract. Every process that can attach uses this library's API, never
> writes a published payload or a live reservation, never forges a token, and
> keeps all slot bytes initialized. A malicious or protocol-breaking same-UID
> process is outside the guarantee; it can return wrong bytes, corrupt a queue,
> or trigger `SIGBUS`.

The contract is stated at the call site by `Config::trust_peers`, not hidden
inside `connect`. See the module documentation and
[`shared-memory.md`](shared-memory.md#trust-contract).

### Messages and zero-copy send

`Channel::try_recv` returns `Ok(None)` when empty and `Ok(Some(Message))` when
a message is delivered. `Message` is move-only, dereferences to `[u8]`, and
releases its slot when dropped. The slice borrows the `Message` and therefore
the channel, so the mapping cannot be released while a message is usable.
`mem::forget(message)` is safe: it ends the borrow without releasing the slot,
leaking one slot of capacity until the channel is closed.

`send_with` reserves a slot and calls a higher-ranked closure:

```rust
fn send_frame(channel: &mpmc_lean::shm::Channel) {
    let result = channel.send_with(|slot: &mut [u8]| {
        let payload = b"frame";
        slot[..payload.len()].copy_from_slice(payload);
        (payload.len(), 42)
    });
    assert_eq!(result, Ok(42));
}
```

The signature is `FnOnce(&mut [u8]) -> (usize, T)` with `T` independent of the
buffer borrow, so a borrow cannot escape into the published message. The
closure receives the whole slot; it may see stale but **initialized** bytes.
A returned length greater than `slot_size` recycles the slot and returns
`TrySendError::TooLarge`; a length of zero publishes a valid empty message.
A panic cancels the reservation (or leaks it if recycling fails); no partial
message is published. `try_send` always copies once and is non-blocking.

### Lifecycle, removal, and fork

A channel is ephemeral across a gap with no live handles. The last clean
`Drop` attempts to unlink the object; the next `connect` reclaims a crashed
object when its ownership prefix authenticates. `Channel::recover(name)` is the
explicit call for a creator that died after publishing the object-bound
witness but before the prefix commit; it requires the matching `.live`/anchor
nonces and name hash and never removes an authenticated generation. A death
before that witness requires manual cleanup. `Channel::remove(name)` marks
retirement; it also unlinks when no live handle remains. A missing name is
treated as success.

After removal, sends return `TrySendError::Removed` at entry, while a
reservation admitted before retirement may still publish. `try_recv` drains
queued messages; `TryRecvError::Removed` is two observations (an empty pop,
then retirement), not a joint snapshot, and is not terminal. A final drain
requires producer quiescence.

A handle inherited across `fork` is unusable in the child. Operations return
`Forked` and leak an inherited reservation. After a multithreaded fork the
child must `exec` or `_exit`: connect and destruction are not
async-signal-safe there. A single-threaded child may instead close the
inherited handle (which only unmaps and closes inherited descriptors) and
connect again. Inherited descriptors pin the `.live` lock until then.

### Errors

| Type | Returned by |
|---|---|
| `ConfigError` | `Config::new`: `InvalidSlots`, `InvalidSlotSize`, `MappingTooLarge`. |
| `ConnectError` | `Channel::connect`: name, config, trust, timeout, busy, mismatch, version, permission, I/O, unsupported, no-space, corrupt, collision. |
| `TrySendError` | `try_send`/`send_with`: `NoBuffer`, `TooLarge`, `Exhausted`, `Removed`, `Corrupt`, `Forked`. |
| `TryRecvError` | `try_recv`: `Exhausted`, `Removed`, `Corrupt`, `Forked`. |
| `RemoveError` | `Channel::remove`/`Channel::recover`: name, timeout, busy, mismatch, version, permission, I/O, unsupported, no-space, corrupt, collision. |

`NoBuffer` is transient and retryable. `Exhausted` is a per-queue horizon that
is unreachable in practice. There is no blocking API; spin or yield between
attempts. `Channel::remove` maps a missing object to `Ok(())`.

The rustdoc example in `src/shm.rs` is marked `no_run` because it creates a
real shared-memory object, but it is compiled by `cargo test --doc --locked`.

## What is proved, and what is trusted

The Lean theorem covers the sequentially consistent kernel-event core: cell
protocol, stage simulation, finite global runs, FIFO, real invocation and
response positions, caller-visible outputs, exact status codes, and
authenticated trace tags. The full statement and hypotheses are in
[`docs/proof.md`](https://github.com/mmabdpr/mpmc-queue-lean/blob/main/docs/proof.md).

The following are trusted or unmechanized, exactly as for the C API:

- the C printer and compiler;
- the compiler's 16-byte atomic lowering and the platform atomics;
- allocation, initialization, layout, and validation;
- the C11/C++ memory-model refinement;
- kernel-level progress and lock-freedom;
- this Rust wrapper's ownership, lifetime, and `Send`/`Sync` reasoning.

The Rust layer is a small hand-written FFI wrapper. It is tested for FIFO,
capacity, errors, and concurrent exactly-once delivery, but it is not part of
the Lean proof and does not make the C implementation proved end to end.

`mpmc_lean::shm` adds a second hand-written wrapper over `src/mpmc_shm.c`. The
Lean layout model (`Mpmc/ShmLayout.lean`) and abstract slot-ownership/FIFO model
(`Mpmc/Shm.lean`) are checked under sequential consistency. The C channel core,
OS mapping, cold-path lifecycle, init races, weak-memory refinement, 16-byte
atomic lowering, cross-process coherence, fork/exec, and reclaim are tested or
audited, not proved. Do not call the shared-memory layer verified; the exact
gaps are in [`docs/proof.md`](https://github.com/mmabdpr/mpmc-queue-lean/blob/main/docs/proof.md)
section 9 and its trusted computing base.

## License

CPAL-1.0. See `LICENSE` and `NOTICE` in the source distribution.
