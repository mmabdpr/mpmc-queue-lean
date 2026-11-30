# C# bindings design

> **Implementation update (2026-11-29):** The shipped implementation removes
> the striped admission gate and all session finalizers. Each native access
> now holds a documented `SafeHandle.DangerousAddRef`/`DangerousRelease`
> lease; sessions have no finalizers and an abandoned token may leak until
> the channel is removed. Section 3.3 retains the earlier gate design as
> historical rationale; the remaining gate-specific paragraphs were updated
> to the shipped behavior.
> Where this document conflicts with [`csharp.md`](../bindings/csharp.md) or
> [`verification.md`](../operations/verify.md), the latter two describe the shipped
> behavior.

Status: implemented and reviewed; see `docs/bindings/csharp.md` for the user guide.
This document defines the .NET 11 / C# 15 binding
for every public feature of `mpmc-lean`: the in-process bounded MPMC queue and
the same-machine shared-memory channel.

The binding is a projection of the C ABI, not a second implementation. The C
kernel, the shared-memory protocol, its proofs, and its trusted computing base
remain the ones described in [`proof.md`](proof.md) and
[`shared-memory-design.md`](shared-memory-design.md).

## 1. Scope and decisions

### 1.1 Goals

- Safe public C#: callers never write `unsafe`, use pointers, or marshal native
  structures.
- Idiomatic .NET 11 / C# 15: `Span<byte>`, `scoped` callbacks, `Try` methods,
  `IDisposable`, `SafeHandle`, nullable reference types, source-generated
  `LibraryImport`.
- No hidden per-message allocation or payload copy on the zero-copy paths.
- Simple default API for the common producer/consumer case.
- A complete low-level path for callers that need a reservation or received
  message to outlive one method call.
- Correct concurrent disposal and use-after-dispose behavior.
- macOS arm64, Linux x86-64, and Linux arm64 packages. Windows and other RIDs
  fail at first native use with a clear diagnostic; the managed assembly can
  still be loaded.
- Native assets built from the repository's own Bazel target; no copied kernel
  sources.

### 1.2 Non-goals

- Replacing the Lean proof or proving the C# runtime, P/Invoke marshalling, or
  the native shared-memory protocol.
- A managed replacement for the C queue or a managed shared-memory protocol.
- Network IPC, a broker, a daemon, or cross-machine operation.
- A `Memory<T>`/`ReadOnlyMemory<T>` zero-copy message type. A safe managed
  owner cannot revoke spans that were already copied out; this cannot be made
  sound without unsafe code or a copy.
- Automatic crash recovery across a replaced anchor or missing recovery
  witness. The C fail-closed rules remain in force.
- Forking a managed process and continuing managed execution in the child.
- A blocking/async receive primitive. The native hot path is non-blocking;
  callers that need to wait implement a spin with backoff around
  `TryReceive`, or use a copy-out buffer. No hidden helper thread is created.
- Single-file self-extracting native payloads. Use an external native sidecar.

### 1.3 Compatibility

- Target framework: `net11.0`.
- Language version: `15.0` explicitly, so `union`/`closed` remain available
  for future result types without silently changing the language mode.
- SDK: .NET 11.0.100, roll-forward `latestFeature` within .NET 11.
- Package: `Mpmc.Lean`, version aligned with the native release version.
- Namespace: `Mpmc.Lean`.
- Native library: `mpmc` (`libmpmc.dylib` or `libmpmc.so`).

The native and managed artifacts are released together. A caller-supplied
native library through `MPMC_LIBRARY_PATH` is supported for development and
testing, but is not a promise that arbitrary other ABI versions are
compatible.

## 2. Public API

The following is the intended v1 surface. Every public type is in
`Mpmc.Lean`; no public member uses `unsafe`, `nint`, or a pointer.

### 2.1 In-process queue

```csharp
public sealed class MpmcQueue : IDisposable
{
    public MpmcQueue(int capacity);

    public int Capacity { get; }

    public bool TryPush(ulong value);
    public bool TryPop(out ulong value);

    public void Dispose();
}
```

- `capacity` must be a power of two in `[2, 1 << 24]`; otherwise
  `ArgumentOutOfRangeException`.
- A valid capacity for which the native constructor returns `NULL` throws
  `InvalidOperationException` with a message naming allocation and 16-byte
  atomic support. On a Linux arm64 LSE package, a null result can also mean an
  unsupported CPU; the message says so.
- `TryPush` returns `false` when the queue is full or its publication horizon
  is exhausted. The C ABI does not distinguish those cases; the wrapper does
  not invent a distinction.
- `TryPop` returns `false` when the queue is empty or its consumption horizon
  is exhausted. It sets `value` to zero on failure.
- Operations after disposal throw `ObjectDisposedException`.
- The type is thread-safe. `Dispose` is idempotent and safe against concurrent
  producers and consumers; native destruction is deferred until the last
  admitted operation exits.
- No `Count`, `IsEmpty`, or `IsFull` property is exposed: the native ABI has
  no exact snapshot and a derived one would be misleading.

### 2.2 Shared-memory options and status

```csharp
public enum ShmPeers : uint
{
    None = 0,
    SameUid = 1
}

public readonly record struct ShmOptions(
    int Capacity,
    int SlotSize,
    ShmPeers Peers = ShmPeers.None);

public enum ShmStatus : int
{
    Ok = 0,
    Empty = 1,
    NoBuffer = 2,
    TooLarge = 3,
    Exhausted = 4,
    Removed = 5,
    Corrupt = 6,
    Forked = 7,
    Invalid = 8,
    InvalidName = 9,
    InvalidConfig = 10,
    TrustNotDeclared = 11,
    Timeout = 12,
    Busy = 13,
    Mismatch = 14,
    VersionMismatch = 15,
    Permission = 16,
    Io = 17,
    Unsupported = 18,
    NoSpace = 19,
    NotFound = 20,
    NameCollision = 21
}

public enum ShmSendDisposition
{
    None = 0,
    Published,
    Canceled,
    Failed
}

public enum ShmSendStatus
{
    None = 0,
    Ok,
    NoBuffer,
    TooLarge,
    Exhausted,
    Removed,
    Corrupt,
    Forked
}

public enum ShmReceiveStatus
{
    None = 0,
    Ok,
    Empty,
    Exhausted,
    Removed,
    Corrupt,
    Forked
}

public enum ShmCleanupOutcome
{
    NotAttempted,
    Succeeded,
    Failed,
    Unknown
}

public readonly record struct ShmSendResult(
    ShmSendDisposition Disposition,
    ShmSendStatus Status,
    ShmCleanupOutcome Cleanup,
    ShmStatus CleanupStatus)
{
    public bool IsPublished { get; }
    public bool IsCanceled { get; }
}

public readonly record struct ShmReceiveResult(
    ShmReceiveStatus Status,
    ShmCleanupOutcome Cleanup,
    ShmStatus CleanupStatus)
{
    public bool IsDelivered { get; }
}
```

- `ShmOptions.Capacity` is a slot count in `[2, 2^24]` and a power of two.
  `SlotSize` is in `[1, 2^30]`.
