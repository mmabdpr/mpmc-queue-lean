<!--
SPDX-FileCopyrightText: 2026 Mohammad Mahdi Abdollahpour
SPDX-License-Identifier: CPAL-1.0
-->

# Fluent zero-copy consumers

The additive C++20, Rust, and C# consumer façade over the fixed-slot channel:
contract, safety boundary, and verification.

## At a glance

| Item        | Value                                                                     |
| ----------- | ------------------------------------------------------------------------- |
| Status      | Implemented in additive 0.2.0; extended by additive 0.3.0                 |
| Languages   | C++20, Rust, C# 15 / .NET 11; no C fluent API                             |
| Direction   | Consumer-only; producers use the existing `send_with`/`try_reserve` paths |
| Receive     | No transport payload copy, lock, or per-message library allocation        |
| Disposition | `Ack`, `AckAndStop`, `Requeue`; cooperative deadlines                     |
| Safety      | C# and Rust enforce non-escape in safe code; C++ is contract-based        |

The C++17, C, and raw Rust/C# surfaces remain source-compatible; see
[cooperative disposition](disposition.md) for the 0.3.0 additions.

## Status and scope

This document freezes the fluent consumer contract. It does not add a queue
algorithm, change the kernel ABI, or change the existing raw binding surfaces.

The release adds a fluent consumer API for:

- C++20, in `mpmc/shm_fluent.hpp` and a separate Bazel/CMake target;
- Rust, in `mpmc_lean::shm::Consume`;
- C# 15 / .NET 11, in `Mpmc.Lean.ShmConsume`.

C remains the trusted raw API. No fluent API is added to C: C has no type
system or destructor that can make a freely retainable zero-copy view safe, and
a runtime activation cookie would add per-byte checks and nonlocal-exit hazards.
C++17 remains the existing raw wrapper.

The API is consumer-only. Producers continue to use the existing
`send_with`/`try_reserve` paths. The fluent consumer is an additive façade over
the existing channel; it does not replace or reimplement the kernel.

## Hard rules

1. The transport makes no payload copy on receive. A filter or action reads the
   published bytes in place. A user may explicitly construct an owned result;
   that operation is the user's copy, not a transport copy.
2. There is no lock and no per-message allocation in the library receive path.
   Atomics and the existing single-use token disposition are allowed. Terminal
   setup, the C++ plan snapshot, closures, first-use tables, and error paths may
   allocate; they are not per message. A blocking terminal may sleep or yield
   while the queue is empty; that is a wait, not a data-path lock.
3. C++ and C# expose callback-scoped façades with no public payload-pointer
   accessor: their supported surfaces have no accessor that returns a payload
   pointer, span, iterator, or element reference.
   - Rust deliberately exposes a callback-scoped `&[u8]` under a higher-ranked
     lifetime bound, which is the language's safe slice type.
   - Safe Rust can call `as_ptr()` to obtain a raw address, but dereferencing it
     requires `unsafe`. Rust's anti-escape claim is about the borrow, not about
     the existence of a raw pointer.
   - C is excluded from the safe fluent surface.
4. Empty payloads are delivered. `0` is a valid message length.
5. A keep-if condition is destructive: a rejected message is released and is
   unavailable to every consumer.
6. The wrapper makes at most one native recycle attempt for each token it still
   owns on normal return, callback error, and unwind, or transfers the token once
   by an explicit C++ pin.
   - A release failure consumes the token, may leak the slot for that
     generation, is counted, and is never retried.
   - A fork-abandoned token is counted as an abandoned cleanup.
7. `Take` counts matches after the keep-if conditions. It is separate from an
   attempt budget that bounds scans over rejected or empty traffic.
8. C# and Rust enforce non-escape in safe code. C++ is a contract-based API: the
   supported surface has no payload address, but C++ cannot reject every
   reference escape. The exact claim is below.
9. The 0.3.0 disposition terminals add an explicit `Ack`, `AckAndStop`, or
   `Requeue` result. They do not change the existing terminals.
   - A successful requeue appends a new publication event and stops the run; it
     is not crash recovery or exactly-once delivery.
   - Cooperative deadlines stop new attempts; they never preempt an in-flight
     callback or disposition.

