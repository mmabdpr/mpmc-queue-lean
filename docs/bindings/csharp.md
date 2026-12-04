<!--
SPDX-FileCopyrightText: 2026 Mohammad Mahdi Abdollahpour
SPDX-License-Identifier: CPAL-1.0
-->

# C# binding

`Mpmc.Lean` is the safe C# 15 / .NET 11 binding for the queue (`MpmcQueue`) and
the shared-memory channel (`ShmChannel`). It is a thin managed layer over the
native `libmpmc` C ABI.

|         |                                                                                                |
| ------- | ---------------------------------------------------------------------------------------------- |
| Queue   | `MpmcQueue`, a bounded non-blocking MPMC queue of `ulong`.                                     |
| Channel | `ShmChannel`, fixed-size slots shared by same-user processes.                                  |
| Install | Bazel target `//bindings/csharp:Mpmc.Lean`; local package with `tools/pack_csharp.sh`.         |
| Proof   | Lean checks the SC kernel core; CBMC checks selected C. The C# binding is audited, not proved. |

## Overview

The public API uses no `unsafe`, pointers, native structs, or tokens. Internally
it uses a `SafeHandle` and source-generated `LibraryImport`. A session class
exposes a retained reservation or received message for callers that need a
token to outlive one method call.

Bazel builds the repository. `dotnet pack` only assembles the package.

## Requirements and installation

- .NET 11 SDK, `net11.0`, C# 15, nullable enabled.
- Supported: macOS arm64, Linux x64, Linux arm64. The assembly loads elsewhere,
  but first native use throws `PlatformNotSupportedException`. Windows, macOS
  x64, musl, and other RIDs are unsupported.
- NuGet id `Mpmc.Lean`. If the package is published, use
  `dotnet add package Mpmc.Lean`; in this tree, build with Bazel or run
  `tools/pack_csharp.sh`.
- Tests: `bazel test -c opt //bindings/csharp:Mpmc.Lean.Tests`.

Package only:

```sh
tools/pack_csharp.sh
```

The script builds the managed assembly and production shared library with
Bazel, copies the native RID asset, then invokes the packaging-only
`bindings/csharp/Mpmc.Lean.Package` project. Do not publish a managed-only
package.

The local package ships `lib/net11.0/Mpmc.Lean.dll` and the native asset for
the current host RID. The supported RID set is `linux-x64`, `linux-arm64`, and
`osx-arm64`; each is built and tested on its own host. No multi-RID package is
currently assembled or published. The Linux arm64 package uses LSE and refuses
non-LSE CPUs at first native use; all peers need the same atomic backend.

The resolver checks `MPMC_LIBRARY_PATH` first (absolute path only), then
`runtimes/<rid>/native`, the library beside the application, and the same two
beside the managed assembly. There is no working-directory fallback. A missing
asset throws `DllNotFoundException` naming the RID and searched paths. A 0.3.0
managed assembly still serves legacy operations from an older compatible
native library; requeue, fenced removal, and the backend query validate their
additive exports before popping or mutating.

The binding uses source-generated `LibraryImport` and no reflection
marshalling. AOT and single-file publish still need the native sidecar.
Test-only seams exist only in `:Mpmc.Lean.Testing`, never in production
packages.

## Quick start

```csharp
using Mpmc.Lean;

using var queue = new MpmcQueue(1024);
if (!queue.TryPush(42)) throw new InvalidOperationException("queue full");
if (queue.TryPop(out ulong value)) Console.WriteLine(value);

var options = new ShmOptions(1024, 64, ShmPeers.SameUid);
using var channel = ShmChannel.Connect("orders", options);
channel.TrySend("hello"u8);

var received = channel.TryReceive(0,
    static (int _, ReadOnlySpan<byte> payload) => Console.WriteLine(payload.Length));
if (received.IsDelivered) ShmChannel.Remove("orders");
```

