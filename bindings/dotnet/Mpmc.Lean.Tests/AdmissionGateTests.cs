// Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
// SPDX-License-Identifier: CPAL-1.0

using Mpmc.Lean.Interop;
using Xunit;

namespace Mpmc.Lean.Tests;

public sealed class AdmissionGateTests
{
    [Fact]
    public void CloseRunsExactlyOnceWhenTheLastEntrantExits()
    {
        int closes = 0;
        var gate = new AdmissionGate(() => Interlocked.Increment(ref closes));
        int stripe = gate.Enter();
        gate.Close();
        Assert.Equal(0, Volatile.Read(ref closes));
        gate.Exit(stripe);
        Assert.Equal(1, Volatile.Read(ref closes));
        gate.Close();
        Assert.Equal(1, Volatile.Read(ref closes));
    }

    [Fact]
    public void RejectedEntrantCannotSkipTheDeferredClose()
    {
        int closes = 0;
        var gate = new AdmissionGate(() => Interlocked.Increment(ref closes));
        int active = gate.Enter();
        gate.Close();

        Assert.Throws<ObjectDisposedException>(() => gate.Enter());
        Assert.Equal(0, Volatile.Read(ref closes));

        gate.Exit(active);
        Assert.Equal(1, Volatile.Read(ref closes));
    }

    [Fact]
    public async Task EntrantsRacingCloseDoNotCloseTwice()
    {
        int closes = 0;
        var gate = new AdmissionGate(() => Interlocked.Increment(ref closes));
        using var start = new ManualResetEventSlim();
        Task[] tasks = Enumerable.Range(0, 16).Select(_ => Task.Run(() =>
        {
            start.Wait();
            for (int i = 0; i < 10_000; i++)
            {
                try
                {
                    int stripe = gate.Enter();
                    gate.Exit(stripe);
                }
                catch (ObjectDisposedException)
                {
                    return;
                }
            }
        })).ToArray();

        start.Set();
        await Task.Delay(2);
        gate.Close();
        await Task.WhenAll(tasks).WaitAsync(TimeSpan.FromSeconds(20));

        Assert.Equal(1, Volatile.Read(ref closes));
    }

    [Fact]
    public void CloseFailureDoesNotEscapeExit()
    {
        var gate = new AdmissionGate(static () => throw new InvalidOperationException("close failed"));
        int stripe = gate.Enter();
        gate.Close();
        gate.Exit(stripe);
    }
}
