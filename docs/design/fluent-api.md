# Fluent zero-copy consumers

Status: design for the 0.2.0 additive release. The target branch is
`dev/fluent-api`.

This document freezes the fluent consumer contract before implementation. It
does not add a queue algorithm, change the kernel ABI, or change the existing
C++17, C, or raw binding surfaces.

## Scope

The release adds a fluent consumer API for:

- C++20, in a separate header and separate Bazel/CMake target;
- Rust, in the existing `mpmc_lean::shm` module family;
- C# 15 / .NET 11, in the existing `Mpmc.Lean` package.

C remains the trusted raw API. C++17 remains the existing raw wrapper. No
fluent API is added to C in this release.

The API is consumer-only. Producers continue to use the existing
`send_with`/`try_reserve` paths. The fluent consumer is an additive façade over
the existing channel; it does not replace or reimplement the kernel.

## Hard rules

1. The transport makes no payload copy on receive. A filter or action reads the
   published bytes in place. A user may explicitly construct an owned result;
   that is not a transport copy.
2. There is no lock in the data path. Atomics and the existing single-use
   token disposition are allowed.
3. The fluent API exposes no payload pointer, span, iterator, or
   reference-returning access. A user cannot retain a payload view beyond the
   call in which it is valid.
4. Empty payloads are delivered. `0` is a valid message length.
5. A filter is destructive: a rejected message is released and is unavailable
   to every consumer.
6. Every acquired message is released exactly once on normal return, callback
   error, and unwind. A release failure consumes the token and may leak the
   slot for that generation; it is reported where the API can report it and is
   never retried.
7. `Take` counts matches. It is separate from an attempt budget that bounds
   scans over rejected or empty traffic.
8. Safety is not documentation-only. C# and Rust enforce it in safe code;
   C++ enforces it through a pointer-free API and explicit pinning. C is
   excluded from the safe fluent surface.

### What "zero-copy" means here

The library does not allocate or copy a payload buffer on receive, and it does
not copy a whole payload into a staging buffer. Scalar reads, byte-at-a-time
access, and library fast paths are zero-copy. A user selector that builds a
`std::string`, a managed object, or another owned value may copy by definition;
that operation is explicit and outside the transport guarantee.

## Common semantics

| Stage | Contract |
|---|---|
| Acquire | One receive acquires exactly one slot. No prefetch. A successful receive is the slot's lease. |
| Filter | Runs while the slot is held. Rejection releases the slot. A filter exception releases the slot and propagates. |
| `Take(n)` | Counts messages that pass the preceding filters. `Take(0)` acquires nothing. |
| Attempt budget | Bounds receive attempts, including rejected and empty scans. It is not a match limit. |
| Action | Runs while the slot is held. It may read bytes and run built-ins. It may explicitly pin/retain only where the language API says so. |
| Terminal | Releases every slot it still owns before returning or exposing an owned result. Callback stop, callback error, and cleanup failure are distinguished. |
| `Empty` | An observation, not end-of-stream. A blocking terminal backs off; a `try_` terminal returns. |
| `Removed` | An observation, not a global snapshot. A final drain needs producer quiescence. |
| `Corrupt`, `Forked`, `Exhausted` | Terminal faults for that run. The token is not retried. |
| Cancellation | Checked between acquisitions and in backoff, never inside a callback. |
| Multiple consumers | Independent cursors compete. No broadcast, fairness promise, or cross-consumer ordering. |
| Retention | A retained handle pins its slot. Enough retention can exhaust the free queue; that is an availability failure, not a safety one. |
| Same-channel relay | A callback that publishes to the same channel while holding a slot can deadlock under backpressure. Use a second channel or copy out first; no API can bound arbitrary callbacks. |

## C++20

The C++20 fluent layer is a separate header, `mpmc/shm_fluent.hpp`, with its own
Bazel target and installed CMake interface target. The existing C++17 header
`mpmc/shm.hpp` is unchanged, including its byte output and its raw `message`
pointer view.