### What "zero-copy" means here

The library does not allocate or copy a payload buffer on receive, and it does
not copy a whole payload into a staging buffer.

- Scalar reads, built-ins, and typed loads are zero-copy.
- A user selector that builds a `std::string`, a managed object, or another
  owned value may copy by definition; that operation is explicit and outside
  the transport guarantee.

## Common semantics

| Stage                            | Contract                                                                                                                                                                                                              |
| -------------------------------- | --------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| Acquire                          | One receive acquires exactly one slot. No prefetch. A successful receive is the slot's lease.                                                                                                                         |
| Filter                           | Runs while the slot is held. Rejection releases the slot. A filter exception releases the slot and propagates.                                                                                                        |
| `Take(n)`                        | Counts messages that pass the preceding conditions. `Take(0)` acquires nothing.                                                                                                                                       |
| Attempt budget                   | Bounds receive attempts, including rejected and empty scans. It is not a match limit.                                                                                                                                 |
| Action                           | Runs while the slot is held. It may read bytes and run built-ins. Only C++ has explicit retention (`pin`) in the legacy `borrow_ref` terminal.                                                                        |
| Disposition                      | `Ack` releases and continues; `AckAndStop` releases and stops; `Requeue` appends the same `(len, slot)` as a new publication event and stops. The borrow scope ends before disposition.                               |
| Terminal                         | Releases every slot it still owns before returning or exposing an owned result. Callback stop, callback error, cleanup failure, and failed requeue are distinguished.                                                 |
| Deadline                         | Checked at attempt boundaries. Precedence: satisfied `Take`, cancellation/stop, deadline, attempt budget. Never preempts an in-flight receive, callback, or disposition.                                              |
| `Empty`                          | An observation, not end-of-stream. A blocking terminal backs off; a `try_` terminal returns.                                                                                                                          |
| `Removed`                        | An observation, not a global snapshot. A final drain needs publisher and requeuer quiescence.                                                                                                                         |
| `Corrupt`, `Forked`, `Exhausted` | Terminal faults for that run. The token is not retried.                                                                                                                                                               |
| Cancellation                     | Checked between acquisitions and in backoff, never inside a callback.                                                                                                                                                 |
| Multiple consumers               | Independent cursors compete. No broadcast, fairness promise, or cross-consumer ordering.                                                                                                                              |
| Retention                        | A retained C++ handle pins its slot. Enough retention can exhaust the free queue; that is an availability failure, not a safety one. Rust retention is the existing raw `Message` API; C# has no pin in this release. |
| Same-channel relay               | A callback that publishes to the same channel while holding a slot can deadlock under backpressure. Use a second channel or copy out first; no API can bound arbitrary callbacks.                                     |
| Requeue                          | A new tail publication event of the same payload. Requeue may duplicate processing. It never copies, never falls back to release, and is not crash recovery. A consumer that dies before requeue loses its message.   |

### Ordering

Ordering is: take, stop, attempt budget, receive.

- `Removed` is returned after the queue's current messages drain; a reservation
  admitted before retirement may publish later.
- `Empty` ends one `try_` run, not the stream.

## C++20

The C++20 layer is a separate header, `mpmc/shm_fluent.hpp`, with its own Bazel
target and installed CMake interface target `mpmc::mpmc_fluent`. The existing
C++17 header `mpmc/shm.hpp` is unchanged, including its byte output and its raw
`message` pointer view.

### Separate fluent channel

The fluent layer does not adopt a raw `mpmc::shm::channel&`. The raw wrapper
owns the C handle and a `live_count`; its close policy aborts on a live message.
Instead, `mpmc::shm::fluent::channel` connects through the C API and owns a
shared state object:

- the state owns the C handle and the mapping until the last recipe, terminal,
  or pinned borrow releases it;
- `connect`/`try_connect` use the same name, config, trust, and generation rules
  as the C API;
- `capacity`, `slot_size`, `generation`, `outstanding`, and
  `recycle_failures` are informational;
