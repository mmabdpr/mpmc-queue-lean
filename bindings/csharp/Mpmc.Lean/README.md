# Mpmc.Lean

Safe C# 15 / .NET 11 bindings for the `mpmc-lean` bounded MPMC queue and its
named same-machine shared-memory channel.

The package is a thin managed layer over the native `libmpmc` C ABI. It does
not reimplement the queue or the shared-memory protocol. The public API is
safe: callers do not use pointers, `unsafe`, or native tokens.

```csharp
using Mpmc.Lean;

using var queue = new MpmcQueue(4096);
if (queue.TryPush(42) && queue.TryPop(out ulong value))
{
    Console.WriteLine(value);
}
```

Shared-memory payloads use scoped `Span<byte>` callbacks for zero-copy
send/receive, with a copy-out receive overload for asynchronous consumers.
Retained reservation/receive tokens are available through reusable session
classes.

Requirements: .NET 11 and a supported RID (`linux-x64`, `linux-arm64`, or
`osx-arm64`). Native assets are loaded from `runtimes/<rid>/native`;
`MPMC_LIBRARY_PATH` overrides the search for local development.

Full documentation: <https://github.com/mmabdpr/mpmc-queue-lean/blob/main/docs/bindings/csharp.md>

The C# state machine, P/Invoke marshalling, and the CLR `SafeHandle`
implementation are safety-by-construction and tested, not formally verified.
License: CPAL-1.0.