### Separate fluent channel

The fluent layer must not adopt a raw `mpmc::shm::channel&`. The raw wrapper
owns the C handle and a `live_count`; its close policy aborts on a live message.
A fluent recipe or retained borrow that held a raw `channel&` could dangle when
the channel was moved or destroyed.

Instead, `mpmc::shm::fluent::channel` connects through the C API and owns a
shared state object:

- the state owns the C handle and the mapping until the last recipe, terminal,
  or pinned borrow releases it;
- `connect`/`try_connect` use the same name, config, trust, and generation
  rules as the C API;
- `capacity`, `slot_size`, and `generation` are informational;
- `consume()` returns a lazy recipe that keeps the state alive;
- close is deferred until the last state reference; no data-path lock is added.
  The C lifecycle may take its normal locks during final close, outside the
  data path.

The raw C++17 `channel` and the fluent channel may attach to the same named
channel as independent handles. Do not destroy the raw handle concurrently with
a fluent operation on that handle; they are separate mappings and separate
lifetimes.

### `borrow_ref` — non-owning, non-storable by contract

`borrow_ref` is a non-copyable, non-movable view valid only for the duration of
the terminal callback.

Public surface:

```cpp
class borrow_ref {
 public:
  std::size_t size() const noexcept;
  std::byte at(std::size_t i) const;       // bounds-checked; throws std::out_of_range
  std::byte operator[](std::size_t i) const;
  std::uint64_t hash() const noexcept;
  int compare(const borrow_ref& other) const noexcept;
  std::size_t find(std::byte value) const noexcept;
  bool starts_with(std::span<const std::byte> prefix) const noexcept;
  std::uint32_t crc32() const noexcept;

  // One-shot: transfers the lease to a retainable pinned_borrow.
  std::optional<pinned_borrow> pin() &&;
};
```

There is deliberately no `data()`, `span()`, `string_view`, `begin()`, `end()`,
public iterator, pointer, or reference-returning access. `at` and `operator[]`
return `std::byte` by value. `at` checks bounds and throws
`std::out_of_range`; the terminal releases the slot during unwinding.

`borrow_ref` does not own a slot. It is valid only while the terminal holds the
message. A user who stores a `borrow_ref&` beyond the callback has an ordinary
C++ dangling reference; the API exposes no payload pointer or span to make that
retention useful. This is the C++ language boundary, not a hidden library
lifetime rule.

### `pinned_borrow` — explicit retention

`pinned_borrow` is move-only and owns the received message token plus a state
reference:

```cpp
class pinned_borrow {
 public:
  pinned_borrow(pinned_borrow&&) noexcept;
  pinned_borrow& operator=(pinned_borrow&&) noexcept;
  pinned_borrow(const pinned_borrow&) = delete;
  ~pinned_borrow() noexcept;

  std::size_t size() const noexcept;
  std::byte at(std::size_t i) const;
  std::byte operator[](std::size_t i) const;
  // same built-ins as borrow_ref

  bool valid() const noexcept;
  status release() noexcept;   // idempotent; invalid after release/move
};
```

- The slot is out of the free queue while a pinned handle exists.
- `pin()` is one-shot. A second call returns `std::nullopt`. This prevents
  double release and avoids a per-message refcount in the default path.
- `release()` is idempotent. A moved-from or already-released handle returns
  `status::invalid`.
- The destructor is `noexcept`, never aborts, and releases on a best-effort
  basis. A failed release leaks the slot for the generation; it is not retried.
- A pinned borrow keeps the fluent channel state alive. Final close is deferred
  until the last pinned borrow and the channel object release the state.
- `outstanding()` on the channel reports retained handles for diagnostics. A
  retention budget is a caller policy; the queue still fails by capacity
  exhaustion, not by corruption.