- `consume()` returns a lazy recipe that keeps the state alive;
- close is deferred until the last state reference; no data-path lock is added.
  The C lifecycle may take its normal locks during final close, outside the data
  path.

The raw C++17 `channel` and the fluent channel may attach to the same named
channel as independent handles. Do not destroy the raw handle concurrently with
a fluent operation on that handle; they are separate mappings and separate
lifetimes.

### `borrow_ref`

`borrow_ref` is a non-copyable, non-movable, `final` view valid only for the
duration of the terminal callback. Its destructor is private; the terminal is
the only owner. The public surface is:

```cpp
class borrow_ref final {
 public:
  std::size_t size() const noexcept;
  bool empty() const noexcept;
  std::byte at(std::size_t i) const;       // bounds-checked; throws std::out_of_range
  std::byte operator[](std::size_t i) const;
  std::uint64_t hash() const;              // FNV-1a 64
  std::strong_ordering compare(const borrow_ref& other) const;
  std::size_t find(std::byte value) const;
  bool starts_with(std::span<const std::byte> prefix) const;
  std::uint32_t crc32() const;             // reflected IEEE CRC-32
  template <std::integral T> T load(std::size_t offset) const;
  template <std::integral T> T load_le(std::size_t offset) const;
  template <std::integral T> T load_be(std::size_t offset) const;
  template <typename F> void for_each_byte(F&& visitor) const;

  // One-shot: transfers the lease to a retainable pinned_borrow.
  [[nodiscard]] std::optional<pinned_borrow> pin() && noexcept;
};
```

There is deliberately no `data()`, `span()`, `string_view`, `begin()`, `end()`,
public iterator, pointer, or reference-returning access.

- `at` and `operator[]` return `std::byte` by value. `at` checks bounds and
  throws `std::out_of_range`; after `pin()` or after the terminal disposed the
  message, reads throw `std::logic_error`.
- `for_each_byte` passes each byte by value and `pin()` fails for the dynamic
  extent of the visit, so a visitor cannot recycle the slot underneath the loop.
- A visitor parameter declared as `const std::byte&` binds to a temporary; do
  not retain its address.
- A `borrow_ref` is confined to its callback thread: concurrent use of one
  `borrow_ref` from multiple threads is not supported, even if the callers join
  before the action returns. The visit guard is intentionally a plain flag; the
  callback contract supplies the required external serialization.
- A read already in a forked child may observe inherited, reused, or torn bytes;
  a callback must not fork.
- Typed loads use a checked fixed-size `memcpy` and never form an unaligned
  typed pointer.

### C++ language boundary

- A user can store `&borrow_ref`, `std::addressof(borrow_ref)`, a reference, or a
  lambda capture. Using it after the callback is undefined behavior. C++ cannot
  reject that at compile time; there is no borrow-checked subset in C++20/23.
- The private destructor prevents `b.~borrow_ref()` and `std::destroy_at(&b)`;
  the deleted copy/move and non-trivial destructor block `std::bit_cast` of the
  façade. These are defense in depth, not a security boundary.
- The supported API returns no payload address. `pin()` is the supported
  retention mechanism in the legacy terminal. A deliberate language-level trick
  such as a pointer to a private member through an explicit-instantiation access
  exemption is outside the claim and is trusted code.
- `disposition_borrow` contains the read-only payload pointer and length needed
  by its scalar helpers but no token or state owner; a deliberate
  `reinterpret_cast` of its object representation can recover that pointer, but
  cannot pin, recycle, or transfer the token. That object-representation access
  and an escaped facade reference are outside the supported contract.

### `pinned_borrow`

`pinned_borrow` is move-only and owns the received message token plus a state
reference:

```cpp
class pinned_borrow final {
 public:
  pinned_borrow(pinned_borrow&&) noexcept;
  pinned_borrow& operator=(pinned_borrow&&) noexcept;
  pinned_borrow(const pinned_borrow&) = delete;
  ~pinned_borrow() noexcept;

  std::size_t size() const noexcept;
  bool empty() const noexcept;
  std::byte at(std::size_t i) const;
  std::byte operator[](std::size_t i) const;
  // hash, compare, find, starts_with, crc32, load/load_le/load_be

  bool valid() const noexcept;
  [[nodiscard]] status release() noexcept;   // idempotent; invalid after release/move
};
```

