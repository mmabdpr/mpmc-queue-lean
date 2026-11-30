# Mpmc.Lean

Safe C# 15 / .NET 11 bindings for the `mpmc-lean` bounded MPMC queue and its
named same-machine shared-memory channel.

The package is a thin managed layer over the native `libmpmc` C ABI. It does
not reimplement the queue or the shared-memory protocol. The public API is
safe: callers do not use pointers, `unsafe`, or native tokens.

## In-process queue

```csharp
using Mpmc.Lean;

using var queue = new MpmcQueue(4096);
if (queue.TryPush(42))
{
    if (queue.TryPop(out ulong value))
    {
        Console.WriteLine(value);
    }
}
```

`TryPush`/`TryPop` are non-blocking. A `false` result means full/empty (or the
native publication/consumption horizon); the C ABI does not distinguish them.

## Shared-memory channel

```csharp
using Mpmc.Lean;

var options = new ShmOptions(4096, 64, ShmPeers.SameUid);
using var channel = ShmChannel.Connect("feed", options);

channel.TrySend("hello"u8);

var received = channel.TryReceive(
    0,
    static (int _, ReadOnlySpan<byte> payload) =>
    {
        // Read the published bytes in place.
        Console.WriteLine(payload.Length);
    });
```

The callback path is zero-copy and allocation-free after warm-up. The payload
cannot escape the callback without unsafe code. Use the copy-out overload when
asynchronous retention is needed. `ShmPeers.SameUid` is an explicit
protocol-conforming peer contract: a malicious or protocol-breaking same-UID
process is outside the managed safety guarantee.

The channel is a fixed-slot bounded MPMC UDP-like channel, not a stream or a
reliable broker queue. The last clean close performs normal cleanup; explicit
`ShmChannel.Remove` retires the channel for all holders.

## Native asset and platforms

The package supports macOS arm64, Linux x64, and Linux arm64. The Linux arm64
asset is built with LSE and refuses a non-LSE CPU at first native use; a
baseline source build is documented in the repository. Windows, musl, and
other RIDs are unsupported.

For source builds, set `MPMC_LIBRARY_PATH` to the absolute path of a shared
`libmpmc` built by the repository's CMake target.

The native queue kernel is Lean-checked within its finite sequential-consistency
scope. The C channel core, OS mapping/lifecycle, compiler/16-byte atomic
lowering, weak-memory refinement, and progress are tested and audited, not
proved. See the repository `docs/proof.md`, `docs/verification.md`, and
`docs/shared-memory.md`.