`TrySend` copies. The callback reads in place; the copy-out overload retains
data across `await`. `Connect` throws; `TryConnect` returns `false` and a status
for native failures, while argument and loader/ABI failures can still throw.

## Queue API

`new MpmcQueue(capacity)` requires a power of two in `[2, 2^24]`
(`MinCapacity`/`MaxCapacity`); otherwise it throws
`ArgumentOutOfRangeException`. A valid capacity whose native constructor returns
null throws `InvalidOperationException` for allocation failure or unavailable
16-byte atomics. `Capacity` is the slot count; there is no `Count`/`IsEmpty`/
`IsFull` snapshot.

`TryPush` returns `false` when full or at the publication horizon.
`TryPop` returns `false` when empty or at the consumption horizon and zeroes
`value`. Both are non-blocking and thread-safe.

`Dispose` is idempotent. It sets a one-way logical-disposed flag and disposes
the internal handle; native destruction waits for admitted leases. An operation
after logical disposal throws `ObjectDisposedException` before native access.

## Shared-memory API

A channel is a bounded MPMC FIFO of fixed-size slots. There is no broker,
daemon, socket, or helper thread.

| Member                                                  | Behavior                                                                                               |
| ------------------------------------------------------- | ------------------------------------------------------------------------------------------------------ |
| `Connect(name, options)`                                | Create or attach; throws `ShmException` on failure.                                                    |
| `TryConnect(name, options, out channel, out status)`    | Native connect failures return `false` and a status; argument and loader/ABI failures can still throw. |
| `Remove(name)`                                          | Retire the name; returns `ShmStatus`.                                                                  |
| `RemoveIfGeneration(name, generation)`                  | Retire only the named generation; a stale generation returns `Mismatch`.                               |
| `Recover(name)`                                         | Recover a pre-prefix creator death.                                                                    |
| `AtomicBackend`                                         | Observe the compiled 16-byte atomic backend after the runtime CPU gate.                                |
| `Name`, `Capacity`, `SlotSize`, `Generation`            | Geometry and 128-bit nonce.                                                                            |
| `TrySend(ReadOnlySpan<byte>)`                           | Copy once; empty is valid.                                                                             |
| `TrySendWith(state, writer)`                            | Reserve, invoke `writer` with a `scoped` span, publish or cancel.                                      |
| `TryReceive(state, reader)`                             | Invoke `reader` with a `scoped` read-only span, then release.                                          |
| `TryReceive(Span<byte>, out length)`                    | Copy out and release.                                                                                  |
| `CreateReservationSession()` / `CreateReceiveSession()` | Retain a token across calls.                                                                           |

Names are 1..200 UTF-8 bytes, without `/` or NUL, and not `.` or `..`; invalid
UTF-16 is rejected. Peers must use the same name and geometry. Over-cap
geometry is `InvalidConfig`; an incompatible live geometry is `Mismatch`; a
missing atomic backend is `Unsupported`; backing-store exhaustion is `NoSpace`.

`ShmPeers.SameUid` is a safety assertion, not just a UID check: every process
that can attach must use this library and keep every slot byte initialized.
Other users are excluded by ownership and mode; a malicious same-UID peer is
outside the guarantee.

`Remove` retires the name: holders keep their mappings until close, while new
connects fail with `Busy` while a retired holder remains.
`RemoveIfGeneration` checks the authenticated generation inside the namespace
lock, so a stale supervisor gets `Mismatch` and leaves a replacement untouched.
`Recover` handles only a pre-prefix creator death; it is not a retry loop and is
not safe while a conforming peer is live. These return `ShmStatus` and preserve
`NotFound`; bad names return `InvalidName`.

After retirement, sends return `Removed` at entry, but an admitted reservation
may still publish. Receive-side `Removed` is not terminal: later receives may
still observe a late publication, and a final drain requires publisher and
requeuer quiescence.