- `ShmPeers.None` is the default so a caller cannot accidentally claim a
  trusted peer. `Connect` with `None` returns the native
  `TrustNotDeclared` failure. The same-UID contract is documented at the call
  site, not hidden by a default.
- `ShmStatus` preserves every native numeric value. Unknown future numeric
  values remain representable. Do not reserve an unallocated numeric value for
  a managed-only outcome.
- `ShmSendStatus` and `ShmReceiveStatus` are fixed, nonallocating subsets for
  the hot paths. `CleanupStatus` remains the full native `ShmStatus` because a
  failed recycle can report a status outside the operation's primary subset.
- `ShmCleanupOutcome` distinguishes a cleanup call the wrapper actually
  performed (`Succeeded`/`Failed`), no separate cleanup call
  (`NotAttempted`), and a native internal recycle whose result the ABI does not
  expose (`Unknown`). Thus `CleanupStatus == Ok` is never used to imply an
  unobservable recycle succeeded.
- `ShmReceiveResult.Status == Ok` means a message was delivered; no separate
  `Delivered` boolean is needed. `ShmSendResult.IsPublished` means
  `Disposition == Published && Status == Ok`. The `Canceled` disposition always
  carries `Status == Ok`; its `Cleanup` field describes the cancel attempt.
  `None` is zero in both enums, so `default(ShmSendResult)` and
  `default(ShmReceiveResult)` are never mistaken for success.
- An unknown/impossible primary status from a library call is a
  binding/native version failure and throws `InvalidOperationException`; it
  is not silently collapsed. A token is never retried after a disposition,
  because a valid token may already have been consumed. `CleanupStatus` still
  carries the observed raw status when one is available.
- `TryReceive` `out length` is zero on every non-delivered result.
- A status is not an exception on the hot path. The `Try*` methods return a
  result structure; a callback exception is propagated separately.

### 2.3 Shared-memory channel

```csharp
public sealed class ShmChannel : IDisposable
{
    public static ShmChannel Connect(string name, in ShmOptions options);
    public static bool TryConnect(
        string name,
        in ShmOptions options,
        [NotNullWhen(true)] out ShmChannel? channel,
        out ShmStatus status);

    public static ShmStatus Remove(string name);
    public static ShmStatus Recover(string name);

    public string Name { get; }
    public int Capacity { get; }
    public int SlotSize { get; }
    public ShmGeneration Generation { get; }

    // Copies once. NULL/0 is a valid empty message.
    public ShmSendResult TrySend(ReadOnlySpan<byte> payload);

    // Zero-copy send: the callback writes directly into the reserved slot.
    public ShmSendResult TrySendWith<TState>(
        TState state,
        ShmSpanWriter<TState> writer);

    // Zero-copy receive: the callback reads the published bytes in place.
    public ShmReceiveResult TryReceive<TState>(
        TState state,
        ShmMessageReader<TState> reader);

    // Copy-out receive for asynchronous consumers. destination must be at
    // least SlotSize bytes so a message is never lost because it did not fit.
    public ShmReceiveResult TryReceive(
        Span<byte> destination,
        out int length);

    // Advanced retained-lease API; see section 3.5.
    public ReservationSession CreateReservationSession();
    public ReceiveSession CreateReceiveSession();

    public void Dispose();
}
```

```csharp
public delegate ShmWriteDecision ShmSpanWriter<TState>(
    TState state,
    scoped Span<byte> destination);

public delegate void ShmMessageReader<TState>(
    TState state,
    scoped ReadOnlySpan<byte> payload);

public readonly struct ShmWriteDecision
{
    public bool ShouldPublish { get; }
    public int Length { get; }

    public static ShmWriteDecision Cancel { get; }
    public static ShmWriteDecision Publish(int length);
}

public readonly record struct ShmGeneration(UInt128 Value);
```

`default(ShmWriteDecision)` is `Cancel`; `Publish(0)` publishes an empty
message; `Publish` throws `ArgumentOutOfRangeException` for a negative length.

- `Connect` validates the name and options, then throws `ShmException` on any
  non-OK native result. `TryConnect` returns `false` and the status instead.
  Neither method leaks a handle on failure. A null name is
  `ArgumentNullException`; an invalid UTF-8 name or geometry is reported as
  `InvalidName`/`InvalidConfig` by `TryConnect` and as a `ShmException` by
  `Connect`.
- `Remove` and `Recover` return the native status and preserve `NotFound`.
  A missing object is not silently converted to success; callers that want
  idempotent deletion can compare with `NotFound`. A null name is
  `ArgumentNullException`; an invalid name is returned as `InvalidName`
  without touching native state.
- `TrySend` copies exactly once and never allocates. It calls the native send
  directly, so the native precedence (`Removed` before `TooLarge`) is
  preserved. A native `Invalid` status is a wrapper bug and throws
  `InvalidOperationException` rather than being returned. The cleanup outcome
  is status-specific: `NoBuffer`, `Removed`, `TooLarge`, and `Forked` are
  `NotAttempted`; `Exhausted` and `Corrupt` are `Unknown` because the C
  implementation may have attempted an internal recycle without exposing its
  result; success is `NotAttempted`; `Ok` is not a cleanup operation.
- `TrySendWith` reserves a slot, invokes the writer with the actual slot
  buffer, and then publishes or cancels according to the returned
  `ShmWriteDecision`. `Cancel` produces
  `ShmSendDisposition.Canceled`; a failed recycle is reported separately in
  `Cleanup`/`CleanupStatus`. A returned length outside `[0, SlotSize]` is a
  programming error before publication: negative throws
  `ArgumentOutOfRangeException` and a too-large length returns a `Failed`
  result with `TooLarge` and the explicit cancel outcome in `Cleanup`
  (`Succeeded`/`Failed`); the reservation is cancelled exactly once. A writer exception cancels the reservation and
  is rethrown. A publish status may include an internal recycle attempt that
  the ABI does not report; in that case `Cleanup` is `Unknown`, not
  `Succeeded`. The one-shot callback returns `TooLarge` so a callback writer
  can decline publication without an exception; the retained-session API
  instead throws for an invalid length because the caller can correct it and
  keep the reservation.
- `TryReceive<TState>` invokes the reader on the published bytes, then releases
  the slot. The callback is the only way to obtain a `ReadOnlySpan<byte>` for
  zero-copy receive. A reader exception releases the slot and is rethrown. If
  the reader succeeds but release fails, the result still has
  `Status == Ok`, `IsDelivered == true`, `Cleanup == Failed`, and the release
  failure in `CleanupStatus`. A caller must not process the message twice
  merely because cleanup failed.
- `TryReceive(Span<byte>, out int)` receives, copies into the caller's buffer,
  and releases. It requires `destination.Length >= SlotSize`; otherwise it
  throws `ArgumentException` before receiving, so a valid message is never
  dropped. It reports delivery and cleanup separately in the same way
  (`Cleanup` is `Succeeded`/`Failed` for the explicit release call; it is not
  `Unknown`). This is the async-friendly path. For a large `SlotSize`, prefer
  the callback path rather than allocating a slot-sized destination for a
  small message.
- `ObjectDisposedException` is checked before native status; a disposed
  channel never returns a stale native status.

Cleanup outcomes by path:

