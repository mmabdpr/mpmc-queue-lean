<!--
SPDX-FileCopyrightText: 2026 Mohammad Mahdi Abdollahpour
SPDX-License-Identifier: CPAL-1.0
-->

# Queue

A bounded multi-producer/multi-consumer FIFO of 64-bit values; this page states
its guarantees, limits, and rules.

## At a glance

| Property    | Value                                                                        |
| ----------- | ---------------------------------------------------------------------------- |
| Capacity    | Power of two in `[2, 2^24]`                                                  |
| Payload     | One 64-bit word                                                              |
| Concurrency | Any number of threads may push and pop concurrently                          |
| Hot path    | Never blocks, allocates, or takes a lock                                     |
| Evidence    | Lean FIFO/linearizability for the SC kernel-event core; C tested and audited |

## Guarantees

- Successful pushes are totally ordered, and pops observe that order.
- `push` and `pop` never block, allocate, or take a lock.
- The queue stores one `uint64_t` per slot and never dereferences it.
- A publication is one 16-byte atomic cell: readiness and payload change
  together, so a consumer cannot see half a publication.
- The design is lock-free, but a single call is not wait-free, and no
  machine-checked liveness theorem is claimed.

## Limits

| Item                | Value                                                |
| ------------------- | ---------------------------------------------------- |
| Capacity            | Power of two in `[2, 2^24]`                          |
| Payload             | One 64-bit word                                      |
| Memory              | `384 + 128 * capacity` bytes; about 2 GiB at maximum |
| Publication horizon | `2^63 - capacity`; unreachable in practice           |

## Rules

- A handle must outlive every operation on it.
- `destroy` requires quiescence: no thread may still be inside `push` or `pop`.
- Publish a new handle to other threads with a happens-before edge.
- Moving a C++ queue must not race with another thread using either object.
- A successful pop transfers the value to the caller.

## Not provided

No `size`, `peek`, `clear`, `replace`, dynamic growth, blocking backpressure,
per-thread fairness, or SPSC mode. Values larger than 64 bits need a handle or
an index.

## Verification

Lean proves FIFO and linearizability for the sequentially-consistent
kernel-event core. The compiler, 16-byte atomic lowering, allocation, weak
memory, and progress are outside that proof. See the
[verification boundary](verification-boundary.md).

## See also

- [Shared-memory channel](shared-memory.md)
- [Portability](portability.md)
- [C](../bindings/c.md), [C++](../bindings/cpp.md),
  [Rust](../bindings/rust.md), [C#](../bindings/csharp.md)
