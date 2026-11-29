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
    public void DeferredCloseObservesZeroInflight()
    {
        int closes = 0;
        var gate = new AdmissionGate(() => Interlocked.Increment(ref closes));
        int active = gate.Enter();
        gate.Close();
        Assert.Equal(0, Volatile.Read(ref closes));
        gate.Exit(active);
        Assert.Equal(1, Volatile.Read(ref closes));
    }

    [Fact]
    public async Task CloseWaitsForAllRunningEntrants()
    {
        int closes = 0;
        int active = 0;
        int activeAtClose = -1;
        using var entered = new CountdownEvent(16);
        using var release = new ManualResetEventSlim();
        var gate = new AdmissionGate(() =>
        {
            activeAtClose = Volatile.Read(ref active);
            Interlocked.Increment(ref closes);
        });

        Task[] tasks = Enumerable.Range(0, 16).Select(_ => Task.Run(() =>
        {
            int stripe = gate.Enter();
            Interlocked.Increment(ref active);
            entered.Signal();
            release.Wait();
            Interlocked.Decrement(ref active);
            gate.Exit(stripe);
        })).ToArray();

        Assert.True(entered.Wait(TimeSpan.FromSeconds(10)));
        gate.Close();
        Assert.Equal(0, Volatile.Read(ref closes));

        release.Set();
        await Task.WhenAll(tasks).WaitAsync(TimeSpan.FromSeconds(20));
        Assert.Equal(1, Volatile.Read(ref closes));
        Assert.Equal(0, Volatile.Read(ref active));
        Assert.Equal(0, activeAtClose);
    }

    [Fact]
    public async Task EntrantsRacingCloseDoNotCloseTwice()
    {
        int closes = 0;
        int active = 0;
        int activeAtClose = -1;
        using var start = new ManualResetEventSlim();
        var gate = new AdmissionGate(() =>
        {
            activeAtClose = Volatile.Read(ref active);
            Interlocked.Increment(ref closes);
        });
        Task[] tasks = Enumerable.Range(0, 16).Select(_ => Task.Run(() =>
        {
            start.Wait();
            while (true)
            {
                try
                {
                    int stripe = gate.Enter();
                    Interlocked.Increment(ref active);
                    Thread.SpinWait(256);
                    Interlocked.Decrement(ref active);
                    gate.Exit(stripe);
                }
                catch (ObjectDisposedException)
                {
                    return;
                }
            }
        })).ToArray();

        start.Set();
        await Task.Delay(10);
        gate.Close();
        await Task.WhenAll(tasks).WaitAsync(TimeSpan.FromSeconds(20));

        Assert.Equal(1, Volatile.Read(ref closes));
        Assert.Equal(0, Volatile.Read(ref active));
        Assert.Equal(0, activeAtClose);
    }

    [Fact]
    public void RejectedEntrantDoesNotRunCloseEarly()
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
    public void CloseFailureDoesNotEscapeExit()
    {
        var gate = new AdmissionGate(static () => throw new InvalidOperationException("close failed"));
        int stripe = gate.Enter();
        gate.Close();
        gate.Exit(stripe);
    }
}