| Path | Cleanup outcome |
| --- | --- |
| `TrySend` copy | `NotAttempted` for pre-reserve failures and success; `Unknown` for `Exhausted`/`Corrupt` after a reserve |
| `TrySendWith` writer cancel | `Succeeded`/`Failed` for the explicit cancel call |
| `TrySendWith` publish success | `NotAttempted` |
| `TrySendWith` publish | `Unknown` if `publish` may have attempted an internal recycle; `Succeeded`/`Failed` only for a separately observed cancel |
| `TrySendWith` oversized decision | explicit cancel: `Succeeded`/`Failed` |
| `TryReceive` callback/copy | `Succeeded`/`Failed` for the explicit release; `NotAttempted` if no message was delivered |
| Session `Publish`/`Cancel`/`Release` | as the corresponding explicit native disposition; `Unknown` if the C path may recycle internally |

- The callback parameters are `scoped`. `TState` is an ordinary generic
  parameter and must not use `allows ref struct`; this prevents the compiler
  from allowing a span to be stored in callback state.
- Callbacks must not block forever. A blocked callback holds a slot and keeps
  the mapping open, exactly as a blocked C consumer would.

### 2.4 Diagnostics and ABI

```csharp
public sealed class ShmException : Exception
{
    public ShmStatus Status { get; }
    public int NativeStatusCode { get; }
}

public static class ShmNative
{
    public static uint KernelAbi { get; }
    public static ulong KernelAbi64 { get; }
    public static ulong AtomicAbi { get; }
    public static string StatusText(ShmStatus status);
}
```

- `KernelAbi`, `KernelAbi64`, and `AtomicAbi` are the C getters, not
  reimplemented constants.
- At first shared-memory use, the binding checks that the loaded library
  exports the complete required symbol set, that
  `(KernelAbi >> 28) == 1`, and that `AtomicAbi` is nonzero with exactly one
  bit set. Failure throws `DllNotFoundException` or
  `PlatformNotSupportedException` with the searched RID and path.
- `StatusText` calls `mpmc_shm_strerror` for every native status. It does not
  assign managed-only meanings to native numeric values.
- `ShmException` is one class with a status. A closed exception hierarchy would
  multiply cases without changing what a caller can do; status is the
  actionable datum.

## 3. Ownership, lifetimes, and zero-copy safety

### 3.1 The C# problem

The C API uses single-use tokens. C++ uses move-only RAII and Rust uses
borrowing plus move-only ownership. C# has neither:

- A `ref struct` is copyable. Two copies of a message lease could call
  `Dispose` twice, and the C layer cannot authenticate an already-consumed
  in-range token.
- A `Span<byte>` obtained from a lease can be copied to a local and used after
  the lease is disposed. C# does not invalidate it.
- A `SafeHandle.DangerousAddRef`/`Release` pair per hot call was measured in a
  preliminary Apple M3 Max design spike at roughly 5-6 ns uncontended, but
  about 286-296 ns per operation per thread with four threads on one handle.
  The shipped implementation now uses that lease on every native access. The
  earlier striped gate was 1.09x faster at one thread and 2.05x at four
  threads; it was removed for verifiability, not because the lifetime
  primitive was unavailable.

Therefore the public fast path does not expose an owning span or a token.

### 3.2 Scoped callback lifetime

`TrySendWith<TState>` and `TryReceive<TState>` use `scoped` span parameters.
The compiler prevents the span from being returned or captured by a ref-struct
local, so code that does not use `unsafe`, `System.Runtime.CompilerServices.Unsafe`,
or `MemoryMarshal` escape hatches cannot retain it after the callback returns.
This guarantee depends on the `scoped` delegate parameter and on `TState`
being an ordinary generic (no `allows ref struct`). The binding:

1. admits the operation;
2. reserves or receives the native slot;
3. verifies the native output and length;
4. invokes the callback with the real mapped memory;
5. publishes/cancels/releases exactly once;
6. releases the `SafeHandle` lease in `finally`.

The callback may copy to managed memory, process in place, or hand the bytes to
another API that copies synchronously. It cannot safely cross `await`; callers
that need asynchronous retention use the copy-out receive.

A retained native span used after release while the mapping is still alive is
a logical race: the slot may be overwritten. After the channel is unmapped it
is a native fault that .NET cannot catch. The callback API makes this
unreachable through safe code; the documented copy-out path is the supported
way to retain data.

### 3.3 Historical: striped admission gate (removed)

The shipped code uses per-operation `SafeHandle` leases instead of this gate.
This section records the rejected design and its concurrency obligations.

Each `MpmcQueue` and `ShmChannel` owns a private `SafeHandle` subclass and a
striped admission gate. The handle supplies finalization and native
destruction; the gate supplies cheap per-operation lifetime accounting. Put
the admission gate on the `SafeHandle` subclass itself, and call
`GC.KeepAlive(handle)` in every public method's `finally`. A field reference is
not a GC root while a raw `nint` is inside a P/Invoke; the explicit keep-alive
is part of the lifetime proof, not an optimization.

- The gate has `min(64, nextPowerOfTwo(Environment.ProcessorCount))`
  cache-line-padded cells. Indexing uses
  `Thread.GetCurrentProcessorId() & (cellCount - 1)`, with a managed-thread-id
  fallback. `Enter` returns the cell index; `Exit` and every session use that
  returned index and never recompute it after a possible thread migration.
- `Enter`: `Interlocked.Increment` the cell, then read `closing`. If closing,
  decrement the cell, run the same closing-aware drain notification as
  `Exit`, and throw `ObjectDisposedException`. A rejected entrant can be the
  last person to observe a zero count after `Dispose`; it must not lose the
  final close notification.
- `closing` is set with `Interlocked.Exchange` (or `Interlocked.Or`) and read
  with `Volatile.Read` (acquire), not a plain store/load. This is required for
  the Enter/Dispose Dekker handshake and to avoid store-buffer reordering.
- `Exit`: `Interlocked.Decrement` the same cell. If `closing` is set, take a
  cold slow path: under a private lock, scan all cells with
  `Interlocked.Read`/`Volatile.Read`, and only when **every** cell is zero CAS
  `Open -> Closed` exactly once. Release the lock, then call the close action
  outside it; a single cell reaching zero is not a drained gate.
- `Dispose` sets `closing`, then takes the same slow path. If an operation or
  callback remains admitted, the last exit performs the close. `Dispose` never
  waits, so disposing from inside a callback cannot deadlock.
- The close action is the `SafeHandle.Dispose` call. It runs only after the
  gate is drained and only once. A `SafeHandle` critical finalizer is the
  backstop when the wrapper is abandoned without `Dispose`; it cannot run
  while an admitted call or a retained session keeps the handle reachable.
- New operations after `Dispose` throw. Operations already admitted finish
  with a live mapping; an outstanding retained lease can still publish, cancel,
  read, or release after the channel's logical disposal.
- The native close is a cold operation. If it runs on the thread that dropped
  the last count, it must swallow failures and must not be called under
  `SuppressGCTransition`. This design does not use `SuppressGCTransition`.

The gate algorithm is concurrency-critical; it gets its own stress test
(dispose racing 10k entrants, exactly one close, no lost wakeup, and the exact
interleaving where a rejected entrant is the last observer of a nonzero cell)
plus forced-GC tests while a callback is blocked.

