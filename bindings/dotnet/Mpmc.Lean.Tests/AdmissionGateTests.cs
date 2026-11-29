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
    public void CloseWaitsForAllRunningEntrants()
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

        Thread[] threads = Enumerable.Range(0, 16).Select(_ => new Thread(() =>
        {
            int stripe = gate.Enter();
            Interlocked.Increment(ref active);
            entered.Signal();
            release.Wait();
            Interlocked.Decrement(ref active);
            gate.Exit(stripe);
        })).ToArray();
        foreach (Thread thread in threads)
        {
            thread.IsBackground = true;
            thread.Start();
        }

        Assert.True(entered.Wait(TimeSpan.FromSeconds(20)));
        gate.Close();
        Assert.Equal(0, Volatile.Read(ref closes));

        release.Set();
        foreach (Thread thread in threads)
        {
            Assert.True(thread.Join(TimeSpan.FromSeconds(20)));
        }
        Assert.Equal(1, Volatile.Read(ref closes));
        Assert.Equal(0, Volatile.Read(ref active));
        Assert.Equal(0, activeAtClose);
    }

    [Fact]
    public void EntrantsRacingCloseDoNotCloseTwice()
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
        Thread[] threads = Enumerable.Range(0, 16).Select(_ => new Thread(() =>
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
        foreach (Thread thread in threads)
        {
            thread.IsBackground = true;
            thread.Start();
        }

        start.Set();
        Thread.Sleep(20);
        gate.Close();
        foreach (Thread thread in threads)
        {
            Assert.True(thread.Join(TimeSpan.FromSeconds(20)));
        }

        Assert.Equal(1, Volatile.Read(ref closes));
        Assert.Equal(0, Volatile.Read(ref active));
        Assert.Equal(0, activeAtClose);
    }

    [Fact]
    public void RejectedEntrantCanBeTheLastObserver()
    {
        int closes = 0;
        using var entered = new ManualResetEventSlim();
        using var release = new ManualResetEventSlim();
        var gate = new AdmissionGate(() => Interlocked.Increment(ref closes));
        int active = gate.Enter();
        gate.Close();
        Assert.Equal(0, Volatile.Read(ref closes));

        AdmissionGate.TestAfterIncrement = () =>
        {
            entered.Set();
            release.Wait();
        };
        try
        {
            Thread rejected = new(() =>
            {
                try
                {
                    _ = gate.Enter();
                }
                catch (ObjectDisposedException)
                {
                }
            });
            rejected.IsBackground = true;
            rejected.Start();
            Assert.True(entered.Wait(TimeSpan.FromSeconds(20)));

            gate.Exit(active);
            Assert.Equal(0, Volatile.Read(ref closes));
            release.Set();
            Assert.True(rejected.Join(TimeSpan.FromSeconds(20)));
            Assert.Equal(1, Volatile.Read(ref closes));
        }
        finally
        {
            AdmissionGate.TestAfterIncrement = null;
        }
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