- The slot is out of the free queue while a pinned handle exists.
- `pin()` is one-shot. A second call returns `std::nullopt`.
- `release()` is idempotent. A moved-from or already-released handle returns
  `status::invalid`; a forked handle returns `status::forked` without recycling.
- The destructor is `noexcept`, never aborts, and releases best-effort. A failed
  release is counted in `channel::recycle_failures()` and never retried.
- A pinned borrow keeps the fluent channel state alive. Final close is deferred
  until the last pinned borrow and the channel object release the state.
- `outstanding()` reports retained handles. Retention can exhaust capacity; that
  is an availability failure, not corruption.
- The C token is process-scoped; it has no thread affinity. A distinct pin may
  be moved/released/destroyed on another thread when that object is not used
  concurrently and the handle is not concurrently closed.

### Conditions and terminals

V1 offers built-in destructive conditions, not arbitrary C++ predicates taking
`const borrow_ref&`:

```cpp
ch.consume()
  .keep_if_first_byte(tag)
  .keep_if_length_at_least(4)
  .take(5)
  .for_each_borrowed([](fluent::borrow_ref& b) -> fluent::flow {
      for (std::size_t i = 0; i < b.size(); ++i) {
          consume(b.at(i));
      }
      return fluent::flow::next;
  });
```

- `keep_if_first_byte`, `keep_if_length_at_least`, `keep_if_length_range`,
  `keep_if_prefix`, and `keep_if_contains` are conjunctive. Repeated
  length/contains conditions AND; repeated prefixes must be compatible.
- Detected contradictions (conflicting first bytes, prefix versus first byte,
  inverted length bounds, or a prefix/needle longer than the maximum length)
  return `drain_status::invalid` before any receive, so no message is destroyed.
  This is not a general satisfiability check: other conjunctions can still be
  unsatisfiable and will drain. Signed negative counts throw
  `std::invalid_argument` before the run.
- Arbitrary filtering is done inside the action, which has the same
  `borrow_ref`. Skipping work in an action is not a filter: it already counts
  toward `take`.
- `take(n)` counts matches after conditions. `take(0)` performs no receive.
  `attempt_budget(n)` bounds receive calls and empty scans. A
  `fluent::stop_token` (from `fluent::stop_source`) and an optional `stop_when`
  predicate are checked between attempts, never inside an action.
- `for_each_borrowed` blocks with yield/backoff; `try_for_each_borrowed`
  performs a bounded, non-blocking scan (default `capacity() + 1` receive calls).
  Both return a `drain_result` with attempt, receive, match, release,
  cleanup-failure, transfer, receive-status, release-status, and take-satisfied
  fields. On a normal return, `receives == releases + transfers +
cleanup_failures`; a fork-abandoned token is a cleanup failure because no
  native release is attempted after fork.
- The terminal copies or moves its immutable plan into a local before invoking
  the action. Resetting or rebinding the recipe from a callback cannot change
  the handle used for release.
  - A recipe copy is a plan copy; it is not a cursor and does not fork a
    stream.
  - A stored `std::function` stop predicate is copied during that snapshot, so
    its copy/move/destructor must not reenter the recipe or channel.
- The legacy action returns `flow` (`next` or `stop`). A callback exception
  releases the slot and propagates; a pin transfers responsibility. A release
  failure after an exception is counted on the state, not returned through the
  exception.
- The 0.3.0 `for_each_disposition`/`try_for_each_disposition` terminals take a
  `disposition_borrow&` and return `disposition::ack`, `ack_and_stop`, or
  `requeue`. `disposition_borrow` has the same read surface as `borrow_ref` but
  deliberately no `pin()` and no conversion to `borrow_ref`.
  - A successful requeue stops with `drain_status::requeued`; a failed requeue
    stops with `cleanup_failure` and keeps the native `requeue_status`.
  - `receives == releases + requeues + transfers + cleanup_failures` on normal
    returns.