### 3.4 What `Dispose` means

- `MpmcQueue.Dispose`: logical close immediately; native `mpmc_destroy` after
  all in-flight leases. Idempotent.
- `ShmChannel.Dispose`: logical close immediately; native `mpmc_shm_close`
  after all in-flight leases. Closing releases this holder
  and, if it is the last clean holder, performs the normal last-close cleanup.
  It does **not** retire surviving holders: another process can continue to
  send and receive. Explicit retirement is `ShmChannel.Remove`.
- `Dispose` followed by `Remove(name)`: if a callback or lease is still
  admitted, `Remove` observes a live holder and marks retirement; it does not
  unlink immediately. This is expected and tested.
- A channel is not automatically removed by `Dispose`; callers use
  `ShmChannel.Remove` when they want explicit retirement. If it is the last
  holder, normal last-close cleanup may still unlink the object without a
  separate `Remove`.

### 3.5 Retained sessions and SafeHandle leases

`MpmcQueue` and `ShmChannel` also carry a one-way logical-disposed flag. The
flag is set before the owning `SafeHandle` is disposed, and every native
operation checks it before and after acquiring the handle lease. A lease keeps
the mapping alive; it does not by itself admit a new operation after logical
disposal. Session callback cleanup reuses the lease already held by the
callback so it can cancel/release without a new admission.

The native API allows a reservation or received message to outlive one method
call, and the C++/Rust wrappers expose that capability. To cover every public
feature without making span lifetime unsound, v1 adds two reusable reference
types. They are allocated once per session, not per message, and expose payload
access only through scoped callbacks:

```csharp
public sealed class ReservationSession : IDisposable
{
    public bool IsReserved { get; }

    public ShmSendStatus TryReserve();

    // Writes into the real slot. If the callback throws, the reservation is
    // cancelled and the exception is rethrown.
    public void WithBuffer<TState>(
        TState state,
        ShmBufferWriter<TState> writer);

    public ShmSendResult Publish(int length);
    public ShmSendResult Cancel();

    public void Dispose();
}

public sealed class ReceiveSession : IDisposable
{
    public bool HasMessage { get; }
    public int PayloadLength { get; }

    public ShmReceiveStatus TryReceive();

    // Reads the real published bytes. If the callback throws, the message is
    // released and the exception is rethrown.
    public void WithPayload<TState>(
        TState state,
        ShmMessageReader<TState> reader);

    public ShmReceiveResult Release();

    public void Dispose();
}

public delegate void ShmBufferWriter<TState>(
    TState state,
    scoped Span<byte> destination);
```

- Sessions are created by `CreateReservationSession` /
  `CreateReceiveSession`. A channel can have more than one session; each
  session holds its own token, but no lifetime gate count.
- Every session native access holds a `SafeHandle.DangerousAddRef` lease for
  that access. A successful token is held in the session state, but it does
  not keep the mapping alive between calls. If the channel is disposed while
  a token is held, the next operation fails with `ObjectDisposedException`
  before touching native memory; the token may leak.
- A session has the interlocked states `Idle`, `Reserving`, `Receiving`,
  `Held`, `InCallback`, `Publishing`, `Cancelling`, `Releasing`, `Disposing`,
  and `Disposed`, packed with a `DisposeRequested` bit in one `int`. A token
  is held only in `Held`, `InCallback`, or a disposition-in-progress state.
  A `SafeHandle` lease is acquired only for the operation or callback that
  touches native memory and released exactly once in `finally`; no lease spans
  the token's Held lifetime.
- Every session method keeps the session and channel alive through the
  operation. Sessions have **no finalizer**; `GC.SuppressFinalize` is not used.
  An abandoned session can leak its token, but it cannot run native cleanup
  against a mapping that may already be gone.
- Session state and the dispose request share **one** interlocked `int`:
  `state | DisposeRequestedBit`. Every transition CASes the complete word,
  never separate state and flag variables. A concurrent `Dispose` only sets
  the bit; the state owner's final CAS chooses `Idle` when the bit is clear
  and `Disposed` when it is set. A failed final CAS means another actor
  changed the word, so the owner re-reads it and retries the appropriate
  terminal transition. This is what prevents a request from being lost
  between a reusable cleanup and a concurrent `Dispose`.
- Acquisition and disposition are exclusive: `Reserving/Receiving` and
  `Publishing/Cancelling/Releasing/Disposing` are busy states. Any other
  operation that sees a busy state throws `InvalidOperationException` before
  touching native state, except that observing the `DisposeRequested` bit in
  `Idle` or `Held` throws `ObjectDisposedException` and leaves cleanup to
  `Dispose`. A call that observes a busy state with the bit set gets
  `InvalidOperationException`; this is the intended precedence because the
  operation that owns the busy state will complete cleanup. `Held` is published only after the token and payload metadata are
  fully initialized. `Idle` is published only after disposition, lease exit,
  and a final `DisposeRequested` recheck have completed.
- An acquisition that succeeds while the request bit is set must cancel or
  release the just-acquired token, exit its lease, and throw
  `ObjectDisposedException`; it must never return `Ok` to a caller that cannot
  own the token. The `Idle -> Reserving/Receiving` CAS and the lease acquire
  are wrapped so an `ObjectDisposedException` from the lease takes the
  session to terminal `Disposed` before propagating. The session never
  remains busy after a failed admission.
- `WithBuffer`/`WithPayload` require `Held` and atomically move to
  `InCallback`. While `InCallback`, `TryReserve`/`TryReceive`, `Publish`,
  `Cancel`, and `Release` throw `InvalidOperationException` before any native
  call. They never cancel a slot under a live writer/reader. `Dispose` is the
  exception: it sets the request bit and returns. On callback completion the
  callback thread CASes the complete word from `InCallback` to `Held` only
  when the bit is clear; if the bit is set it owns the cleanup and transitions
  through `Disposing` to `Disposed`. Because state and request are one word,
  a request cannot be lost between the callback's completion check and the
  disposer's observation.
- The `SafeHandle` lease is the session's native-lifetime mechanism. It is
  held only for one operation or callback, not across the token's lifetime.
  This removes the finalizer-order dependency: a session can be abandoned
  without cancelling or releasing against a closed mapping.
- When a writer/reader callback throws, the session retains exclusive cleanup
  ownership, records the `Disposing` transition, performs cancel/release,
  exits the lease, and rethrows the callback exception. If no
  `DisposeRequested` bit was set it returns to reusable `Idle`; otherwise it
  publishes `Disposed`. A cleanup failure is documented as a slot leak; it
  must not replace the callback exception.
- `Publish(length)` validates the length **before** the `Held -> Publishing`
  CAS. A negative or too-large length throws `ArgumentOutOfRangeException`
  and leaves the reservation in `Held`; C would consume and recycle it. The
  caller may retry with a valid length or cancel.
- A native `Invalid` disposition is a wrapper bug: the session throws
  `InvalidOperationException` and remains in the in-progress state long enough
  to release the lease; if the native call preserved the token, that slot
  leaks rather than being double-consumed. `Forked` is
  unreachable from managed code and follows the same fail-closed path. Any
  other native disposition (success, `TooLarge`, `Exhausted`, `Corrupt`, ...)
  consumes the token; the session moves to `Idle` and never retries that
  token. A native publish failure that may have attempted an internal recycle
  reports `Cleanup == Unknown`.
