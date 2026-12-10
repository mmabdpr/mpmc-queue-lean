<!--
SPDX-FileCopyrightText: 2026 Mohammad Mahdi Abdollahpour
SPDX-License-Identifier: CPAL-1.0
-->

# Cooperative disposition, deadlines, and fenced retirement

How the 0.3.0 channel adds non-copying requeue, fluent disposition terminals,
cooperative deadlines, and generation-fenced retirement without changing the
kernel ABI.

## At a glance

| Item             | Value                                                                                            |
| ---------------- | ------------------------------------------------------------------------------------------------ |
| Status           | Additive 0.3.0 design; the fixed-slot kernel ABI and mapping layout are unchanged                |
| Adds             | `mpmc_shm_requeue`, fluent disposition terminals, cooperative deadlines, fenced retirement       |
| Does not add     | A data-path lock, payload copy, or per-message library allocation                                |
| Does not promise | Crash recovery, at-least-once or exactly-once delivery, wait-freedom, or end-to-end lock-freedom |

This page freezes the new delivery semantics and the limits that remain after
them.

## Why this scope

The channel is a bounded MPMC FIFO of fixed-size slots. A received token owns
one slot until release. The 0.2.0 fluent terminals always released after the
action, so an application that wanted to retry a message had to copy it or
publish it again.

0.3.0 adds one non-copying native operation, `mpmc_shm_requeue`, and exposes it
through fluent disposition terminals. It also adds cooperative deadlines and
generation-fenced retirement. These are deliberately narrow changes:

- They do not change the queue kernel, its cell protocol, or the mapping layout.
- They do not add a data-path lock, a payload copy, or a per-message library
  allocation.
- They do not promise crash recovery, at-least-once delivery, exactly-once
  delivery, wait-freedom, or end-to-end lock-freedom.

### Rejected: a per-slot owner ledger

A per-slot owner record cannot, by itself, make crash recovery safe with this
queue.

- The destructive pop compare-exchange clears the queue cell before any side
  record can name the winner.
- A process that dies after that CAS but before recording its claim is
  unattributable: the descriptor is gone, the slot is not in the free queue, and
  the record is empty.
- Recording intent before the pop does not identify which contender won.

The reverse handoff has the same shape.

- A producer can die before publication, after publication but before clearing a
  record, or while a recovery worker is between its own CAS and enqueue.
- A reclaimer can die too.
- A paused process is indistinguishable from a dead one asynchronously and may
  resume with a valid borrow; reclaiming its slot lets it resume against
  different bytes.
- Neither an OS-level residency pin nor the C++ `pin()` retention handle makes
  reclamation safe: residency only prevents eviction, and `pin()` only retains a
  loan for a live owner; neither provides a recovery-safe ownership transition
  or distinguishes a paused owner from a dead one.
- Copy-out would violate the no-copy requirement.
- A later opt-in fault-tolerant mode would need an ownership transition at the
  queue linearization point (or a helpable operation record), non-reused owner
  incarnations, an OS death predicate, and a recovery protocol that survives
  recovery-worker death. That is a kernel/protocol redesign, not a wrapper
  addition.

Consequently 0.3.0 does not claim to recover a crashed consumer's loan. A
crashed consumer still leaks its slot for that generation. `mpmc_shm_requeue`
lets a live consumer hand a message back explicitly; it is not a crash recovery
mechanism.

## C API

### Requeue

```c
mpmc_shm_status mpmc_shm_requeue(mpmc_shm *channel,
                                 mpmc_shm_message *message);
```

A valid current-process message token is consumed. Its same `(len, slot)`
descriptor is appended to the data queue as a **new publication event**, and the
payload bytes and length are not changed.

- The free queue is not touched.
- The slot is still owned by the token until this call, so it is absent from the
  data queue; a valid read token therefore leaves room for its own descriptor.
- `FULL` on this path is corruption.

| Input/outcome                              | Token                 | Result                      |
| ------------------------------------------ | --------------------- | --------------------------- |
| Valid token, push succeeds                 | consumed              | `OK`                        |
| Valid token, data horizon exhausted        | consumed              | `EXHAUSTED`; slot abandoned |
| Valid token, defensive corrupt length/full | consumed              | `CORRUPT`; slot abandoned   |
| Wrong owner, out-of-range slot             | not consumed          | `INVALID`                   |
| Handle inherited across `fork`             | not consumed          | `FORKED`                    |
| Channel retired                            | allowed, like release | push still applies          |

Retirement does not revoke an issued token. A final drain requires both
publishers and requeuers to be quiescent. Requeue never falls back to release
and is never retried after a failed disposition.

Requeue is a cooperative retry, not an acknowledgement protocol.

- A message can be processed more than once.
- External side effects must be idempotent or deduplicated by the application.
- A consumer that dies before calling requeue loses its message.

