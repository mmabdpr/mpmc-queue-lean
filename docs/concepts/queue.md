# Queue concepts

## What it is

A fixed-capacity, bounded MPMC queue of 64-bit words. Any number of threads may
push and pop concurrently. The queue never blocks, allocates on the fast path,
or dereferences the payload. It is not wait-free: a thread may retry while
another thread is descheduled.

The capacity is a power of two in `[2, 2^24]`. A queue of capacity `C` stores
`128 * C` bytes of slots plus metadata. The publication horizon is
`2^63 - C`, so exhaustion is unreachable in a practical program; the internal
constructor used by the kernel-trace tests can create a smaller horizon.

## Ordering

Successful pushes are totally ordered, and pops observe that order. The
publication unit is a 16-byte cell: a readiness marker and the 64-bit payload
travel in the same atomic compare-exchange. A consumer cannot observe a
published value without its marker. Index hints are separate 64-bit
acquire/release atomics; they may lag the authoritative cell state, and helping
closes the gap.

The cell loads and successful cell compare-exchanges are sequentially
consistent. The Lean model proves FIFO and linearizability over the
sequentially-consistent kernel-event core. It does not prove the compiler's
lowering of those operations, the allocator, POSIX lifecycle, or progress.

## Lifetime and concurrency

- A handle must outlive every operation on it. Destroy requires quiescence:
  no other thread may be inside push/pop, and no later operation may use the
  handle.
- Publish a newly created handle to other threads with a happens-before edge,
  for example by creating the threads after construction returns.
- Moving a C++ queue is not thread-safe and must not race with another thread
  using either object.
- The payload is an opaque 64-bit word; ownership transfers to the caller on a
  successful pop.

## Limits and non-goals

- Payload: one `uint64_t`.
- Capacity: `2 .. 2^24`, power of two.
- No `size`, `peek`, `clear`, `replace`, dynamic growth, blocking backpressure,
  per-thread fairness, or SPSC mode in the public API.
- Values larger than 64 bits or non-trivially-copyable payloads are out of
  scope; use a handle or an index.

## Where to go next

- [Shared-memory channel](shared-memory.md)
- [Portability](portability.md)
- [Verification boundary](verification-boundary.md)
- Binding pages: [C](../bindings/c.md), [C++](../bindings/cpp.md),
  [Rust](../bindings/rust.md), [C#](../bindings/csharp.md)