- `Dispose` always sets the atomic `DisposeRequested` bit first. If the state
  is `Idle`, it CASes to `Disposed` and terminates. If `Held`, it CASes to
  `Disposing` and cancels/releases. If busy, including `Disposing` and
  `InCallback`, it returns after setting the bit; the owner of that state
  performs cleanup, exits the lease, then atomically chooses `Disposed` when
  the bit is set or `Idle` after rechecking the bit when it is not. If
  `Dispose` races a reusable return to `Idle`, it rechecks the state after
  setting the bit and takes terminal ownership. Only `Disposed` is a no-op for
  a later `Dispose`. An abandoned session is not cleaned up; its token is
  permanently leaked until the channel is removed.
- `ReceiveSession.Release()` returns a `ShmReceiveResult` whose `Status` is
  `Ok` when a valid held message was released; `Cleanup` describes the actual
  recycle call. `PayloadLength` is zero unless `HasMessage` is true;
  `IsReserved` is false unless a reservation is held. Property reads during
  `InCallback` are allowed but return the stable metadata of the held token.
- Existing tokens are not usable after the parent channel is disposed. The
  next operation throws `ObjectDisposedException`; a reserve/receive operation
  already admitted finishes under its lease.
- A retained lease still cannot expose a span outside a callback. This is the
  deliberate C# safety boundary: lease lifetime is retained, payload access is
  scoped.

The state table is:

| Current | Operation | Next | Native call |
| --- | --- | --- | --- |
| Idle | TryReserve/TryReceive starts | Reserving/Receiving | lease acquire |
| Reserving/Receiving | lease acquire throws | Disposed | none; `ObjectDisposedException` |
| Reserving/Receiving | succeeds, no request | Held | reserve/receive |
| Reserving/Receiving | succeeds, request set | Disposing then Disposed | reserve/receive then cancel/release |
| Reserving/Receiving | fails, no request | Idle | lease released; no token |
| Reserving/Receiving | fails, request set | Disposed | lease released; no token |
| Held | WithBuffer/WithPayload | InCallback | none |
| InCallback | returns, no request | Held | none |
| InCallback | returns, request set | Disposing | cancel/release |
| InCallback | throws, no request | Idle | cancel/release; recheck request |
| InCallback | throws, request set | Disposing then Disposed | cancel/release |
| InCallback | Dispose | unchanged + request | none; cleanup after callback |
| Held | Publish/Cancel/Release starts | Publishing/Cancelling/Releasing | none |
| Held | Publish/Cancel/Release returns Invalid/Forked | Disposing then leak | throw; lease released |
| Held | Publish/Cancel/Release consumes token | Idle or Disposing | native call; request rechecked |
| Held | Dispose | Disposing | cancel/release |
| Publishing/Cancelling/Releasing | completes, no request | Idle | native call; lease released; recheck |
| Publishing/Cancelling/Releasing | completes, request set | Disposing then Disposed | native call; lease released |
| Disposing | cleanup completes, no request | Idle | cancel/release; recheck |
| Disposing | cleanup completes, request set | Disposed | cancel/release |
| Idle | Dispose | Disposed | none; no finalizer |
| any busy state | Dispose | unchanged + request | none; deferred |
| any busy state except Dispose | conflicting operation | unchanged | throw before native |
| Disposed | acquire/operation | unchanged | throw `ObjectDisposedException` |
| Disposed | Dispose | unchanged | no-op |

The session types are the advanced API. The common path is two callbacks and
does not allocate a session.

### 3.6 Trust and same-UID contract

The safe shared-memory API depends on the same-UID, protocol-conforming peer
contract stated by the C API and Rust wrapper:

> Every process that can attach is protocol-conforming. It uses this library's
> API, never writes a published payload or a live reservation, never forges a
> token, and never mutates channel metadata. In practice, peers run as the
> same user.

The C object is created `0600`, and attach verifies owner and mode, so other
users cannot join. A malicious or buggy same-UID process is outside the
managed safety guarantee; it can corrupt the queue, return wrong data, or
fault the process (`SIGBUS`/`SIGSEGV`). Safe C# cannot detect that.

The trust declaration is explicit at the call site:

```csharp
var options = new ShmOptions(4096, 64, ShmPeers.SameUid);
```

`ShmPeers.None` is the default and fails with `TrustNotDeclared`. A wrapper
must never default to trusted.

### 3.7 Fork and process lifetime

- `Process.Start` and exec are supported; each process connects independently.
- Forking a .NET process and continuing managed execution in the child is not
  supported; managed code must not run in the child. At the C level an
  inherited handle would report `Forked`; managed callers must `exec` or
  `_exit` instead of attempting to use it.
- Do not unload the native library: the C implementation registers a
  `pthread_atfork` callback whose code would be invalidated by unload. The
  resolver never frees the handle.
- .NET does not run finalizers at process exit. The OS releases descriptors
  and flocks; the next `Connect` reclaims an authenticated crashed object
  under the native rules.

## 4. Interop design

### 4.1 P/Invoke

Use internal source-generated `LibraryImport` declarations in the binding
project. `AllowUnsafeBlocks` is enabled for the implementation only; the
public assembly surface is safe.

- Library name: `"mpmc"`; explicit `Cdecl`; explicit `EntryPoint`.
- No `SetLastError`; the API returns statuses, not an errno contract.
- C `bool` returns are declared as `byte` and interpreted as nonzero.
- `uint64_t` → `ulong`, `uint32_t` → `uint`, statuses → 32-bit integer.
- Blittable layouts:
  - config: 24 bytes (`uint size`, `uint peers`, `ulong slots`,
    `ulong slot_size`);
  - ticket: 16 bytes (`nint owner`, `ulong slot`);
  - message: 32 bytes (`nint owner`, `ulong slot`, `ulong len`, `nint data`);
  - nonce: 16 bytes (`ulong lo`, `ulong hi`).
- Copy send pins the span only for the duration of `mpmc_shm_send`.
- Zero-copy callbacks use the raw handle under a `SafeHandle` lease. Do not
  pass a `SafeHandle` through P/Invoke; take an explicit
  `DangerousAddRef`/`DangerousRelease` lease and keep the handle alive while a
  raw `nint` is in flight.
- `mpmc_create`, `mpmc_push`, `mpmc_pop`, `mpmc_destroy` are the in-process
  ABI. The shm functions are the 17 `mpmc_shm_*` exports used by the C/C++
  wrappers.
- Do not use `SuppressGCTransition` initially. A later benchmark may justify
  it only for constant-time calls; it must never cover callbacks, `send`
  copying up to 1 GiB, connect/close/remove/recover, or deferred close.

### 4.2 Names and configuration

- Names are encoded with
  `new UTF8Encoding(encoderShouldEmitUTF8Identifier: false,
  throwOnInvalidBytes: true)`.
- Validate 1..200 UTF-8 bytes, no `/`, no NUL, and not `.` or `..`.
- Invalid UTF-16 is `InvalidName`, not silently replaced. Silent replacement
  could alias two different names.