`TrySend` preserves native precedence (`Removed` before `TooLarge`) and returns
`ShmSendResult` with `Published`. `TrySendWith` publishes the returned prefix
length, or cancels on `Cancel` (the default) or a writer exception. A negative
`Publish` length throws `ArgumentOutOfRangeException`; the writer cleanup
cancels. An oversized one-shot length returns `Failed`/`TooLarge` after cancel.
In a session, a negative or oversized `Publish` throws before consuming the
reservation, so the caller can retry or cancel.

`TryReceive` delivers with `Status == Ok`; cleanup failure appears only in
`Cleanup`/`CleanupStatus`, so never process twice. A reader exception releases
and rethrows. The copy-out overload requires a destination of at least
`SlotSize` bytes and throws `ArgumentException` before receiving otherwise.

**Sessions.** Reservation: `IsReserved`, `TryReserve`, `WithBuffer`, `Publish`,
`Cancel`, `Dispose`. Receive: `HasMessage`, `PayloadLength`, `TryReceive`,
`WithPayload`, `Release`, `Dispose`.

Each session holds at most one token, accepts one operation at a time, and
exposes payloads only through `scoped` spans. A publish, cancel, or release
consumes the token once. `ReceiveSession.Release()` returns a
`ShmReceiveResult`; a recycle failure is reported in `Cleanup` and
`CleanupStatus`, and the token is consumed either way. A conflicting operation
throws `InvalidOperationException`; after `Dispose` it throws
`ObjectDisposedException`.

### Fluent consumers

`ShmChannel.Consume()` returns a `ref struct` recipe. `ShmBorrow` is a
callback-scoped `ref struct` with a private payload span; it exposes
bounds-checked bytes, FNV-1a hash, IEEE CRC-32, `find`/`starts_with`/`compare`,
and checked little/big-endian loads. No public span, pointer, `IEnumerable`, or
`Select` is exposed.

```csharp
var result = channel.Consume()
    .KeepIf(static payload => payload.Size >= 2)
    .Take(10)
    .TryForEach(static payload =>
    {
        Consume(payload.At(0));
        return ShmFlow.Continue;
    });
```

```csharp
var dispositionResult = channel.Consume()
    .KeepIf(static payload => payload.Size >= 2)
    .Take(10)
    .WithTimeout(TimeSpan.FromMilliseconds(250))
    .TryForEachDisposition(static (ShmBorrow payload) =>
        Handle(payload) ? ShmDisposition.Ack : ShmDisposition.Requeue);
```

`TryForEachDisposition`/`ForEachDisposition` hold one native lease from pop
through the callback and the single requeue/release, even if the callback
disposes the channel. `Ack` releases and continues; `AckAndStop` releases and
stops; `Requeue` requeues the same payload and stops with `Requeued`. A failed
requeue throws `ShmException` with the native cleanup status and is never
retried as a release. An invalid enum result releases once and throws. Requeue
is a cooperative retry, not crash recovery or exactly-once.

`KeepIf` is destructive. `Take` counts matches; `AttemptBudget` and
`WithCancellation` are checked between attempts. `WithTimeout` uses a monotonic
`Stopwatch` deadline measured from terminal start; an in-flight callback is not
preempted. `TryForEach` is non-blocking; `ForEach` blocks with yield/backoff. A
release/cleanup failure throws `ShmException`; normal outcomes are `Completed`,
`Stopped`, `AttemptBudget`, `Empty`, `Removed`, `Canceled`, `TimedOut`, and
`Requeued`. `ShmDrainResult.Requeues` counts successful requeues. A
`ShmException` raised by the terminal itself carries the
attempt/receive/match/release counters and, when applicable, the receive
status, cleanup outcome, cleanup status, whether the action had already run,
the attempted disposition, and the successful requeue count. These fields are
diagnostics for the exception the terminal throws; callback exceptions are
rethrown unchanged. `ShmChannel.RecycleFailures` counts native recycle failures observed by
that handle, including session cleanup and a failure observed while a callback
exception unwinds. A cleanup exception can follow callback side effects; do
not assume a retry is safe. Safe C# cannot return, capture, box, or
await a `ShmBorrow`; `unsafe`, `Unsafe`, `MemoryMarshal`, reflection, and
`InternalsVisibleTo` are outside the claim. See
[the fluent design](../design/fluent-api.md) and [cooperative
disposition](../design/disposition.md).

