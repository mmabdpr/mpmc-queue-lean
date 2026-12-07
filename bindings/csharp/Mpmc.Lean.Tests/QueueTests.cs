// Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
// SPDX-License-Identifier: CPAL-1.0

using System.Diagnostics.CodeAnalysis;
using NUnit.Framework;

namespace Mpmc.Lean.Tests;

/// <summary>Verifies the managed queue FIFO, capacity, concurrency, and disposal contract.</summary>
[SuppressMessage("Design", "CA1515:Consider making public types internal",
    Justification = "NUnit discovers public test fixtures; the test assembly is not a shipped API.")]
public sealed class QueueTests
{
    /// <summary>Verifies invalid capacities are rejected.</summary>
    [TestCase(0)]
    [TestCase(1)]
    [TestCase(3)]
    [TestCase(16777217)]
    public void InvalidCapacityRejected(int capacity)
    {
        _ = Assert.Throws<ArgumentOutOfRangeException>(() => new MpmcQueue(capacity));
    }

    /// <summary>Verifies FIFO ordering and edge values.</summary>
    [Test]
    public void FifoAndEdgeValues()
    {
        using MpmcQueue queue = new(8);
        Assert.True(queue.TryPush(0));
        Assert.True(queue.TryPush(ulong.MaxValue));
        Assert.True(queue.TryPush(42));
        Assert.True(queue.TryPop(out ulong first));
        Assert.AreEqual(0UL, first);
        Assert.True(queue.TryPop(out ulong second));
        Assert.AreEqual(ulong.MaxValue, second);
        Assert.True(queue.TryPop(out ulong third));
        Assert.AreEqual(42UL, third);
        Assert.False(queue.TryPop(out ulong empty));
        Assert.AreEqual(0UL, empty);
    }

    /// <summary>Verifies a full queue rejects new entries and capacity stays fixed.</summary>
    [Test]
    public void FullQueueRejectsAndCapacityIsFixed()
    {
        using MpmcQueue queue = new(2);
        Assert.AreEqual(2, queue.Capacity);
        Assert.True(queue.TryPush(1));
        Assert.True(queue.TryPush(2));
        Assert.False(queue.TryPush(3));
        Assert.True(queue.TryPop(out _));
        Assert.True(queue.TryPush(3));
        Assert.True(queue.TryPop(out ulong value));
        Assert.AreEqual(2UL, value);
    }

    /// <summary>Verifies concurrent pushes and pops deliver exactly once.</summary>
    [Test]
    public async Task ConcurrentExactlyOnce()
    {
        const int producers = 4;
        const int consumers = 4;
        const int perProducer = 25_000;
        using MpmcQueue queue = new(1024);
        int[] seen = new int[producers * perProducer];
        int seenCount = 0;
        int total = producers * perProducer;
        using Barrier start = new(producers + consumers);
        Task[] tasks = new Task[producers + consumers];

        for (int p = 0; p < producers; p++)
        {
            int producer = p;
            tasks[p] = Task.Run(() =>
            {
                start.SignalAndWait();
                for (int i = 0; i < perProducer; i++)
                {
                    ulong value = (ulong)((producer * perProducer) + i);
                    while (!queue.TryPush(value))
                    {
                        Thread.SpinWait(8);
                    }
                }
            });
        }

        for (int c = 0; c < consumers; c++)
        {
            tasks[producers + c] = Task.Run(() =>
            {
                start.SignalAndWait();
                while (Volatile.Read(ref seenCount) < total)
                {
                    if (!queue.TryPop(out ulong value))
                    {
                        Thread.SpinWait(8);
                        continue;
                    }
                    if (value >= (ulong)seen.Length)
                    {
                        throw new InvalidDataException($"out-of-range value {value}");
                    }
                    if (Interlocked.Increment(ref seen[value]) != 1)
                    {
                        throw new InvalidDataException($"duplicate value {value}");
                    }
                    _ = Interlocked.Increment(ref seenCount);
                }
            });
        }

        await Task.WhenAll(tasks).WaitAsync(TimeSpan.FromSeconds(20)).ConfigureAwait(false);
        foreach (int count in seen) { Assert.That(count, Is.EqualTo(1)); }
        Assert.False(queue.TryPop(out _));
    }

    /// <summary>Verifies disposal is idempotent and later operations are rejected.</summary>
    [Test]
    public void DisposeIsIdempotentAndRejectsOperations()
    {
        MpmcQueue queue = new(2);
        queue.Dispose();
        queue.Dispose();
        ObjectDisposedException? pushFailure =
            Assert.Throws<ObjectDisposedException>(() => queue.TryPush(1));
        Assert.AreEqual("MpmcQueue", pushFailure?.ObjectName);
        ObjectDisposedException? popFailure =
            Assert.Throws<ObjectDisposedException>(() => queue.TryPop(out _));
        Assert.AreEqual("MpmcQueue", popFailure?.ObjectName);
    }
}