- Validate only the public geometry limits in managed code
  (slots power of two in `[2, 2^24]`, slot size in `[1, 2^30]`). Let C return
  `InvalidConfig` for complete mapping-size and platform checks; do not copy
  the Rust layout constants into C#.
- A name is copied to a stack buffer with a terminating NUL for the cold
  native call. Do not use `StringMarshalling.Utf8`, which replaces invalid
  surrogates.

### 4.3 Native loading

Use `NativeLibrary.SetDllImportResolver` once, from a module initializer, for
the `Mpmc.Lean` assembly. Resolution is deliberately closed:

1. `MPMC_LIBRARY_PATH`, an explicit absolute path (development/test override);
   if it is set and cannot be loaded, fail; never fall back silently;
2. `AppContext.BaseDirectory/runtimes/<rid>/native/libmpmc.dylib` or `.so`;
3. `AppContext.BaseDirectory/libmpmc.dylib` or `.so`;
4. for plugin/AssemblyLoadContext hosts, the managed assembly's own directory
   when `Assembly.Location` is non-empty.

There is no platform-default-loader or current-directory fallback: an
unrelated system `libmpmc` must never be picked up. The loader is invoked on
first native use, not at assembly load, so an unsupported platform can still
load the managed assembly and report a clear error when it touches native
code. The RID is derived explicitly from `OperatingSystem` and
`RuntimeInformation.ProcessArchitecture`; do not use
`RuntimeInformation.RuntimeIdentifier` (distro-specific). Use
`AppContext.BaseDirectory`, not `Assembly.Location`, for ordinary deployments.
Single-file publish is supported only with an external native sidecar; the
self-extracting `IncludeNativeLibrariesForSelfExtract` layout is not supported
by this closed resolver and is documented as such. The resolver never frees
the returned handle and never unloads the library (the C code registers a
`pthread_atfork` callback).

A failure throws `DllNotFoundException` whose message names the RID and every
searched path. The required export set is checked per feature: the four queue
symbols before `MpmcQueue`, and the seventeen shm symbols before any
`ShmChannel` operation. Shared-memory first use additionally checks the
kernel ABI scheme and a single-bit atomic backend. These are sanity and
packaging checks, not a complete exported-ABI version guarantee; a
caller-supplied library is responsible for matching the managed package's
protocol version.

### 4.4 Native build and package

The C# project never compiles or copies `bindings/c/src/mpmc.c` or `bindings/c/src/mpmc_shm.c`.
A script builds the existing Bazel shared target:

```sh
bazel build -c opt //bindings/c:mpmc_shared
# The managed test target uses the test-only shared library:
bazel build -c opt //bindings/c:mpmc_testing
```

`MPMC_ARCH_FLAGS` is exactly `-march=armv8.1-a+lse` for the Linux arm64
release RID and empty for x86-64/macOS. A source-built baseline arm64 flavor
uses `-march=armv8-a` and is selected explicitly by the caller, not silently
by the package. The caller selects the LSE or baseline Bazel configuration
minimum; `cp -L` copies the resolved file to the plain asset name while
retaining its `@rpath` install name, which is harmless for load-by-path.

The NuGet package contains:

```text
lib/net11.0/Mpmc.Lean.dll
runtimes/osx-arm64/native/libmpmc.dylib
runtimes/linux-x64/native/libmpmc.so
runtimes/linux-arm64/native/libmpmc.so
LICENSE
NOTICE
README.md
```

Each native artifact is built on its target OS/architecture in CI and
aggregated for the release pack. Local `dotnet pack` uses an explicit
`MpmcNativeRoot` directory with the `runtimes/<rid>/native` layout; it does not
invent a cross-compiled binary.

**Linux arm64 backend policy.** The single NuGet `linux-arm64` asset is built
with LSE (`-march=armv8.1-a+lse`). It is the performant backend. Before
entering LSE-compiled in-process queue code, `mpmc_cell_lock_free` must perform
a real runtime LSE feature check (`HWCAP_ATOMICS` on Linux, the
`hw.optional.armv8_1_atomics` sysctl on macOS) rather than relying on
`__atomic_is_lock_free`, which can constant-fold to true for an LSE target.
The check is compiled only for `__aarch64__ && __ARM_FEATURE_ATOMICS`, so
baseline builds and x86-64 public-header compilation are unaffected. If the
CPU lacks LSE, `mpmc_create` returns `NULL` before any unsupported instruction
executes; `MpmcQueue` reports a native constructor failure. The shared-memory
path already has the same gate and returns `Unsupported`.

For CI coverage, the atomics header accepts a test-only compile-time
`MPMC_TEST_LSE_UNAVAILABLE` seam that makes the runtime query return false for
**both** `mpmc_cell_lock_free` implementations (in-process and shared-memory).
A dedicated native test target compiles `bindings/c/src/mpmc.c` and `bindings/c/src/mpmc_shm.c` with
the LSE target flags and this seam, then asserts `mpmc_create(...) == NULL`
and `mpmc_shm_connect(...)` returns `Unsupported` without executing an LSE
instruction. `mpmc_shm_connect` checks the gate before touching the
filesystem, so the test needs no anchor and leaves no sidecars. The seam can
only make the library refuse, never accept, so it cannot weaken the safety
gate even though it lives in an installed header. This runs on ordinary arm64
runners and is the regression test for both paths. The QEMU Cortex-A72 run
below remains the release-time end-to-end check of real feature detection.

A baseline ARMv8-A build is available only as a documented source build for
non-LSE hardware; it retains the experimental progress qualification from
[`proof.md`](proof.md). The source script selects it explicitly with
`MPMC_ARCH_FLAGS=-march=armv8-a`; it is never packaged. Every process on a
channel must use the same atomic backend, because each backend sets one
`atomic_abi` bit. A peer whose bit is not present in the
channel's header fails closed. The packaged LSE asset is checked to report
`AtomicAbi == 1<<2`; x86-64 reports `1<<1`; a baseline arm64 source build
reports `1<<3`. Non-LSE CI runners are unavailable, so the fail-closed LSE
path is a **documented release-time check**, not a GitHub CI job: build a
native C test with `-march=armv8.1-a+lse`, run it under
`qemu-aarch64 -cpu cortex-a72`, confirm `getauxval(AT_HWCAP)` omits
`HWCAP_ATOMICS`, and assert `mpmc_create` returns `NULL`/`mpmc_shm_connect`
returns `Unsupported` without SIGILL. Do not run the .NET runtime under TCG.
`Forked` and `Exhausted` cannot be provoked from managed code and are covered
by status-mapping tests only.

## 5. Tests and verification

### 5.1 Managed tests

Use the Bazel `csharp_nunit_test` target (NUnitLite) with
`TreatWarningsAsErrors` and CS8509 as an error. The MSBuild project keeps
NUnit/`Microsoft.NET.Test.Sdk` references only for IDE use.

Queue tests:

- capacity validation (0, 1, 3, `2^24`, `2^24 + 1`);
- FIFO, edge `ulong` values (0, `ulong.MaxValue`), full/empty;
- multi-threaded producer/consumer exactly-once and per-producer order;
- dispose races and post-dispose `ObjectDisposedException`.

Shared-memory tests:

