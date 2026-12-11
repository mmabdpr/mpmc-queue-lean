// Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
// SPDX-License-Identifier: CPAL-1.0

using System.Diagnostics.CodeAnalysis;
using NUnit.Framework;

namespace Mpmc.Lean.Tests;

/// <summary>Verifies the managed queue FIFO, capacity, concurrency, and disposal contract.</summary>
/// <remarks>
/// <see cref="ConcurrentExactlyOnce"/> is a concurrency stress test: it
/// arranges the queue and workers, runs the workers in one Act phase, and only
/// asserts after every worker has completed.
/// </remarks>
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
        // Act
        Exception? failure = TestEnvironment.CaptureException(() => _ = new MpmcQueue(capacity));

        // Assert
        Assert.That(failure, Is.TypeOf<ArgumentOutOfRangeException>());
    }

    /// <summary>Verifies FIFO ordering and edge values.</summary>
    [Test]
    public void FifoAndEdgeValues()
    {
        // Arrange
        using MpmcQueue queue = new(8);

        // Act
        bool pushedZero = queue.TryPush(0);
        bool pushedMax = queue.TryPush(ulong.MaxValue);
        bool pushedFortyTwo = queue.TryPush(42);
        bool poppedFirst = queue.TryPop(out ulong first);
        bool poppedSecond = queue.TryPop(out ulong second);
        bool poppedThird = queue.TryPop(out ulong third);
        bool poppedEmpty = queue.TryPop(out ulong empty);

        // Assert
        Assert.True(pushedZero);
        Assert.True(pushedMax);
        Assert.True(pushedFortyTwo);
        Assert.True(poppedFirst);
        Assert.AreEqual(0UL, first);
        Assert.True(poppedSecond);
        Assert.AreEqual(ulong.MaxValue, second);
        Assert.True(poppedThird);
        Assert.AreEqual(42UL, third);
        Assert.False(poppedEmpty);
        Assert.AreEqual(0UL, empty);
    }

    /// <summary>Verifies a full queue rejects new entries and capacity stays fixed.</summary>
    [Test]
    public void FullQueueRejectsAndCapacityIsFixed()
    {
        // Arrange
        using MpmcQueue queue = new(2);
        int capacity = queue.Capacity;

        // Act
        bool pushedFirst = queue.TryPush(1);
        bool pushedSecond = queue.TryPush(2);
        bool pushedThird = queue.TryPush(3);
        bool poppedFirst = queue.TryPop(out _);
        bool pushedThirdAfterPop = queue.TryPush(3);
        bool poppedSecond = queue.TryPop(out ulong value);

        // Assert
        Assert.AreEqual(2, capacity);
        Assert.True(pushedFirst);
        Assert.True(pushedSecond);
        Assert.False(pushedThird);
        Assert.True(poppedFirst);
        Assert.True(pushedThirdAfterPop);
        Assert.True(poppedSecond);
        Assert.AreEqual(2UL, value);
    }

    /// <summary>Verifies concurrent pushes and pops deliver exactly once.</summary>
    [Test]
    public async Task ConcurrentExactlyOnce()
    {
        // Arrange
        const int producers = 4;
        const int consumers = 4;
        const int perProducer = 25_000;
        using MpmcQueue queue = new(1024);
        int[] seen = new int[producers * perProducer];
        int seenCount = 0;
        int total = producers * perProducer;
        using Barrier start = new(producers + consumers);
        Task[] tasks = new Task[producers + consumers];

        // Act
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

        // Assert
        foreach (int count in seen) { Assert.That(count, Is.EqualTo(1)); }
        Assert.False(queue.TryPop(out _));
    }

    /// <summary>Verifies disposal is idempotent and later operations are rejected.</summary>
    [Test]
    public void DisposeIsIdempotentAndRejectsOperations()
    {
        // Arrange
        MpmcQueue queue = new(2);

        // Act
        queue.Dispose();
        queue.Dispose();
        Exception? pushFailure = TestEnvironment.CaptureException(() => queue.TryPush(1));
        Exception? popFailure = TestEnvironment.CaptureException(() => queue.TryPop(out _));

        // Assert
        ObjectDisposedException? pushDisposed = pushFailure as ObjectDisposedException;
        ObjectDisposedException? popDisposed = popFailure as ObjectDisposedException;
        Assert.That(pushDisposed, Is.Not.Null);
        Assert.AreEqual("MpmcQueue", pushDisposed?.ObjectName);
        Assert.That(popDisposed, Is.Not.Null);
        Assert.AreEqual("MpmcQueue", popDisposed?.ObjectName);
    }
}