### Generation-fenced retirement

```c
mpmc_shm_status mpmc_shm_remove_if_generation(
    const char *name, mpmc_shm_nonce expected, mpmc_shm_status *error);
```

- The expected generation is checked inside the existing namespace lock and
  after the authenticated prefix/name/anchor/live-nonce checks.
- A different generation returns `MISMATCH` and leaves the named object
  untouched.
- A matching but unready or incompatible object fails closed instead of
  inheriting the legacy orphan-cleanup behavior.
- Existing `mpmc_shm_remove` is unchanged.

This prevents a stale supervisor from retiring a replacement generation. It is
not a defense against an external process that unlinks and replaces the name
while the namespace lock is held.

### Atomic-backend observation

```c
typedef enum mpmc_shm_atomic_backend {
  MPMC_SHM_ATOMIC_BACKEND_UNAVAILABLE = 0,
  MPMC_SHM_ATOMIC_BACKEND_X86_64_CMPXCHG16B = 1,
  MPMC_SHM_ATOMIC_BACKEND_ARM64_LSE = 2,
  MPMC_SHM_ATOMIC_BACKEND_ARM64_LLSC_EXPERIMENTAL = 3
} mpmc_shm_atomic_backend;

mpmc_shm_atomic_backend mpmc_shm_atomic_backend_class(void);
```

This reports the compiled backend after the existing runtime CPU gate. It is an
observation, not a progress theorem. The baseline arm64 LL/SC path is
functional and experimental; it does not claim lock-freedom under contention.

## Fluent dispositions

The new terminals are additive. Existing `for_each`/`try_for_each` behavior is
unchanged.

| Language | Terminal                                           | Action result                                 |
| -------- | -------------------------------------------------- | --------------------------------------------- |
| C++20    | `for_each_disposition`, `try_for_each_disposition` | `disposition::ack`, `ack_and_stop`, `requeue` |
| Rust     | `for_each_disposition`, `try_for_each_disposition` | `Disposition::Ack`, `AckAndStop`, `Requeue`   |
| C# 15    | `ForEachDisposition`, `TryForEachDisposition`      | `ShmDisposition.Ack`, `AckAndStop`, `Requeue` |

```cpp
ch.consume()
  .keep_if_first_byte(tag)
  .take(8)
  .for_each_disposition([](fluent::disposition_borrow &b) {
      return handle(b) ? fluent::disposition::ack
                       : fluent::disposition::requeue;
  });
```

```csharp
channel.Consume()
    .KeepIf(static payload => payload.Size >= 2)
    .Take(8)
    .ForEachDisposition(static (ShmBorrow b) =>
        Handle(b) ? ShmDisposition.Ack : ShmDisposition.Requeue);
```

The action runs while the slot is held. Its borrow scope ends before exactly
one native disposition.

| Result       | Effect                                           |
| ------------ | ------------------------------------------------ |
| `Ack`        | Release the slot and continue.                   |
| `AckAndStop` | Release the slot and stop with `Stopped`.        |
| `Requeue`    | Requeue the same token and stop with `Requeued`. |

### Rules

- Requeue always stops the run, so a terminal cannot immediately redispatch its
  own rejected work in a loop. The message becomes a new tail event and can be
  seen by any consumer later.
- A successful requeue increments `requeues`; a failed requeue is a cleanup
  fault with a separate native status. It is never retried and never falls back
  to release.
- `Take` counts action invocations. A requeued match can satisfy `Take(n)`. The
  attempt budget counts receives, including rejected and empty scans.
- Keep-if conditions remain destructive. A rejected message is released and
  never reaches the action.
- A callback exception or panic releases once and propagates. It never
  implicitly requeues work that may already have produced external effects.
- A cleanup failure is separate from delivery and is counted. No action or
  disposition is repeated after a cleanup failure.
- On a normal return, `receives == releases + requeues + transfers +
cleanup_failures`. A fault return preserves the attempted disposition and the
  native status so the caller can distinguish delivery from cleanup.
- Language surfaces:
  - C++ uses a distinct `disposition_borrow` with no public pointer accessor, no
    `pin()`, and no conversion to `borrow_ref`.
  - Rust uses the existing higher-ranked `FnMut(&[u8])` bound.
  - C# uses a `ref struct` and a scoped delegate.
  - C has no fluent API.

### Why requeue is not an ack

Releasing a slot is the only acknowledgement of physical delivery. Requeue does
not tell a producer that a consumer processed a message; the producer has no
per-message ack channel.

- A queue entry can be redelivered, and the application may observe the same
  bytes twice.
- This is a retry primitive, not a transaction.
- Exactly-once external effects still require an application transaction or
  deduplication record.

## Deadlines

The fluent recipes accept a cooperative deadline:

