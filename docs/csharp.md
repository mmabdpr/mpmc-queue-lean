# C# binding

`Mpmc.Lean` is the safe C# 15 / .NET 11 binding for both public `mpmc-lean`
features:

- the in-process bounded MPMC queue (`MpmcQueue`);
- the named same-machine shared-memory channel (`ShmChannel`).

The package is a thin managed layer over the native `libmpmc` C ABI. The queue
kernel, shared-memory protocol, Lean proofs, and trusted computing base are the
ones documented in [`proof.md`](proof.md) and
[`shared-memory.md`](shared-memory.md).

## Quick start

```csharp
using Mpmc.Lean;

using var queue = new MpmcQueue(4096);
queue.TryPush(42);
if (queue.TryPop(out ulong value))
{
    Console.WriteLine(value);
}

var options = new ShmOptions(4096, 64, ShmPeers.SameUid);
using var channel = ShmChannel.Connect("feed", options);
channel.TrySend("hello"u8);

var received = channel.TryReceive(
    0,
    static (int _, ReadOnlySpan<byte> payload) =>
    {
        // Zero-copy: read the published bytes in place.
        Console.WriteLine(payload.Length);
    });
```

The receive callback form is the zero-copy path. The callback parameter is
`scoped`, so ordinary safe C# cannot return or capture the span. Use the
copy-out overload (`TryReceive(Span<byte>, out int)`) when the data must
outlive the call or cross an `await`. A `ReadOnlyMemory<byte>` zero-copy
message is deliberately not offered: a managed owner cannot revoke a span
that was already copied out.

## In-process queue

`MpmcQueue(int capacity)` accepts a power of two in `[2, 2^24]`.
`TryPush`/`TryPop` are non-blocking. A `false` result means the queue is full
or empty (or the native publication/consumption horizon was reached); the C
ABI does not distinguish those cases. The type is thread-safe. `Dispose` is
idempotent and may race producers/consumers; native destruction is deferred
until the last admitted call exits. Operations after disposal throw
`ObjectDisposedException`.

## Shared-memory channel

A channel is a bounded MPMC FIFO of fixed-size slots. Producers and consumers
are ordinary processes; there is no broker, socket, daemon, or helper thread.

- **Fixed geometry.** `ShmOptions(Capacity, SlotSize, Peers)`: capacity is a
  power of two in `[2, 2^24]`; slot size is 1 byte..1 GiB.
- **Explicit trust.** `Peers = ShmPeers.SameUid` is required. `None` is the
  default and fails with `TrustNotDeclared`.
- **Zero-copy receive.** `TryReceive<TState>` invokes a callback on the
  published bytes in place and releases the slot afterward.
- **Zero-copy send.** `TrySendWith<TState>` invokes a writer on the reserved
  slot; the writer returns `ShmWriteDecision.Publish(length)` or `Cancel`.
- **Copy send.** `TrySend(ReadOnlySpan<byte>)` copies once.
- **Copy-out receive.** `TryReceive(Span<byte>, out int)` copies into a
  caller buffer. The destination must be at least `SlotSize` so a valid
  message is never dropped; for large slots prefer the callback.

Status values preserve the native `ShmStatus` numbers. Hot-path results use
`ShmSendStatus`/`ShmReceiveStatus` and report a separate cleanup outcome. A
successful receive followed by a failed release has `IsDelivered == true` and
`Cleanup == Failed`; do not process the message twice merely because cleanup
failed.

### Lifetime and disposal

`ShmChannel.Dispose` is logical: it stops new operations, but a blocked
callback or retained session keeps the mapping alive until it exits. A channel
can be disposed from inside its own callback. Explicit `ShmChannel.Remove(name)`
retires the channel for all holders; the last clean close performs normal
cleanup. A missing object returns `NotFound` rather than being silently
treated as success.

### Retained sessions

The common callback path has no public token. When a reservation or received
message must outlive an individual method call, use a reusable
`ReservationSession` or `ReceiveSession`:

```csharp
using var session = channel.CreateReservationSession();
session.TryReserve();
session.WithBuffer(0, static (int _, Span<byte> slot) =>
{
    slot[0] = 0x42;
});
session.Publish(1);
```

Sessions are allocated once and reused. They expose payload access only
through scoped callbacks; the native token is private. A session is
single-threaded at a time. Misuse (a second acquisition, or publish/cancel
while a callback is active) throws without changing native state.
`Dispose` during a callback is deferred to the callback thread; `Dispose`
during other work is also deferred. Sessions require `Dispose` for
deterministic cleanup; a finalizer is a backstop.