## Lifetime and concurrency

- `MpmcQueue` and `ShmChannel` keep a one-way logical-disposed flag. `Dispose`
  sets it before disposing the `SafeHandle`.
- Every admitted operation or callback takes one
  `DangerousAddRef`/`DangerousRelease` pair, released in `finally`, with
  `GC.KeepAlive` keeping the handle reachable while a raw pointer is in flight.
- A lease keeps the allocation or mapping alive but does not admit new
  operations. The CLR defers `ReleaseHandle` until the last lease exits.
- A retained session with no operation in flight does not keep the mapping
  alive.
- Channel disposal abandons a held token unless cleanup is triggered while a
  lease is already held: a session `Dispose` observed by an in-flight
  operation/callback, or a callback exception. A failed lease acquire cannot
  clean up; the session becomes terminal and the token leaks.
- A callback returning normally recycles a token only if a session `Dispose`
  request is pending.
- Sessions have no finalizer. A busy session records the request and returns;
  its owner cleans up on its own thread.
- If the parent channel is already disposed and no lease is held, cleanup
  cannot acquire a new one; the token and slot leak without touching a gone
  mapping.
- `ShmChannel.Dispose` closes only this holder; another process can continue.
  `Remove` is explicit retirement.
- Forking a managed process and continuing managed execution in the child is
  unsupported. Use `Process.Start` or exec so each process connects
  independently.

## Errors and limits

| Item                | Limit or behavior                                  |
| ------------------- | -------------------------------------------------- |
| Queue/channel slots | Power of two in `[2, 2^24]`                        |
| Slot size           | 1 byte to `2^30` bytes                             |
| Public name         | 1..200 UTF-8 bytes; no `/` or NUL; not `.` or `..` |
| Copy-out buffer     | At least `SlotSize` bytes                          |
| Empty payload       | Valid for send and publish                         |
| Blocking            | None; `Try*` methods and sessions are non-blocking |

Bad arguments throw before native changes: `ArgumentNullException` (null name
or callback), `ArgumentOutOfRangeException` (capacity or negative publish
length), and `ArgumentException` (small copy-out buffer). `Connect` throws
`ShmException`; other methods return statuses or results.

`ObjectDisposedException` is checked before native status, so a disposed handle
never returns a stale result. A busy session throws `InvalidOperationException`
and remains owned by the operation in progress. `DllNotFoundException` and
`PlatformNotSupportedException` come from loading and platform checks; a failed
native queue constructor and an unexpected status throw `InvalidOperationException`.

The API has no blocking or async receive, no `Count`/`IsEmpty`/`IsFull`
snapshot, no `ReadOnlyMemory<byte>` zero-copy message, and no automatic recovery
across a replaced anchor. Callers that wait spin or back off around
`TryReceive`; callers that retain bytes use the copy-out path.

## Examples

Six examples under `examples/csharp/`: `01_job_queue`, `02_worker_pool`,
`03_ping_pong`, `04_zero_copy`, `05_backpressure`, and `06_large_object`. Run one with
`bazel test -c opt //examples/csharp:04_zero_copy`. Examples 03–06 use system
shared memory and are `no-sandbox`.

## Verification boundary

Lean proves the sequentially consistent kernel-event core, not the printed C,
compiler, 16-byte atomic lowering, or progress. Shared-memory lifecycle and
cross-process coherence are tested and audited, not proved.

For C#, the state machine, P/Invoke marshalling, and CLR `SafeHandle` use are
audited and safety-by-construction, not formally verified. The lease argument
removes the finalizer-ordering dependency but does not prove the CLR, JIT, GC,
or every interleaving. See the
[verification boundary](../concepts/verification-boundary.md) and the
[C# design](../design/csharp-design.md).
