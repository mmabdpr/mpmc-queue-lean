# C# binding

`Mpmc.Lean` is the safe C# 15 / .NET 11 binding for the in-process bounded
MPMC queue (`MpmcQueue`) and the named same-machine channel (`ShmChannel`).
It is a thin managed layer over the native `libmpmc` C ABI; see the
[queue](../concepts/queue.md) and [shared-memory](../concepts/shared-memory.md)
concepts.

## Overview

- `MpmcQueue`: bounded, non-blocking MPMC queue of `ulong` values.
- `ShmChannel`: bounded channel of fixed-size slots shared by same-user
  processes.
- Safe public API: no `unsafe`, pointers, native structs, or tokens; internally
  a `SafeHandle` and source-generated `LibraryImport`.
- Bazel builds the repository; `dotnet pack` only assembles the package.

The queue kernel is Lean-checked in its sequentially-consistent kernel-event
scope. The C channel core, OS mapping, compiler/16-byte atomic lowering, weak
memory, and progress are tested and audited, not proved. See the
[C# design](../design/csharp-design.md) and [proof design](../design/proof.md).

## Requirements and installation

- .NET 11 SDK, `net11.0`, C# 15, nullable enabled.
- macOS arm64, Linux x64, and Linux arm64 only. The assembly loads elsewhere,
  but first native use throws `PlatformNotSupportedException`; Windows,
  macOS x64, musl libc, and other RIDs are unsupported.
- NuGet package id `Mpmc.Lean`: `dotnet add package Mpmc.Lean`.
- Tests: `bazel test -c opt //bindings/csharp:Mpmc.Lean.Tests`. The target
  builds `//bindings/c:mpmc_testing` and supplies it via `MPMC_LIBRARY_PATH`.
- Package (packaging only):

  ```sh
  tools/pack_csharp.sh
  ```

  The script builds the managed assembly and production shared library with
  Bazel, then invokes the packaging-only
  `bindings/csharp/Mpmc.Lean.Package` project. `MpmcNativeRoot` must contain
  `runtimes/<rid>/native/libmpmc.dylib|so`; the script supplies it. Do not use
  a managed-only package as a release artifact.

The package ships `lib/net11.0/Mpmc.Lean.dll` and `runtimes/<rid>/native`
assets for `linux-x64`, `linux-arm64`, and `osx-arm64`. The Linux arm64 asset
uses LSE and refuses non-LSE CPUs at first native use; all peers need the same
atomic backend. The resolver checks `MPMC_LIBRARY_PATH` first (it must be an
absolute path; the Bazel examples resolve a runfile path in a module
initializer), then `runtimes/<rid>/native` and the library beside the
application, then the same two beside the managed assembly.
There is no platform-default or working-directory fallback. A missing asset
throws `DllNotFoundException` naming the RID and searched paths.

The binding uses source-generated `LibraryImport` and no reflection marshalling.
AOT and single-file publish still need the native sidecar and are not covered by
a publish test.
Test-only seams exist only in `:Mpmc.Lean.Testing`, never in production packages.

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

`TrySend` copies, the callback reads in place, and the copy-out path retains
data safely. `Connect` throws/`TryConnect` returns a status; `Remove` is optional.

## Queue API

`new MpmcQueue(capacity)` requires a power of two in `[2, 2^24]`
(`MinCapacity`/`MaxCapacity`); otherwise it throws `ArgumentOutOfRangeException`.
A valid capacity whose native constructor returns null throws
`InvalidOperationException` naming allocation failure or unavailable 16-byte
atomics (including an unsupported CPU in an LSE build). `Capacity` is the slot
count; there is no `Count`/`IsEmpty`/`IsFull` snapshot in the native ABI.

`TryPush` returns `false` when full or when its publication horizon is
exhausted; the C ABI does not distinguish those cases. `TryPop` returns `false`
when empty or when its consumption horizon is exhausted, and zeroes `value`.
Both are non-blocking and thread-safe.

`Dispose` is idempotent: it sets a one-way logical-disposed flag and disposes
the internal handle, while native destruction waits for admitted leases. It may
race producers and consumers. An operation after logical disposal throws
`ObjectDisposedException` before native access; full/empty is a `false` return,
not an exception.

## Shared-memory API

A channel is a bounded MPMC FIFO of fixed-size slots. Producers and consumers
are ordinary processes; there is no broker, daemon, socket, or helper thread.

**Connect and lifecycle.** `Connect(string name, in ShmOptions options)`
validates and throws `ShmException` with the native status on failure;
`TryConnect` returns `false` with a null channel and a `ShmStatus`. A null name
throws `ArgumentNullException`; bad names/geometry give `InvalidName`/`InvalidConfig`.

Names are 1..200 UTF-8 bytes, without `/` or NUL, and not `.` or `..`; invalid
UTF-16 is rejected, so aliases cannot form. Peers must use the same name and
geometry; mapping-size/platform checks surface as `Mismatch` or `NoSpace`.

`Remove(name)` retires the name: holders keep their mappings until close, while
new connects fail with `Busy` while a retired holder remains. `Recover` recovers a pre-prefix creator death;
it is not a retry loop and is not safe while a conforming peer is live. Both
return `ShmStatus` and preserve `NotFound`; bad names return `InvalidName`.

`Name`, `Capacity`, and `SlotSize` report the geometry; `Generation` is the
128-bit `ShmGeneration` nonce captured at connect, changed on recreation.

**Sending.** `TrySend(ReadOnlySpan<byte>)` copies into a free slot exactly once;
an empty payload is valid. Native precedence is preserved (`Removed` before
`TooLarge`), and publication yields `ShmSendResult` with `Published`.

`TrySendWith<TState>(TState state, ShmSpanWriter<TState> writer)` reserves a
slot and invokes the writer with a `scoped` span over that memory. The writer
returns `ShmWriteDecision.Publish(length)` to publish that prefix (zero valid)
or `ShmWriteDecision.Cancel` (the default) to return the slot. A negative length
throws `ArgumentOutOfRangeException`; an oversized length cancels and returns
`Failed`/`TooLarge`; a writer exception cancels and rethrows. `Canceled`
carries its cancel outcome in `Cleanup`.

**Receiving.** `TryReceive<TState>(TState state, ShmMessageReader<TState>
reader)` is the zero-copy path: the reader gets a `scoped ReadOnlySpan<byte>`
over the published bytes, released after it returns or throws. A reader
exception releases and rethrows. `Status == Ok` means delivered; cleanup
failure appears only in `Cleanup`/`CleanupStatus`, so never process twice.

`TryReceive(Span<byte> destination, out int length)` receives, copies, and
releases. The destination must hold at least `SlotSize` bytes, otherwise it
throws `ArgumentException` before receiving, so no valid message is dropped.
`length` is zero on non-delivery; this is the way to retain data across `await`.

**Sessions.** `CreateReservationSession()`/`CreateReceiveSession()` return
reusable `ReservationSession`/`ReceiveSession` objects for a token that must
outlive one call. Reservation: `IsReserved`, `TryReserve`, `WithBuffer`,
`Publish`, `Cancel`, `Dispose`; receive: `HasMessage`, `PayloadLength`,
`TryReceive`, `WithPayload`, `Release`, `Dispose`. A channel may have multiple
sessions; each holds at most one token, accepts one operation at a time, and
exposes payloads only through `scoped` callback spans.

`Publish(length)` validates against `SlotSize` before changing state: a
negative or too-large length throws `ArgumentOutOfRangeException` and leaves
the reservation held, so the caller can retry or cancel. A publish, cancel, or
release consumes the token once. A conflicting operation while busy throws
`InvalidOperationException`; after `Dispose` it throws `ObjectDisposedException`.

**Options and peers.** `ShmOptions(Capacity, SlotSize, Peers)` needs a
power-of-two capacity in `[2, 2^24]`, a slot size in `[1, 2^30]`, and explicit
`Peers = ShmPeers.SameUid`; `None` is the default and fails closed with
`TrustNotDeclared`. The contract is same-UID, protocol-conforming peers, not a sandbox.

`ShmStatus` preserves every native value (0..21), including `Removed`,
`Corrupt`, `Forked`, `Invalid`, `InvalidName`, `InvalidConfig`, `Mismatch`,
`VersionMismatch`, `TrustNotDeclared`, `Unsupported`, `NoSpace`, and `NotFound`;
hot paths use `ShmSendStatus`/`ShmReceiveStatus`, which also include `None = 0`.

`ShmSendResult(Disposition, Status, Cleanup, CleanupStatus)` uses `None`,
`Published`, `Canceled`, or `Failed`; `IsPublished` requires `Published` and
`Ok`, and `IsCanceled` reports a writer cancel. `ShmReceiveResult(Status,
Cleanup, CleanupStatus)` reports `IsDelivered` when `Status == Ok`.
`ShmCleanupOutcome` distinguishes no separate call (`NotAttempted`), explicit
wrapper call (`Succeeded`/`Failed`), and native internal recycle the ABI does
not expose (`Unknown`); `CleanupStatus` is the native status, and defaults are
never success because `None` is zero.

`ShmException` comes from `Connect` with `Status`/`NativeStatusCode`;
`ShmNative.StatusText` returns native text. An unexpected unmappable status
(for example `Invalid`) throws `InvalidOperationException`.

## Lifetime and concurrency

Both handles keep a one-way logical-disposed flag. `Dispose` sets it before
disposing the `SafeHandle`; every operation checks it before and after
acquiring a lease. Each admitted operation or callback takes one
`DangerousAddRef`/`DangerousRelease` pair, released in `finally`, with
`GC.KeepAlive` keeping the handle reachable while a raw pointer is in flight. A
lease keeps the allocation or mapping alive but does not admit new operations;
the CLR defers `ReleaseHandle` until the last lease exits. `Dispose` does not
wait for active leases; with no lease it may run native cleanup synchronously.

A retained session with no operation in flight does not keep the mapping alive.
A token held across channel disposal is abandoned unless cleanup is triggered
while an operation or callback holds a lease: a session `Dispose` request, a
failed lease acquisition, or a callback exception. A callback returning
normally recycles a token only if a session `Dispose` request is pending;
otherwise it stays held. A throwing callback cancels/releases, then rethrows.

Sessions have no finalizer. `Dispose` is idempotent and permanent: it requests
cancellation or release of any token, then moves the session to `Disposed`. An
idle session is disposed immediately; a held token is cancelled or released; a
busy session sets the request bit and returns, and the owner cleans up on its
own thread. If the parent channel is already disposed, cleanup cannot acquire a
lease; the token and slot then leak until the channel is removed or the
generation closes, without touching a gone mapping.

`ShmChannel.Dispose` is idempotent and closes only this holder, not surviving
holders; another process can continue. `Remove` is explicit retirement. A
queue releases after the last lease; a channel may run last-close cleanup.

Forking a managed process and continuing managed execution in the child is not
supported; use `Process.Start` or exec so each process connects independently.
Do not unload the native library: it registers a `pthread_atfork` callback.

## Errors and limits

| Item | Limit or behavior |
| --- | --- |
| Queue/channel slots | power of two in `[2, 2^24]` |
| Slot size | 1 byte to `2^30` bytes |
| Public name | 1 to 200 UTF-8 bytes; no `/` or NUL; not `.` or `..` |
| Copy-out buffer | at least `SlotSize` bytes |
| Empty payload | valid for send and publish |
| Blocking | none: `Try*` methods and sessions are non-blocking |

Bad arguments throw before native changes: `ArgumentNullException` (null name
or callback), `ArgumentOutOfRangeException` (capacity or negative publish
length), and `ArgumentException` (small copy-out buffer). `Connect` throws
`ShmException`; other methods return statuses or results.

`ObjectDisposedException` is checked before native status, so a disposed handle
never returns a stale result. A busy session throws `InvalidOperationException`
and remains owned by the operation in progress. `DllNotFoundException` and
`PlatformNotSupportedException` come from loading, host, and ABI checks; a
failed native queue constructor and an unexpected status also throw
`InvalidOperationException`.

The C# API adds no blocking or async receive primitive, no
`Count`/`IsEmpty`/`IsFull` snapshot, no `ReadOnlyMemory<byte>` zero-copy message,
and no automatic recovery across a replaced anchor. Callers that wait spin or
back off around `TryReceive`; callers that retain bytes use the copy-out path.

## Examples

- `01_job_queue.cs` — fill a queue, verify FIFO, reject full push/empty pop.
- `02_worker_pool.cs` — two producers, three consumers, exactly-once jobs.
- `03_ping_pong.cs` — two processes exchanging messages over paired channels.
- `04_zero_copy.cs` — write and read slot payloads in place with callbacks.
- `05_backpressure.cs` — a full channel reports `NoBuffer`/`Empty`.

Each returns nonzero on failure; run `bazel test -c opt //examples/csharp:04_zero_copy`.

## Verification boundary

The Lean proof covers the sequentially-consistent kernel-event core, not the
printed C, compiler, 16-byte atomic lowering, or progress; shared-memory
lifecycle and cross-process coherence are tested and audited, not proved.

For C#, the state machine, P/Invoke marshalling, and CLR `SafeHandle` use are
**audited and safety-by-construction, not formally verified**. The lease
argument removes the finalizer-ordering dependency but does not prove the CLR,
JIT, GC, or every interleaving; tests are evidence, not proof.

See the [verification boundary](../concepts/verification-boundary.md), the
[C# design](../design/csharp-design.md), and
[verification operations](../operations/verify.md).
