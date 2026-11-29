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
`scoped`; the compiler rejects returning it from a scoped context (the
negative fixture pins CS8352), and ref-struct rules reject capturing it in a
lambda. Use the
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

`ShmChannel.Dispose` is logical: it stops new operations, but every admitted
operation or callback holds a `SafeHandle` lease, and the CLR defers native
release until the last lease exits. A channel can be disposed from inside its
own callback. A retained session with no operation in flight does **not** keep
the mapping alive. A token held across channel disposal is abandoned unless
cleanup is explicitly triggered while an operation/callback still holds a
lease: a session `Dispose` request, a failed acquisition, or a callback
exception. A callback that returns normally without a session `Dispose`
request does not recycle it. The next session operation after logical disposal
throws `ObjectDisposedException` before touching native memory. Explicit `ShmChannel.Remove(name)` retires the channel for all holders;
the last clean close performs normal cleanup. A missing object returns
`NotFound` rather than being silently treated as success.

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
during other work is also deferred. Sessions have **no finalizer**. They
require `Dispose` for deterministic cleanup; abandoning one leaks its token
until the channel is removed or that generation closes, but cannot cause a
use-after-unmap. If a
session `Dispose` wins after a native receive has succeeded but before the
message is published to `Held`, the session releases the message and throws
`ObjectDisposedException`; that message is not delivered.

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
and progress are tested and audited, not proved. C# sessions have no
finalizers; every native access holds a lease under the CLR's documented
`SafeHandle.DangerousAddRef`/`DangerousRelease` contract, so safety does not
depend on finalizer ordering. P/Invoke marshalling, the packed session state
machine, and the resolver remain audited, not proved. See
[`proof.md`](proof.md) and [`verification.md`](verification.md) for the exact
TCB and source-level checks.

The baseline non-LSE arm64 backend remains experimental and makes no
lock-freedom claim; the packaged LSE asset is for LSE-capable CPUs.

### Lifetime primitive measurement

The current implementation uses one `SafeHandle.DangerousAddRef`/`Release`
pair per native operation. This is the CLR's documented lifetime primitive,
not a bespoke managed protocol. The earlier striped admission gate was
measured at 1.09x (one thread) and 2.05x (four threads) faster, but it was
removed because its correctness would have required a separate proof and its
finalizer interaction was the source of the original lifetime gap. Those
numbers are retained only as a performance trade-off record; they are not a
claim about the current wrapper. A lease-only rerun on 2026-11-29 measured
about 30.5 million pairs/s at one thread and 4.4 million at four threads on
the same host, so the safety simplification has a real throughput cost. The
reproducible command is `tools/bench_csharp.sh` when the benchmark project is
present.