- `deadline(time_point)` and `timeout(duration)` add a cooperative monotonic
  deadline. A blocking terminal caps after a deadline; `timed_out` is a normal
  observation. Deadlines never preempt an action or disposition.

C++20 is sufficient. The Bazel target carries `-std=c++20` itself (Bazel
`copts` are not transitive), and the installed CMake target uses `cxx_std_20` on
an `INTERFACE` target. The C++17 warning, ODR, linked-consumer, and install
checks remain green.

### Measured C++ overhead

`bench/shm/fluent_bench.cpp` pre-fills a real named channel and times only the
consume side.

- On the local macOS M3 Max pilot (64 slots, 1 MiB payload, single-process
  1P1C, three repetitions), the raw byte loop had a median of about 18.6 GiB/s
  and `borrow_ref::for_each_byte` about 18.0 GiB/s.
- The FNV built-in was about 0.91 GiB/s versus 0.90 GiB/s for the same FNV loop
  over the raw span.
- A per-byte `borrow_ref::operator[]` loop is scalar and measured about
  1.1 GiB/s; it is bounds-checked, and the compiler did not vectorize that
  indexed loop in the pilot. The proxy is not inherently unvectorizable, but the
  pilot provides no evidence that a scalar indexed loop matches a raw span.
- Tight scans should use `for_each_byte`, a built-in, or typed loads.
- These are pilot numbers, not a CI performance gate; the benchmark target is
  opt-in (`//bench:shm_fluent_bench`).

## C# 15 / .NET 11

The fluent surface is a `ref struct` façade over the existing native receive
path. It does not expose a public `ReadOnlySpan`, `ReadOnlyMemory`, or
`IEnumerable`.

### `ShmBorrow`

```csharp
public readonly ref struct ShmBorrow
{
    public int Size { get; }
    public bool IsEmpty { get; }
    public byte At(int index);
    public ulong Hash();
    public int Compare(in ShmBorrow other);
    public int Find(byte value);
    public bool StartsWith(ReadOnlySpan<byte> prefix);
    public uint Crc32();
    public ushort LoadUInt16(int offset, bool littleEndian = true);
    public uint LoadUInt32(int offset, bool littleEndian = true);
    public ulong LoadUInt64(int offset, bool littleEndian = true);
}
```

- The private payload span is never exposed; the constructor is internal.
- There is no public constructor. A caller cannot construct one from arbitrary
  memory. `default(ShmBorrow)` is a legal empty façade: `Size == 0`, `IsEmpty`,
  and `At` throws.
- `At` is bounds-checked and returns a byte by value. Built-ins and typed loads
  use the private span internally.

### Recipes and terminals

```csharp
public delegate bool ShmBorrowPredicate(scoped ShmBorrow payload);
public delegate ShmFlow ShmBorrowAction(scoped ShmBorrow payload);

channel.Consume()
       .KeepIf(static payload => payload.Size != 0)
       .Take(5)
       .ForEach(static payload =>
       {
           Consume(payload.At(0));
           return ShmFlow.Continue;
       });
```

- `ShmConsume` is a `ref struct` recipe; `KeepIf` and bounded `Take` return new
  recipes. V1 has no `Select`, `DrainInto`, `IEnumerable`, `GetEnumerator`, or
  `MoveNext`.
- `KeepIf` and the terminals use custom delegates with a `scoped ShmBorrow`
  parameter. The parameter cannot be returned or captured. `Action<T>`/`Func<T>`
  are not used, so an `async void` lambda cannot masquerade as a terminal
  callback.
- `Take(0)` does no receive. `AttemptBudget` bounds empty scans; a
  `CancellationToken` is checked between attempts; `ForEach` blocks with
  yield/backoff, `TryForEach` returns. `WithTimeout(TimeSpan)` adds a monotonic
  `Stopwatch` deadline and a normal `TimedOut` status.
- The legacy terminal calls `ShmChannel.TryReceive<TState>` once per message.
  That path acquires one native handle lease, delivers the payload, releases the
  token, and releases the lease. The disposition terminal uses a dedicated path
  that holds the same lease from pop through callback and requeue/release, even
  if the callback disposes the channel. A cleanup failure throws `ShmException`;
  a callback exception releases and rethrows.