- A `forked` handle fails closed. Every operation on a forked handle returns
  `status::forked`; `release` does not recycle across the fork.

The C++ token thread-affinity must be confirmed against the C contract. If the
C token is thread-agnostic, a pinned borrow may be destroyed on another thread;
otherwise the fluent layer must constrain it. This is a release blocker until
verified.

### Filters and terminal

V1 offers built-in filters, not arbitrary C++ predicates taking
`const borrow_ref&`:

```cpp
ch.consume()
  .filter_first_byte(tag)
  .filter_length_at_least(4)
  .take(5)
  .for_each_borrowed([](fluent::borrow_ref& b) -> fluent::flow {
      for (std::size_t i = 0; i < b.size(); ++i) {
          consume(b.at(i));
      }
      return fluent::flow::continue_;
  });
```

- Built-ins: first byte, length range/at least, prefix, contains. They read in
  place and count toward `Take` matches.
- Arbitrary filtering is done inside the action, which has the same
  `borrow_ref`. This avoids exposing a predicate reference that could be stored
  and used after the callback.
- `take(n)` counts matches after built-in filters. `take(0)` performs no
  receive. `attempt_budget(n)` bounds scans and empty polling. A stop predicate
  or stop flag is checked between attempts.
- `for_each_borrowed` blocks with backoff; `try_for_each_borrowed` performs a
  bounded, non-blocking scan. Both return a `drain_result` with attempt,
  receive, match, release, cleanup-failure, and terminal-status fields.
- The action returns `flow` (`continue_` or `stop`). A callback exception
  releases the slot and propagates. A callback that pins transfers the slot to
  the pinned handle; the terminal does not release it again.

C++20 is sufficient. The header uses `std::byte`, `std::span` as an input
parameter for prefix matching, `std::optional`, and the C++20 core language. No
C++23 feature is required. The Bazel target must carry `-std=c++20` itself
(Bazel `copts` are not transitive), and the installed CMake target must use
`target_compile_features(... cxx_std_20)` on an `INTERFACE` target. The C++17
warning, ODR, linked-consumer, and install checks stay unchanged and must remain
green.

## C# 15 / .NET 11

The fluent surface is a `ref struct` façade over the existing native receive
path. It does not expose a public `ReadOnlySpan`, `ReadOnlyMemory`, or
`IEnumerable`.

### `ShmBorrow`

```csharp
public readonly ref struct ShmBorrow
{
    internal ShmBorrow(ReadOnlySpan<byte> payload); // internal only
    public int Size { get; }
    public byte At(int index);                     // bounds-checked
    public ulong Hash();
    public int Compare(in ShmBorrow other);
    public int Find(byte value);
    public bool StartsWith(ReadOnlySpan<byte> prefix); // caller input
    public uint Crc32();
}
```

- The private payload span is never exposed.
- There is no public constructor. A caller cannot construct one from arbitrary
  memory.
- `At` is bounds-checked and returns a byte by value. It does not return a
  reference.
- `StartsWith` takes a caller-owned input span; it is not a payload output.
- `default(ShmBorrow)` has `Size == 0` and `At` throws.
- Built-ins use the private span internally; they do not expose it.

### `Consume`

```csharp
public delegate bool ShmBorrowPredicate(scoped ShmBorrow payload);
public delegate ShmFlow ShmBorrowAction(scoped ShmBorrow payload);

channel.Consume()
       .WhereBytes(static payload => payload.Size != 0)
       .Take(5)
       .ForEach(static payload => { Consume(payload.At(0)); return ShmFlow.Continue; });
```

- `Consume` is a `ref struct` recipe; `WhereBytes` and `Take` return new
  recipes. V1 has no `Select`, `DrainInto`, `IEnumerable`, `GetEnumerator`, or
  `MoveNext`.
- `WhereBytes` takes a custom delegate with a `scoped ShmBorrow` parameter. It
  cannot return or capture the borrow.