- connect/attach, copy send and zero-copy send, copy-out receive and zero-copy
  receive, empty messages, `TooLarge`;
- `TrustNotDeclared`, `Removed` (nonterminal), `Remove` `NotFound`, `Recover`
  `NotFound`, and `Recover` success/`Busy`/`Mismatch` using the
  `MPMC_SHM_TESTING` crash points;
- `Corrupt` through `mpmc_shm_test_corrupt_prefix`;
- name boundary (200 UTF-8 bytes), Unicode, slash, NUL, `.`, `..`, lone
  surrogate;
- invalid geometry, slot size, native mapping-size rejection;
- every status numeric value and status text, including unknown values;
- generation changes after all holders exit and a channel is recreated;
- live-holder removal marks retirement and the last close cleans up;
- close releases only this holder and does not retire a surviving holder;
- a reservation admitted before removal publishing after a receive observes
  `Removed`;
- delivered-with-failed-cleanup and cancelled-with-failed-cleanup results are
  distinguishable; the message is not processed twice.

Lifetime tests:

- callback blocked on a barrier while another thread disposes the channel:
  payload remains valid, then cleanup completes;
- dispose from inside a callback;
- double dispose, session misuse from `Idle`, `InCallback`, and `Disposed`,
  duplicate publish/cancel/release;
- `Publish`/`Cancel`/`Release` during `InCallback` throw before native state
  changes; `Dispose` during `InCallback` is deferred and completes after the
  callback, including at the exact callback-completion race;
- `Dispose` during `Reserving`, `Receiving`, `Publishing`, `Cancelling`, and
  `Releasing`, with both successful and failed native outcomes; a request that
  races the final packed-word CAS must still end in `Disposed`;
- `Dispose` racing `TryReserve`/`TryReceive`, `WithBuffer`/`WithPayload`, and
  `Publish` from `Idle` and `Held`; operations that start after `Dispose`
  completes cleanup throw `ObjectDisposedException`, while operations that
  linearize before the request may succeed; the test asserts exactly-once
  acquisition/disposition and no double-consumed slot rather than a blanket
  “no success after request”; lease acquisition failure while the channel
  is closing leaves the session `Idle`/`Disposed`, never stuck busy;
- session disposal with an outstanding token; an abandoned session has no
  finalizer and may leak its token; forced GC with the parent handle retained
  and with it collected; forced GC with no external session reference during
  acquisition, callback, and disposition;
- a held token after parent disposal fails closed; new acquisition after
  disposal;
- mid-callback exception releases/cancels and rethrows, preserving the
  callback exception over a cleanup exception;
- forced GC while a callback is blocked must not finalize the channel handle.

Zero-copy and allocation tests:

- callback buffer addresses match the native reservation/message addresses
  using the test-only `mpmc_shm_test_mapping_base`/`mapping_bytes` and the
  `mpmc_shm_test_compute_layout` hook (not public API);
- `GC.GetAllocatedBytesForCurrentThread` is zero across successful `TrySend`,
  `TryReceive` callback, copy-out, reserve/publish, and session paths in a
  Release build after at least 30 warm-up iterations per path;
- tiered PGO/OSR is disabled or the loop reaches steady state, so a zero-byte
  assertion is not flaky;
- a negative-fixture project (`Mpmc.Lean.NegativeFixture`, excluded from the
  solution) built with `dotnet build` proves that returning a `scoped` span
  parameter fails with CS8352; a reflection test pins the
  `ScopedRefAttribute` on both callback span parameters; and an API-surface
  test proves that no public member uses `unsafe`, a pointer, or `nint`. Do not
  depend on a Roslyn/Microsoft.CodeAnalysis package from the offline cache.
- The managed benchmark uses a plain `Stopwatch` harness with a pinned
  warm-up/iteration protocol; BenchmarkDotNet is not required or cached.

Process tests:

- a helper console project (`Mpmc.Lean.ProcessHarness`) launched by
  `Process.Start`; never `fork()` from managed code;
- managed producer → managed consumer, multiple producers/consumers, tiny
  capacity, exactly-once `(producer, sequence)` verification;
- process death while holding a reservation/message demonstrates leaked
  capacity while another holder survives, then a fresh generation after all
  holders exit;
- tests that use the shared-memory namespace are serialized because the
  fork/exec window can temporarily leave a `.live` flock visible to another
  test.

Test-only native build:

- A separate, non-installed Bazel target `mpmc_testing` compiles
  `bindings/c/src/mpmc.c` and `bindings/c/src/mpmc_shm.c` with `MPMC_SHM_TESTING`. It is never
  packaged.
- Under `MPMC_SHM_TESTING` only, add an absolute anchor-directory override
  environment variable (`MPMC_SHM_TEST_ANCHOR_DIR`). The production object
  must not read it; the anchor is the authentication root. The test fixture
  creates the directory mode 0700, owned by the effective uid, on a local
  filesystem, adds it to `.gitignore`, and passes the same absolute value to
  every child process (it changes the hashed scope).
- Managed tests set the override to a repository-local directory; this keeps
  test sidecars under the repository. POSIX shm objects still use OS backing,
  but tests remove their names.
- The CI test audit greps the packaged production library for
  `MPMC_SHM_TEST_ANCHOR_DIR`, crash-point symbols, and other test hooks, and
  fails if any are present. It also checks that the exported symbol list is
  exactly the 21 public queue/shm symbols, with no test-only extras.
- A production-asset smoke test uses the packaged native library without test
  hooks and accepts the normal per-user anchor; it runs in a separate process
  (`Mpmc.Lean.PackageConsumer` or a second `dotnet test` invocation), because
  the resolver loads one library per process and never unloads it. It cleans
  its channel names. Orphaned names after kill tests are reclaimed by
  `Connect` (which authenticates the crashed object) followed by
  `Remove(publicName)`; hashed shm names are not enumerable.

### 5.2 Native and proof checks

The C# work does not weaken the existing C/C++/Rust suite. The full CI matrix
still runs Lean proofs, Bazel tests, sanitizers, Rust, and the atomic audits. The C#
job builds the same native sources and runs the managed suite on macOS arm64,
Linux x64, and Linux arm64 (LSE for the package asset; a separate baseline CI
build verifies the documented source flavor). The release check runs the
QEMU Cortex-A72 native test described above; it asserts the C API fails
cleanly rather than executing an unsupported instruction. This is a functional
fail-closed test, not a lock-free progress test, and is not run by the normal
GitHub LSE runners.

The Linux x64 and arm64 package assets are built in CI and their glibc floor
is derived from the binary (`objdump -T`/`readelf --version-info` maximum
`GLIBC_*` symbol version), not assumed from the build host. The release audit
records that floor, `ldd` dependencies, and whether the asset requires a newer
glibc than the documented baseline; musl is unsupported. The pack step
copies the resolved real shared object (`cp -L`) to the plain
`libmpmc.dylib`/`libmpmc.so` asset name, not a versioned symlink chain. A
clean NuGet consumer restores the packed package, checks RID asset selection
and the expected `AtomicAbi` bit for the RID, and runs a send/receive smoke
test.

