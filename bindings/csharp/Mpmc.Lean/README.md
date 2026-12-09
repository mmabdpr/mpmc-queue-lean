<!--
SPDX-FileCopyrightText: 2026 Mohammad Mahdi Abdollahpour
SPDX-License-Identifier: CPAL-1.0
-->

# Mpmc.Lean

`Mpmc.Lean` provides safe C# 15 / .NET 11 bindings for the `mpmc-lean` queue and
shared-memory channel.

The package is a thin managed layer over the native `libmpmc` ABI; it does not
reimplement the protocol. The public API uses no pointers, `unsafe`, or native
tokens.

## Quick start

```csharp
using Mpmc.Lean;

using var queue = new MpmcQueue(4096);
if (queue.TryPush(42) && queue.TryPop(out ulong value))
{
    Console.WriteLine(value);
}
```

## API shape

- Zero-copy send and receive use `scoped` `Span<byte>` callbacks.
- A copy-out receive overload retains data for asynchronous consumers.
- Reusable sessions hold a reservation or received message across calls.

## Requirements

- .NET 11 and `linux-x64`, `linux-arm64`, or `osx-arm64`.
- Native assets load from `runtimes/<rid>/native`.
- `MPMC_LIBRARY_PATH` overrides the search for local development and must be
  absolute.

## Documentation

Full documentation:
<https://github.com/mmabdpr/mpmc-queue-lean/blob/main/docs/bindings/csharp.md>

The state machine, P/Invoke marshalling, and CLR `SafeHandle` use are
safety-by-construction and tested, not formally verified.

## Fluent consumers

`ShmChannel.Consume()` builds a `ref struct` recipe. `ShmBorrow` is a
callback-scoped view with a private payload span; safe C# cannot return or
capture it.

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

`KeepIf` is destructive. `Take` counts matches; `AttemptBudget` and
`WithCancellation` bound empty scans. See
[`docs/design/fluent-api.md`](https://github.com/mmabdpr/mpmc-queue-lean/blob/main/docs/design/fluent-api.md).

## License

CPAL-1.0.