- `ForEach`/`TryForEach` take a custom action delegate with a `scoped
  ShmBorrow` parameter and a `ShmFlow` return. `Action<T>`/`Func<T>` are not
  used, so an `async void` lambda cannot masquerade as a terminal callback.
- `Take` returns bounded recipe types; `Take(0)` does no receive. An attempt
  budget and cancellation token bound empty scans and backoff.
- No `allows ref struct` generic state parameters and no `ref`/`out` borrow
  parameters. The delegate is synchronous.
- The terminal holds the native handle lease through the callback and release.
  The existing `ShmChannel.TryReceive<TState>` span callback remains a legacy
  surface; the fluent API uses `ShmBorrow`.

### Safety boundary

Safe C# code cannot obtain a payload pointer, span, or reference through this
API, and cannot retain a `ShmBorrow` beyond the callback:

- `ref struct` cannot be boxed, stored in a class field, captured by a lambda,
  or cross `await`;
- `scoped` prevents returning or ref-storing the parameter;
- the constructor is internal;
- no public span is exposed.

The residual escape hatches are `unsafe`, `Unsafe`, `MemoryMarshal`, reflection,
and `InternalsVisibleTo`. They are outside safe code and are TCB. An analyzer
can flag them, but the API does not rely on the analyzer for its public
contract. Compile-fail tests must cover: returning the borrow, storing it via a
`ref` parameter, capturing it, using it after the terminal, `default`, and
constructing one from a span.

## Rust

The Rust fluent surface never exposes `Message`; the raw `try_recv`/`Message`
lease remains the manual zero-copy API.

```rust
#[must_use]
channel.consume()
    .filter_bytes(|b: &[u8]| !b.is_empty())
    .take(5)
    .try_for_each(|b: &[u8]| -> ControlFlow<MyError> {
        consume(&b[..]);
        ControlFlow::Continue(())
    })?;
```

- `Consume<'a>` holds `&'a Channel`, so the channel cannot be dropped during the
  terminal.
- `filter_bytes` is destructive. `take` counts matches. `attempt_budget` and a
  stop flag bound rejected/empty scans.
- `try_for_each` is non-blocking and bounded; `for_each` blocks with backoff.
  Both release the slot internally, including on panic, via a guard.
- `DrainOutcome` counts attempts, receives, matches, releases, and cleanup
  failures. `DrainError` distinguishes receive, release, callback, and combined
  panic/cleanup failure. Both are `#[must_use]`.
- The callback is `for<'m> FnMut(&'m [u8]) -> ControlFlow<E>`. Safe code cannot
  retain the slice. `as_ptr()` can produce a raw pointer value, but dereferencing
  it requires `unsafe`; the claim is "no safe access after release", not
  "impossible to form a raw pointer".
- V1 has no `project`/`try_collect` materializer. A caller can build its own
  result in the callback. That is an explicit user operation, not a transport
  copy.

## C11

No fluent API is added in 0.2.0. The trusted token API remains:

- `mpmc_shm_try_reserve` / `publish` / `cancel`;
- `mpmc_shm_try_recv` / `release`;
- single-use tickets/messages, status codes, and the same-UID trust contract.

C has no type system or destructors that can make a freely retainable
zero-copy view safe, and a runtime-checked cookie would add per-byte checks and
nonlocal-exit hazards. The 0.2.0 documentation must say plainly: fluent
consumers are C++20, Rust, and C#; C uses manual zero-copy leases under the token
contract.

## Ownership and lifecycle

- The kernel remains the owner of slot state and FIFO order. No new concurrency
  algorithm is introduced.
- The fluent layer owns only a host-language message token/lease for the
  duration of a terminal or a pinned borrow.
- A pinned/retained handle pins the slot and the mapping. It does not publish,
  mutate, or requeue.
- Final channel close is deferred until the last state reference in C++ and the
  last native lease in C#/Rust. Final close may take native lifecycle locks;
  that is outside the data path.