### Trust and failure boundary

The shared object is created mode `0600`; attach verifies ownership and mode
so other users cannot join. The safety contract is:

> Every process that can attach is protocol-conforming and runs as the same
> user. It uses this library's API and never writes a live reservation,
> published payload, token, or metadata.

A malicious or buggy same-UID process is outside the managed safety guarantee.
It can corrupt the channel, return wrong bytes, or fault the process with an
uncatchable `SIGBUS`/`SIGSEGV`. The same-UID boundary is not a sandbox.

Forking a managed process and continuing managed execution in the child is not
supported. Use independently launched processes (`Process.Start`/exec). Do not
unload the native library: the C implementation registers a `pthread_atfork`
callback.

## Native assets and platforms

The package supports macOS arm64, Linux x64, and Linux arm64. Linux arm64 is
built with LSE and refuses a non-LSE CPU at first native use; a baseline
source build is documented in the design/repository. Windows, musl, and other
RIDs are unsupported.

The resolver searches, in order:

1. an absolute `MPMC_LIBRARY_PATH` (development/test override);
2. `runtimes/<rid>/native/libmpmc.dylib|so` beside the application;
3. the same file beside the application;
4. `runtimes/<rid>/native` beside the managed assembly;
5. the same file beside the managed assembly.

There is no current-directory or platform-default fallback. A missing or
invalid explicit path is an error. Single-file publish is supported with an
external native sidecar, not with self-extracting native payloads.

For source builds:

```sh
cmake -S . -B build-csharp/native \
  -DCMAKE_BUILD_TYPE=Release \
  -DBUILD_SHARED_LIBS=ON \
  -DMPMC_BUILD_TESTS=ON \
  -DMPMC_BUILD_BENCH=OFF \
  -DMPMC_INSTALL=OFF \
  -DCMAKE_C_COMPILER=clang
cmake --build build-csharp/native --target mpmc_testing
```

See [`bindings/dotnet/README.md`](../bindings/dotnet/README.md) for the
managed test and packaging commands.

### ABI and proof boundary

The managed wrapper validates the 17 shared-memory exports, the kernel ABI
scheme, and a single-bit atomic backend at first shared-memory use. The queue
constructor validates its four exports. These are packaging/sanity checks, not
a complete exported-ABI version guarantee. A native library from a different
release must match the managed package's protocol version.

The native queue kernel is Lean-checked in its finite sequentially-consistent
kernel-event scope. The C channel core, OS mapping and lifecycle, compiler
and 16-byte atomic lowering, weak-memory refinement, cross-process coherence,
and progress are tested and audited, not proved. The C# admission gate,
P/Invoke marshalling, `SafeHandle`/finalizer lifetime, session state machine,
and resolver are likewise tested, not proved. See
[`proof.md`](proof.md) for the exact TCB.

The baseline non-LSE arm64 backend remains experimental and makes no
lock-freedom claim; the packaged LSE asset is for LSE-capable CPUs.

### Admission-gate measurement

`bench/csharp` compares the striped admission gate with a per-operation
`SafeHandle.DangerousAddRef` baseline on the same native queue: one push and
one pop per sample, with the gate/AddRef work as the only difference.

Run on 2026-11-28 on a MacBook Pro M3 Max (macOS 27.2.1), Apple Clang 21.0.0,
.NET SDK 11.0.100, Release build. A pair is one native push and one native pop;
each call gets its own gate admission or `DangerousAddRef`/`Release`, matching
the public API. Values are medians of three samples, with the observed range:

| Threads | Gate pairs/s (range) | AddRef pairs/s (range) | Ratio |
| ---: | ---: | ---: | ---: |
| 1 | 65.88 M (65.73–66.12 M) | 60.56 M (60.34–60.57 M) | 1.09x |
| 4 | 12.36 M (12.31–12.53 M) | 6.22 M (5.89–6.54 M) | 1.99x |

The measured advantage is 1.09x uncontended and 1.99x at four threads; the
earlier design-spike figure isolated handle-refcount contention and is not
directly comparable to this end-to-end shared-queue run. These are
host-specific absolute numbers; the reproducible command is
`tools/bench_csharp.sh`. The gate retains the deferred-close lifetime design.
