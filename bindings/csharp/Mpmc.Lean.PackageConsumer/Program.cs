// Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
// SPDX-License-Identifier: CPAL-1.0

using Mpmc.Lean;

string name = $"package-smoke-{Environment.ProcessId}-{Guid.NewGuid():N}";
try
{
    using var channel = ShmChannel.Connect(
        name,
        new ShmOptions(8, 32, ShmPeers.SameUid));
    if (!channel.TrySend("package-smoke"u8).IsPublished)
    {
        return 1;
    }

    bool saw = false;
    var received = channel.TryReceive(
        0,
        (int _, ReadOnlySpan<byte> payload) =>
        {
            saw = payload.SequenceEqual("package-smoke"u8);
        });
    return received.IsDelivered && saw ? 0 : 1;
}
finally
{
    _ = ShmChannel.Remove(name);
}