No new Lean theorem is claimed for C#. P/Invoke marshalling, the packed
session state machine, resolver, and native loading are tested and audited,
not proved. The lifetime boundary uses the CLR's documented `SafeHandle`
lease contract; sessions have no finalizers. [`proof.md`](proof.md) records
the C# TCB entry and [`verification.md`](../operations/verify.md) records the
source-level checks.

## 6. Performance

The managed wrapper must not turn the native hot path into an allocation path.

- `TryPush`/`TryPop`: one `SafeHandle` lease plus one P/Invoke.
- `TrySend`: one lease, one pin, one native copy.
- `TrySendWith`/`TryReceive`: one lease, one reserve/receive, one callback,
  one publish/release; no allocation.
- Sessions: allocated once; per-message operations are lease + native +
  callback, no allocation.
- One `DangerousAddRef`/`Release` pair per native access; no
  `SuppressGCTransition`; no `Span`/array allocations in the wrapper.

The C++ benchmark remains the authoritative shared-memory benchmark. The
earlier striped gate measured 1.09x at one thread and 2.05x at four threads
faster than per-call `DangerousAddRef`; it was removed because its bespoke
protocol and finalizer interaction could not be justified under the
source-verification requirement. Current wrapper throughput should be
measured with `tools/bench_csharp.sh` when the benchmark project is present;
the old gate ratio is a design record, not a current claim.

## 7. Packaging and release

- Project layout:

```text
bindings/csharp/
  global.json
  Mpmc.Lean.sln
  Mpmc.Lean/
    Mpmc.Lean.csproj
    MpmcQueue.cs
    ShmChannel.cs
    ShmOptions.cs
    ShmStatus.cs
    ShmException.cs
    ShmNative.cs
    Interop/...
    runtimes/...          (release aggregation only; no committed binaries)
  Mpmc.Lean.Tests/
  Mpmc.Lean.ProcessHarness/
  Mpmc.Lean.PackageConsumer/
  README.md
tools/test_csharp.sh        (native + managed test driver)
tools/pack_csharp.sh        (RID asset assembly)
docs/bindings/csharp.md              (user guide, benchmark record)
bench/csharp/               (tracked managed microbenchmark)
```

- `Mpmc.Lean.csproj` sets `TargetFramework=net11.0`,
  `LangVersion=15.0`, `Nullable=enable`,
  `AllowUnsafeBlocks=true`, `TreatWarningsAsErrors=true`, and package metadata
  (`PackageId=Mpmc.Lean`, CPAL-1.0, repository URL, README, license/NOTICE).
- `dotnet pack` accepts `MpmcNativeRoot`; the release job supplies the
  aggregated RID assets. Without it, a local package is a source-build artifact
  and is not published.
- CI adds a .NET 11 job for macOS arm64, Linux x64, and Linux arm64. It builds
  the shared native library, runs the managed tests, runs the production-asset
  smoke test, checks formatting/warnings, and packs the current RID. A
  published single-file executable is tested with an external native sidecar;
  self-extracting native payloads are not supported. Release packaging
  aggregates the three artifacts.
- `CONTRIBUTING.md` gains the canonical C# commands.
- `RELEASING.md`, `CHANGELOG.md`, `README.md`, and `docs/bindings/index.md` gain the
  managed package and its version/backend caveats.
- `.gitignore` covers `bindings/csharp/**/bin/`, `bindings/csharp/**/obj/`,
  `bindings/csharp/**/TestResults/`, and the test anchor directory.
- Windows, musl, macOS x64, and other RIDs are explicitly unsupported.

## 8. Rejected alternatives

### Public `ref struct Message : IDisposable` with a `Span` property

Rejected. C# copies ref structs freely and allows a span to escape its
disposing owner, so double-release and use-after-release are reachable in safe
code. A slot-generation table could make double-release harmless, but it
cannot revoke an escaped span; the callback API is the sound surface.

### Striped admission gate (removed)

The gate was faster in the earlier benchmark (1.09x at one thread, 2.05x at
four threads), but it was a bespoke concurrency protocol whose finalizer
interaction created a safety reasoning burden. It was replaced by the CLR's
documented `SafeHandle.DangerousAddRef`/`DangerousRelease` lease. The current
trade-off is explicitly performance for a smaller trusted protocol.

### `Memory<byte>` / `ReadOnlyMemory<byte>` zero-copy messages

Rejected: a `MemoryManager<byte>` per message is a hidden allocation, and
`Memory<T>.Span` can be retained after release. Users who need asynchronous
retention use the copy-out receive.

### A C# 15 `union` for hot statuses

Rejected on the hot path. A union stores its cases in an `object` field, which
boxes value-type cases. An exhaustive enum plus `Try` methods is allocation-free
and clearer. `closed` hierarchies are likewise unnecessary for a single
status-carrying exception.

### Defaulting to trusted peers

Rejected. The same-UID contract is a safety boundary, not an implementation
detail; the call site must state `ShmPeers.SameUid`.

### Shipping a baseline Linux arm64 asset as the default

Rejected for the default package. The baseline backend has experimental
progress and no lock-free claim yet; the default package ships LSE and fails
closed on unsupported CPUs. A source-built baseline remains available and
documented.

## 9. Fixed implementation details

- Native lifetime uses `SafeHandle.DangerousAddRef`/`DangerousRelease` for
  every native access. The CLR defers `ReleaseHandle` until the last lease is
  released.
- Sessions have no finalizers and no lifetime gate count. `Dispose` is
  required for deterministic cleanup; an abandoned token leaks until the
  channel is removed.
- Zero-copy address test uses `mpmc_shm_test_mapping_base`,
  `mpmc_shm_test_mapping_bytes`, and `mpmc_shm_test_compute_layout`.
- Test-only native target: `mpmc_testing`; build property for the
  package/native root: `MpmcNativeRoot`.
- Native LSE gate: `mpmc_cell_lock_free` performs the real runtime feature
  check before entering LSE-compiled in-process queue code.
- No public span owner; no `SuppressGCTransition` in v1.

## 10. Acceptance criteria

The design is implemented only when:

1. The public assembly has no `unsafe` member, pointer, or `nint`.
2. The queue and both shared-memory paths pass managed semantic, lifetime,
   zero-copy, allocation, multi-process, and disposal tests.
3. The queue and shared-memory LSE builds fail closed on non-LSE hardware
   without executing unsupported instructions.
4. The test-only anchor override is compiled out of the production library and
   the production-asset smoke test passes.
5. A clean NuGet consumer restores the packed package, selects the correct RID
   asset and `AtomicAbi` bit, and passes a send/receive smoke test.
6. The package loads its native asset on all three RIDs and rejects unsupported
   RIDs with a clear message.
7. The complete existing CI matrix is green on the development branch.
8. The C# design and implementation have no unresolved BLOCKER or SHOULD-FIX
   from independent reviews.

## 11. Merge order

This branch is stacked on unmerged `dev/shm-multiprocess`. Per `AGENTS.md`,
the shared-memory branch must be integrated first; the C# branch is then
rebased/squashed as its own single change on top of `main`. The `atomics.h`
runtime LSE gate is a native safety fix required by the LSE package; include
it in the C# change with its own Bazel coverage, `proof.md` TCB note, and
CHANGELOG entry, and verify the public-header `-Werror` builds still pass. Do
not push or integrate either branch before the owner's approval.
