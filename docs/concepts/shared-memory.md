<!--
SPDX-FileCopyrightText: 2026 Mohammad Mahdi Abdollahpour
SPDX-License-Identifier: CPAL-1.0
-->

# Shared-memory channel

A named, same-machine FIFO of fixed-size byte slots; this page states its
guarantees, lifecycle, limits, and trust contract.

## At a glance

| Property  | Value                                                                           |
| --------- | ------------------------------------------------------------------------------- |
| Transport | Named shared memory on one machine; no broker, daemon, socket, or helper thread |
| Slots     | Power of two in `[2, 2^24]`                                                     |
| Slot size | `[1, 1 GiB]`                                                                    |
| Hot path  | Non-blocking; no allocation, lock, or explicit syscall                          |
| Delivery  | At most once per published descriptor; requeue is a cooperative retry           |
| Trust     | Same UID, protocol-conforming peers; this is not a sandbox                      |

Producers and consumers are ordinary processes.

## Guarantees

- Send and receive are non-blocking. A full channel reports no buffer; an empty
  channel reports empty.
- The hot path does not allocate, take a lock, or make an explicit syscall.
- A consumer may read a published message in place; zero-copy send writes
  directly into a reserved slot.
- Messages are delivered in publication order. A slow producer cannot block
  the queue head.
- A crash can lose an in-flight message or exhaust every slot in a generation,
  making that generation unavailable.
- `remove` is the cleanup path; there is no online reclamation while a peer is
  live.
- Exhaustion is an availability failure, not a structural one: under the peer
  contract a crash should not corrupt queue cells or metadata.
- That behavior is tested and audited, not proved.

## Progress

On x86-64 and arm64 LSE builds, the hot path is designed to be lock-free under
the channel contract.