- `TryForEachDisposition`/`ForEachDisposition` take a scoped `ShmBorrow` and
  return `ShmDisposition.{Ack, AckAndStop, Requeue}`.
  - A successful requeue stops with `ShmDrainStatus.Requeued`; a failed requeue
    throws with the native status.
  - An invalid enum result releases once and throws.
  - `ShmDrainResult.Requeues` counts successful requeues.
  - The disposition path holds one `SafeHandle` lease from pop through the
    callback and the single native disposition, even if the callback disposes
    the channel.

### Safety boundary

Safe C# code cannot obtain a payload pointer, span, or reference through this
API, and cannot retain `ShmBorrow` beyond the callback:

- `ref struct` cannot be boxed, stored in a class field, captured by a lambda,
  or cross `await`;
- `scoped` prevents returning or ref-storing the parameter;
- the constructor is internal;
- no public span is exposed.

The residual escape hatches are `unsafe`, `Unsafe`, `MemoryMarshal`,
reflection, and `InternalsVisibleTo`. They are outside safe code and are TCB.

The public package grants no `InternalsVisibleTo`. Compile-fail tests cover
returning and capturing a `ShmBorrow`; `default` is tested as an empty value,
not a failure.

## Rust

The Rust fluent surface never exposes `Message`; the raw `try_recv`/`Message`
lease remains the manual zero-copy, retention-capable API.

```rust
#[must_use]
channel.consume()
    .keep_if(|bytes: &[u8]| !bytes.is_empty())
    .take(5)
    .try_for_each(|bytes: &[u8]| -> ControlFlow<()> {
        consume(bytes);
        ControlFlow::Continue(())
    })?;
```

- `Consume<'a, F>` holds `&'a Channel`, so the channel cannot be dropped during
  the terminal. `ByteFilter` is implemented for every
  `for<'m> Fn(&'m [u8]) -> bool`; `keep_if` composes filters without allocation
  or dynamic dispatch.
- `keep_if` is destructive. `take` counts matches. `attempt_budget` and a
  `&AtomicBool` stop flag bound rejected/empty scans.
- `try_for_each` is non-blocking and bounded; `for_each` blocks with
  yield/backoff. Both release the slot internally, including on panic, through
  `Message`'s drop guard.
- `DrainOutcome<E>` counts attempts, receives, matches, releases, and the
  `ControlFlow::Break` value. `DrainError<E>` distinguishes receive, release, and
  combined stop/release failure. Both are `#[must_use]`.
- The callback is `for<'m> FnMut(&'m [u8]) -> ControlFlow<E>`. Safe code cannot
  retain the slice; a raw address can be formed as a value, but dereferencing it
  later requires `unsafe`. `compile_fail` doctests pin the lifetime bound.
- `for_each_disposition`/`try_for_each_disposition` use a non-generic
  `Disposition::{Ack, AckAndStop, Requeue}` result and return
  `DispositionOutcome`. A successful requeue stops with `DrainStatus::Requeued`;
  a failed requeue returns `DrainError::Requeue` with a `DrainSnapshot` of the
  counters reached before the failure. `deadline(Instant)` and `timeout(Duration)`
  add a cooperative monotonic deadline; existing terminals honor it when set.
- V1 has no `project`/`try_collect` materializer. A caller can build its own
  result in the callback. That is an explicit user operation, not a transport
  copy. Panic unwinding releases through `Drop`; `panic=abort` is the crash
  class.

## C11

No fluent API is added in 0.2.0 or 0.3.0. The trusted token API remains:

- `mpmc_shm_try_reserve` / `publish` / `cancel`;
- `mpmc_shm_try_recv` / `release`;
- single-use tickets/messages, status codes, and the same-UID trust contract.

C has no type system or destructors that can make a freely retainable zero-copy
view safe. The fluent surface is C++20, Rust, and C#; C uses manual zero-copy
leases under the token contract. This is an explicit scope decision, not a claim
that C is equally safe.

## Fork and lifecycle