- Crash, `abort`, `fork`, or a failed dispose can abandon a lease and leak a
  slot for that generation. This is the existing availability failure.
- A callback that blocks holds a slot. A callback that publishes to the same
  channel while holding a slot can deadlock under backpressure. Neither is a
  memory-safety failure, and neither can be bounded by the library.

## Safety claims

- The kernel ABI and mapping format are unchanged.
- The transport makes no payload copy on receive.
- The data path adds no lock on supported x86-64 and arm64 LSE builds. Final
  close/lifecycle teardown is excluded.
- Safe C++ code using the fluent API cannot obtain a payload pointer or span
  through the public surface. A `borrow_ref` is non-owning and valid only during
  the callback; a `pinned_borrow` is the explicit retention mechanism. C++
  references to a destroyed façade/borrow are ordinary language-level dangling
  references; they are not made safe by the library.
- Safe C# code cannot obtain a payload pointer, span, or reference through the
  fluent API or retain `ShmBorrow` beyond the callback, excluding `unsafe`,
  `Unsafe`, `MemoryMarshal`, reflection, and `InternalsVisibleTo`.
- Safe Rust code cannot retain the payload beyond the callback; `as_ptr()`
  produces a raw pointer that requires `unsafe` to dereference.
- Lean proves slot ownership and FIFO order in the abstract sequential model.
  The wrappers, FFI, compilers/runtimes, POSIX mappings/lifecycle, atomics and
  weak memory, hardware, and cooperative peers are TCB. The wrappers are not
  formally verified.
- No lock-freedom, wait-freedom, or liveness theorem is claimed for the fluent
  layer. The kernel's existing progress statement is unchanged.

## Verification gates

1. C++20 compile/consumer tests: GCC 13, Clang 18, Apple Clang; C++17 raw
   header and linked-consumer jobs unchanged and byte-identical.
2. Compile-fail tests: C++ `data`/span/iterator/address-of/`bit_cast`; C# ref
   escape/async/default/constructor; Rust borrow escape on MSRV 1.74.
3. Fault injection: receive/release/callback throw/combined failure, disposal,
   move, reentrancy, fork, tiny-queue retention/backpressure.
4. Conformance: mixed-language process tests for empty/binary, FIFO, odd tails,
   size boundaries, filter/stop/take/budget, retirement, and backpressure.
5. Allocation and lock audit: no per-message hidden allocation; no data-path
   lock calls; C# zero-allocation hot path after warm-up.
6. Performance: C++ `borrow` indexed/built-ins vs raw span; Rust `Consume` vs
   raw `Message`; C# `ShmBorrow` vs the legacy span callback; small-message
   throughput, tail latency, contention, scans, and built-ins. Thresholds are
   written before the run; the earlier 1 GiB scan alone is not a gate.
7. Existing Lean/axiom and CBMC checks rerun. No new kernel algorithm is added,
   so no new kernel proof is required; a wrapper model is optional and must not
   be described as a binding proof.
8. Install/consumer jobs: new C++20 header and CMake interface target; C++17
   raw header unchanged; Rust crate staging; C# package smoke.
9. Full CI matrix green; squash merge after review.

## Deferred

- C fluent activation cookie and any C pointer-free runtime view.
- C++ generic `project<T>`, materializers, public iterators, refcounted
  predicates, and `unsafe_span`.
- C# `Select`/`DrainInto`/`IEnumerable` adapters.
- Rust `project`/`try_collect` materializers.
- C++23 `mdspan` accessor alternative.
- Wrapper formal verification and any weak-memory/liveness claim.

## Compatibility

- Version: next additive minor release (0.2.0).
- Kernel ABI, mapping layout, status values, and C++17/C raw APIs unchanged.
- C++20 fluent header is opt-in; C++17 consumers are unaffected.
- Rust and C# additions are additive; existing `Message`/`TryReceive` APIs
  remain.