| Language | Builder                                                                |
| -------- | ---------------------------------------------------------------------- |
| C++20    | `deadline(std::chrono::steady_clock::time_point)`, `timeout(duration)` |
| Rust     | `deadline(std::time::Instant)`, `timeout(Duration)`                    |
| C# 15    | `WithTimeout(TimeSpan)` using `Stopwatch`                              |

The deadline is checked at attempt boundaries. Precedence is: satisfied `Take`,
cancellation/stop, deadline, attempt budget.

- An in-flight receive, filter, action, or disposition is never preempted; it
  finishes.
- A blocking terminal that observes `Empty` rechecks
  cancellation/deadline/budget before yielding or sleeping, and caps the sleep
  request to the remaining time.
- A capped sleep request is not a promise that the thread wakes by the deadline;
  the deadline is observed at the next attempt boundary.
- A non-blocking terminal returns `Empty` unless the deadline was already
  reached at the boundary.
- `timeout(0)` performs no receive unless `Take(0)` is already satisfied.

`TimedOut` is a normal observation, separate from cancellation and action
`Stopped`. Deadlines are not a crash detector and do not revoke a borrow.

## Fork and lifecycle

- `mpmc_shm_requeue` checks the authoritative process fork epoch. An inherited
  token returns `FORKED` and is not consumed.
- Requeue after retirement is allowed for a token already issued. It does not
  make the channel writable again.
- Generation-fenced removal uses the existing namespace lock, `.live` probe, and
  inode/nonce revalidation. It does not make attach, close, remove, or recovery
  lock-free.

## Verification and claims

- `Mpmc/Shm.lean` adds an abstract `requeue` transition. It proves:
  - one message token is consumed;
  - the payload and length are preserved on success;
  - exactly one descriptor is appended;
  - the free queue and unrelated slots are unchanged;
  - a data-queue horizon failure becomes a leak;
  - `FULL` is unreachable from the partition invariant.
- FIFO is by publication event, not original send order or callback order.
- The Lean model is sequentially consistent and abstracts the kernel to a
  successful cell CAS. It does not model the C implementation, weak memory,
  instruction-level crashes, recovery, or liveness.
- C process tests cover requeue ordering, empty payloads, wrong-owner rejection,
  retired channels, generation-fenced removal, and abrupt death immediately
  after a successful requeue push.
- Binding tests cover ack/stop/requeue, deadlines, cleanup paths, compile-fail
  escape checks, and disposal during a C# callback.
- No new CBMC end-to-end harness is claimed. The existing Lean and CBMC checks
  remain the source-level evidence; the C token path is audited and tested, not
  proved end to end.
- Trusted computing base: compilers and FFI, POSIX mappings/lifecycle, atomics
  and weak memory, hardware, cooperative same-UID peers, and application
  idempotence.

## Fault model

| Event                                           | Result                                                                                                        |
| ----------------------------------------------- | ------------------------------------------------------------------------------------------------------------- |
| Consumer dies before `requeue`                  | Message is lost; the slot leaks for that generation.                                                          |
| Consumer dies after a successful `requeue` push | The descriptor remains queued and can be delivered again.                                                     |
| Producer dies before publish                    | Its reservation leaks; no partial message is published.                                                       |
| Producer dies after publish                     | The message may be delivered even if the producer did not observe success.                                    |
| Consumer is paused or blocked in a callback     | It may hold a slot indefinitely; other consumers can drain unrelated messages, but bounded capacity can fill. |
| Callback returns `Requeue`                      | The same bytes are published again; external effects may be duplicated.                                       |
| Host or process loses the mapping               | No durability; the generation is recoverable only under the lifecycle rules.                                  |
| Same-UID hostile peer                           | Outside the trust contract.                                                                                   |

## Explicit non-claims

- No recovery of a dead consumer's loan, no at-least-once delivery guarantee,
  and no exactly-once delivery.
- No reclaim of a paused consumer's slot.
- No lock-freedom or liveness theorem for the fluent layer.
- No data-path lock is added; lifecycle operations still use OS locks.
- Requeue can duplicate processing and external side effects.
- Same-channel relay can still deadlock under backpressure; use a second channel
  or a separate bounded protocol.

## Deferred

- A per-slot ownership journal, owner-tagged queue linearization point, and an
  opt-in crash-recovery mode.
- Per-subscriber queues or pub/sub semantics; the channel remains a
  competing-consumer MPMC queue.
- Broker, persistence, network transport, and exactly-once external effects.

## See also

- [Fluent API](fluent-api.md)
- [Shared-memory design](shared-memory-design.md)
- [Proof design](proof.md)
- [Shared-memory concept](../concepts/shared-memory.md)
- [C API](../bindings/c.md), [C++ API](../bindings/cpp.md),
  [Rust API](../bindings/rust.md), [C# API](../bindings/csharp.md)