The C layer owns the authoritative process fork epoch. The fluent C++ state
reads `mpmc_shm_fork_epoch()`; that read-only pointer has static storage in the
loaded native library and is `NULL` only when `pthread_atfork` registration
failed, in which case connect returns `unsupported` before creating a handle.

The pointer does not keep the library loaded. Resolution must reach the same
native instance as the C calls; a second copy of the library has its own epoch.
This avoids a second, header-local epoch.

- An inherited handle fails closed for disposition: `pin()` returns `nullopt`,
  `pinned_borrow::valid()` is false, and `release()` returns `forked`.
- Read methods on an inherited view do not consult the epoch; a callback must
  not fork. A read already in a forked child may observe inherited, reused, or
  torn bytes. The terminal reports `forked` unless a stop check returns
  `stopped` first.
- A single-threaded child may close/reconnect. `try_connect` replaces a forked
  `out` on success.
- A multithreaded child must `exec` or `_exit`. A callback must not fork; a raw
  fork bypass and any execution that resumes a callback in a multithreaded
  child are outside the contract.
- Do not unload a library after channel use; the registered atfork callback
  would become invalid.

Final close is deferred until the last state owner. It may take native lifecycle
locks and run on whichever thread drops the last owner; that is outside the
receive path.

Crash, `abort`, a failed release, or a failed dispose can abandon a lease and
leak a slot for that generation. This is the existing availability failure, not
memory corruption.

## Safety claims

- The kernel ABI and mapping format are unchanged.
- The transport makes no payload copy on receive.
- The steady-state C++/Rust receive/filter/action/recycle path adds no mutex,
  payload allocation, or explicit syscall on audited builds. Blocking backoff,
  exception handling, C# handle leases, and final close are outside that
  sentence.
- C++: each supported operation is memory-safe when used within its documented
  callback scope and the cooperative-peer contract. The supported surface has no
  payload-address accessor.
  - C++ cannot statically prevent retaining `&borrow_ref` or a reference to it;
    using one after its lifetime is undefined behavior.
  - `pin()` is the supported retention mechanism.
  - Private member-pointer tricks are TCB.
- C#: safe code cannot obtain a payload pointer/span/reference through the
  fluent surface or retain `ShmBorrow` beyond the callback, excluding `unsafe`,
  `Unsafe`, `MemoryMarshal`, reflection, and `InternalsVisibleTo`.
- Rust: safe code cannot retain the payload beyond the callback; `as_ptr()`
  produces a raw pointer that requires `unsafe` to dereference. `mem::forget` on
  the raw `Message` remains a capacity leak, not a safety failure.
- Lean proves slot ownership and FIFO order in the abstract sequential model.
  The wrappers, FFI, compilers/runtimes, POSIX mappings/lifecycle, atomics and
  weak memory, hardware, and cooperative peers are TCB. The wrappers are not
  formally verified.
- No lock-freedom, wait-freedom, or liveness theorem is claimed for the fluent
  layer. The kernel's existing progress statement is unchanged. Blocking
  callbacks, same-channel relay, hostile peers that rewrite a pinned payload, and
  a peer that truncates the backing file (SIGBUS) remain outside the guarantee.
- 0.3.0 requeue is a cooperative retry: it can duplicate processing and external
  side effects. It does not recover a crashed consumer's loan, does not provide
  at-least-once or exactly-once delivery, and does not reclaim a paused consumer.
  Deadlines are cooperative and do not revoke a borrow.

## Verification gates

1. C++20 compile/consumer tests: GCC 13, Clang 18, Apple Clang; C++17 raw
   header and linked-consumer jobs unchanged.
2. Compile-fail tests: C++ no `data`/span/iterator/address-of-element/
   `bit_cast`/copy/move/construction/early destruction/lvalue pin/`stop_flag`;
   a positive control records the known reference-escape limitation. C# scoped
   `ShmBorrow` return/capture; Rust `compile_fail` slice-retention doctest.
3. Fault/lifetime tests, completed subset: callback throw with successful
   cleanup, pin transfer and move, recipe reset/rebind inside a callback, stop
   token, cancellation, removal, fork, cross-thread pin, retention, and channel
   destruction.
   - Native release-fault injection is not implemented: no test seam exposes
     `INVALID`/`FORKED`/`EXHAUSTED` release failures from the existing C ABI.
   - The failure policy is enforced in code, not demonstrated by a
     fault-injected test.