- There is no machine-checked lock-freedom, wait-freedom, or liveness theorem.
- The Clang non-LSE arm64 baseline is functional and experimental and does not
  claim lock-freedom under contention; its 16-byte LL/SC load writes back, so
  concurrent producers on one cell can invalidate each other's pending `stlxp`.
  See [non-LSE progress](../design/shared-memory-design.md#non-lse-progress).
- `mpmc_shm_atomic_backend_class()` reports which compiled backend the runtime
  CPU gate selected; it is an observation, not a progress theorem.

## Send and receive

| Path              | Calls                                         | Ownership                                                          |
| ----------------- | --------------------------------------------- | ------------------------------------------------------------------ |
| Copy send         | `send`                                        | Copies once into a free slot.                                      |
| Zero-copy send    | `try_reserve` → write → `publish` or `cancel` | The ticket is single-use.                                          |
| Zero-copy receive | `try_recv` → read → `release`                 | The message token is single-use.                                   |
| Zero-copy retry   | `try_recv` → read → `requeue`                 | The same descriptor becomes a new tail publication event; no copy. |
| Copy receive      | receive into a destination, then release      | The slot is returned before the call ends.                         |

A wrong-owner or out-of-range token returns `INVALID`. A stale in-range token
cannot be authenticated, so exactly-once disposition is a caller precondition.

Closing with an outstanding token abandons it: never use it again, and its slot
leaks for that generation. C++ and C# add stricter lifetime rules; see their
binding pages.

## Lifecycle

| Operation              | Result                                                                                                                             |
| ---------------------- | ---------------------------------------------------------------------------------------------------------------------------------- |
| `connect`              | Creates a channel or attaches to a compatible live one.                                                                            |
| `remove`               | Retires the name. Existing handles keep their mapping; the last close or a later connect finishes cleanup.                         |
| `remove_if_generation` | Retires only the authenticated generation; a stale supervisor gets `MISMATCH` and leaves a replacement untouched.                  |
| `recover`              | Handles a creator that died after writing its recovery witness but before committing the ownership prefix. It is not a retry loop. |
| `fork`                 | Inherited handles and tokens are unusable in the child; operations report `FORKED` and leak any inherited reservation.             |

After `remove`, new sends return `REMOVED`. Receives drain queued messages; a
receive may still see a reservation admitted before removal.

- `REMOVED` is not a joint snapshot and not terminal.
- A final drain requires publisher and requeuer quiescence.

After a multithreaded `fork`, the child must `exec` or `_exit`. A single-threaded
child may close the inherited handle and connect again.

## Fluent consumers

C++20, Rust, and C# provide additive fluent consumers over the same fixed-slot
channel.

- A terminal reads a published message in place, applies destructive keep-if
  conditions, counts matches, and releases the slot before returning.
- The transport does not copy a payload.
- The disposition terminals may instead requeue the same token as a new tail
  publication event; this is a cooperative retry, not crash recovery or
  exactly-once.
- Cooperative deadlines and generation-fenced retirement are additive.
- The C++ fluent surface has no public payload-pointer accessor and is
  contract-based; C# and Rust enforce callback-scoped non-escape in safe code.
- C retains the trusted token API. See [the fluent
  design](../design/fluent-api.md) and [cooperative
  disposition](../design/disposition.md).

## Trust contract

The only supported peer mode is **same UID, protocol-conforming**. Every peer
must use this library's API, keep every slot byte initialized, never write a
published payload or live reservation, never forge a token, and never mutate
channel metadata. Other users are kept out by ownership and mode checks.

This is a safety contract, not a sandbox. A hostile same-UID peer is outside
the guarantee and can cause wrong bytes, corruption, or `SIGBUS`.

## Limits

| Item           | Value                                          |
| -------------- | ---------------------------------------------- |
| Slots          | Power of two in `[2, 2^24]`                    |
| Slot size      | `[1, 1 GiB]`                                   |
| Message length | `0..slot_size`; zero-length messages are valid |
| Mapping        | 64 GiB by default; compile-time override       |
| Name           | 1..200 bytes; no `/` or NUL; not `.` or `..`   |

All peers must use the same name, geometry, kernel ABI, and atomic backend.
Different geometry or identity is a mismatch, not a reinterpretation.

## Large objects

One message fits in one slot, so the payload limit is 1 GiB. For a 4 GiB or
8 GiB object, stream chunks over a channel dedicated to one producer and one
consumer.

- The channel holds only the ring; the object is generated or written to a sink
  incrementally.
- Peers must agree on the chunk capacity, total size, kind, and stream id out of
  band; the header does not carry the chunk capacity.
- A multi-producer stream needs either one channel per transfer or an
  offset-addressed destination with its own completion protocol; do not assume
  that chunks from different producers arrive together.
- The mapping includes alignment, queue headers, and guards, so budget above
  `slots * slot_size`; many Linux `/dev/shm` mounts default to 64 MiB.

The C, C++, Rust, and C# examples use the same versioned wire format:
[large-object stream](../../examples/large_object/README.md). That protocol is
an application pattern, not part of the channel ABI.

## Not guaranteed

- Cross-machine or network transport.
- Variable-size messages or a general shared allocator.
- Persistence across a gap with no live handle.
- Exactly-once delivery, durability, acknowledgements, or crash recovery of a
  dead consumer's loan.
- Reclamation of a paused peer's slot; bounded capacity means a paused holder
  can still pin capacity.
- Protection against a malicious or protocol-breaking same-UID process.

## Verification

Lean checks the layout arithmetic and an abstract slot-ownership/FIFO model
under sequential consistency. The C channel, POSIX lifecycle, atomic lowering,
weak memory, and progress are tested and audited, not proved. See the
[verification boundary](verification-boundary.md).

## See also

- [Queue](queue.md)
- [Portability](portability.md)
- [Fluent consumers](../design/fluent-api.md)
- [Cooperative disposition](../design/disposition.md)
- [Benchmark protocol](../../bench/shm/PROTOCOL.md)
- [C](../bindings/c.md), [C++](../bindings/cpp.md),
  [Rust](../bindings/rust.md), [C#](../bindings/csharp.md)