4. Conformance: empty/binary, FIFO, odd tails, size boundaries,
   filter/stop/take/budget, retirement, and backpressure in each language.
5. Allocation and lock audit (manual code inspection, not an automated gate):
   no per-message hidden allocation or data-path lock calls; C# uses one native
   handle lease per message and no per-message managed allocation in the terminal
   with static delegates.
   - The C# CRC table is warmed with `RuntimeHelpers.RunClassConstructor` in
     terminal setup before the first receive; that setup may allocate or take
     runtime locks, but it is not a per-message cost.
6. Performance, completed subset: the C++ `fluent_bench` pilot compares
   `borrow_ref` indexed access, `for_each_byte`, and FNV hash against raw byte
   access. It does not benchmark typed loads.
   - Rust `Consume` vs raw `Message`, C# `ShmBorrow` vs the legacy span callback,
     small-message throughput, tail latency, contention, and multi-thread scans
     are planned and not yet recorded in a cross-language matrix.
   - The pilot sets no threshold and is not a CI gate.
7. Existing Lean/axiom and CBMC checks rerun. 0.3.0 adds an abstract requeue
   transition to `Mpmc/Shm.lean` and proves token consumption, payload
   stability, tail append, queue partition, and horizon-failure leakage.
   - The C requeue path is tested, not proved end to end; no new CBMC
     end-to-end harness is claimed.
   - A wrapper model is optional and must not be described as a binding proof.
8. Install/consumer jobs: C++20 header and `mpmc::mpmc_fluent` CMake interface;
   C++17 raw header unchanged; Rust crate staging; C# package smoke.
9. Full CI matrix green; squash merge after review.

## Deferred

- C fluent view or terminal.
- C++ generic `project<T>`, materializers, public iterators, `unsafe_span`, and a
  C++20/23 pointer-free iterator.
- C# `Select`, `DrainInto`, `IEnumerable`, and pin/retention.
- Rust `project`/`try_collect` materializers and pin/retention in the fluent
  layer.
- Producer fluent surfaces.
- Wrapper formal verification, a Lean model of the terminal, and any
  weak-memory/liveness claim.

## Compatibility

- Version: additive minor releases 0.2.0 and 0.3.0.
- Kernel ABI, mapping layout, status values, and C++17/C raw APIs unchanged. New
  C entry points are additive.
- The new `mpmc_shm_fork_epoch()` getter is additive; it exposes a read-only
  process epoch pointer and does not change the mapping or status values.
- C++20 fluent header and target are opt-in; C++17 consumers are unaffected.
- Rust and C# additions are additive; existing `Message`/`TryReceive` APIs
  remain.
- 0.3.0 adds `mpmc_shm_requeue`, `mpmc_shm_remove_if_generation`, and
  `mpmc_shm_atomic_backend_class`, plus `for_each_disposition`-style terminals
  and cooperative deadlines. Existing terminals and terminals without a deadline
  behave exactly as before.
- C++ `fluent::drain_result` gained trailing `requeues` and `requeue_status`
  fields. Positional aggregate initialization with the old field count still
  compiles, but a structured binding that names every old field and the result
  object layout change.
  - Recompile C++ consumers; do not rely on the old binary layout.
  - Rust uses a separate `DispositionOutcome`; C# appends an init-only
    `Requeues` property and keeps the positional record shape.
- C# validates the legacy native exports during compatibility setup and validates
  the three additive exports only before a disposition, fenced removal, or
  backend query. An old native library can still serve legacy operations; a new
  operation fails before popping a message if the additive exports are absent.

## See also

- [Cooperative disposition](disposition.md)
- [Shared-memory design](shared-memory-design.md)
- [Proof design](proof.md)
- [Shared-memory concept](../concepts/shared-memory.md)
- [C++ API](../bindings/cpp.md), [Rust API](../bindings/rust.md),
  [C# API](../bindings/csharp.md)
