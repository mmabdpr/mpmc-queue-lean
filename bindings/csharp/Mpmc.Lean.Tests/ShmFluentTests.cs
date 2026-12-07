// Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
// SPDX-License-Identifier: CPAL-1.0

using System.Diagnostics.CodeAnalysis;
using System.Globalization;
using NUnit.Framework;

namespace Mpmc.Lean.Tests;

/// <summary>Verifies the fluent shared-memory receive, filter, disposition, and timeout contract.</summary>
[SuppressMessage("Design", "CA1515:Consider making public types internal",
    Justification = "NUnit discovers public test fixtures; the test assembly is not a shipped API.")]
public sealed class ShmFluentTests
{
    private static readonly string[] ExpectedSingleMatch = ["3"];

    private static ShmOptions Options(int slots = 8, int slotSize = 64)
    {
        return new(slots, slotSize, ShmPeers.SameUid);
    }

    private static uint Crc32(ReadOnlySpan<byte> bytes)
    {
        uint crc = 0xffffffffu;
        foreach (byte value in bytes)
        {
            crc ^= value;
            for (int bit = 0; bit < 8; bit++)
            {
                uint mask = 0u - (crc & 1u);
                crc = (crc >> 1) ^ (0xedb88320u & mask);
            }
        }
        return ~crc;
    }

    private static ulong Fnv1a(ReadOnlySpan<byte> bytes)
    {
        ulong hash = 14695981039346656037UL;
        foreach (byte value in bytes)
        {
            hash ^= value;
            hash *= 1099511628211UL;
        }
        return hash;
    }

    /// <summary>Verifies filters, take, and empty payloads.</summary>
    [Test]
    public void FiltersTakeAndEmptyPayloads()
    {
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options());
        Assert.True(channel.TrySend("a"u8).IsPublished);
        Assert.True(channel.TrySend([]).IsPublished);
        Assert.True(channel.TrySend("abc"u8).IsPublished);
        Assert.True(channel.TrySend("abcd"u8).IsPublished);

        List<string> seen = [];
        ShmDrainResult result = channel.Consume()
            .KeepIf(static payload => !payload.IsEmpty)
            .KeepIf(static payload => payload.Size >= 3)
            .Take(1)
            .TryForEach(payload =>
            {
                seen.Add(payload.Size.ToString(CultureInfo.InvariantCulture));
                return ShmFlow.Continue;
            });
        Assert.AreEqual(ShmDrainStatus.Completed, result.Status);
        Assert.True(result.TakeSatisfied);
        Assert.AreEqual(3, result.Receives);
        Assert.AreEqual(1, result.Matches);
        Assert.AreEqual(3, result.Releases);
        CollectionAssert.AreEqual(ExpectedSingleMatch, seen);

        Assert.True(channel.TrySend([]).IsPublished);
        bool sawEmpty = false;
        ShmDrainResult empty = channel.Consume()
            .KeepIf(static payload => payload.IsEmpty)
            .Take(1)
            .TryForEach(payload =>
            {
                sawEmpty = payload.IsEmpty;
                return ShmFlow.Continue;
            });
        Assert.AreEqual(ShmDrainStatus.Completed, empty.Status);
        Assert.True(sawEmpty);
    }

    /// <summary>Verifies take zero and budget zero receive nothing.</summary>
    [Test]
    public void TakeZeroAndBudgetZeroReceiveNothing()
    {
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options(4, 16));
        Assert.True(channel.TrySend("x"u8).IsPublished);

        bool called = false;
        ShmDrainResult takeZero = channel.Consume().Take(0).TryForEach(_ =>
        {
            called = true;
            return ShmFlow.Continue;
        });
        Assert.AreEqual(ShmDrainStatus.Completed, takeZero.Status);
        Assert.AreEqual(0, takeZero.Attempts);
        Assert.False(called);

        ShmDrainResult budgetZero = channel.Consume().AttemptBudget(0).TryForEach(
            static _ => ShmFlow.Continue);
        Assert.AreEqual(ShmDrainStatus.AttemptBudget, budgetZero.Status);
        Assert.AreEqual(0, budgetZero.Attempts);

        ShmDrainResult remaining = channel.Consume().Take(1).TryForEach(
            static _ => ShmFlow.Continue);
        Assert.AreEqual(ShmDrainStatus.Completed, remaining.Status);
    }

    /// <summary>Verifies rejected messages are released.</summary>
    [Test]
    public void RejectedMessagesAreReleased()
    {
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options(2, 16));
        Assert.True(channel.TrySend("drop"u8).IsPublished);
        Assert.True(channel.TrySend("keep"u8).IsPublished);

        ShmDrainResult result = channel.Consume()
            .KeepIf(static payload => payload.Size == 4 && payload.At(0) == (byte)'k')
            .Take(1)
            .TryForEach(static _ => ShmFlow.Continue);
        Assert.AreEqual(ShmDrainStatus.Completed, result.Status);
        Assert.AreEqual(2, result.Releases);

        Assert.True(channel.TrySend("one"u8).IsPublished);
        Assert.True(channel.TrySend("two"u8).IsPublished);
    }

    /// <summary>Verifies borrow builtins and bounds.</summary>
    [Test]
    public void BorrowBuiltinsAndBounds()
    {
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options(4, 32));
        byte[] payloadBytes = [0x01, 0x00, 0x00, 0x00, 0x41, 0x42];
        Assert.True(channel.TrySend(payloadBytes).IsPublished);

        bool checkedValues = false;
        ShmDrainResult result = channel.Consume().Take(1).TryForEach(payload =>
        {
            Assert.AreEqual(payloadBytes.Length, payload.Size);
            Assert.False(payload.IsEmpty);
            Assert.AreEqual((byte)0x01, payload.At(0));
            Assert.AreEqual(1u, payload.LoadUInt32(0, littleEndian: true));
            _ = payload.At(0);
            Assert.AreEqual(0x01000000u, payload.LoadUInt32(0, littleEndian: false));
            Assert.AreEqual(4, payload.Find(0x41));
            Assert.AreEqual(-1, payload.Find(0x7f));
            Assert.True(payload.StartsWith(payloadBytes.AsSpan(0, 4)));
            Assert.False(payload.StartsWith([0x02]));
            Assert.AreEqual(Fnv1a(payloadBytes), payload.Hash());
            Assert.AreEqual(Crc32(payloadBytes), payload.Crc32());
            Assert.AreEqual(0, payload.Compare(payload));

            bool threw = false;
            try
            {
                _ = payload.At(payload.Size);
            }
            catch (ArgumentOutOfRangeException)
            {
                threw = true;
            }
            Assert.True(threw);
            checkedValues = true;
            return ShmFlow.Continue;
        });
        Assert.AreEqual(ShmDrainStatus.Completed, result.Status);
        Assert.True(checkedValues);

        ShmBorrow empty = default;
        Assert.AreEqual(0, empty.Size);
        Assert.True(empty.IsEmpty);
        bool defaultThrew = false;
        try
        {
            _ = empty.At(0);
        }
        catch (ArgumentOutOfRangeException)
        {
            defaultThrew = true;
        }
        Assert.True(defaultThrew);
    }

    /// <summary>Verifies the stop and removed action terminals.</summary>
    [Test]
    public void ActionStopAndRemoved()
    {
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options(4, 16));
        Assert.True(channel.TrySend("a"u8).IsPublished);
        Assert.True(channel.TrySend("b"u8).IsPublished);

        ShmDrainResult stopped = channel.Consume().Take(10).TryForEach(
            static _ => ShmFlow.Stop);
        Assert.AreEqual(ShmDrainStatus.Stopped, stopped.Status);
        Assert.AreEqual(1, stopped.Matches);
        Assert.AreEqual(1, stopped.Releases);

        Assert.True(channel.TrySend("kept"u8).IsPublished);
        Assert.AreEqual(ShmStatus.Ok, ShmChannel.Remove(name));
        ShmDrainResult removed = channel.Consume().TryForEach(static _ => ShmFlow.Continue);
        Assert.AreEqual(ShmDrainStatus.Removed, removed.Status);
        Assert.True(removed.IsOk);
    }

    /// <summary>Verifies blocking terminal wakes on cancellation.</summary>
    [Test]
    public void BlockingTerminalWakesOnCancellation()
    {
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options(2, 16));
        using CancellationTokenSource cancellation = new();
        Task<ShmDrainResult> task = Task.Run(() => channel.Consume()
            .WithCancellation(cancellation.Token)
            .Take(10)
            .ForEach(static _ => ShmFlow.Continue));
        Thread.Sleep(20);
        cancellation.Cancel();
        ShmDrainResult result = task.GetAwaiter().GetResult();
        Assert.AreEqual(ShmDrainStatus.Canceled, result.Status);
        Assert.AreEqual(0, result.Receives);
        Assert.True(result.IsOk);
    }
    /// <summary>Verifies immutable builders do not alias and take can be extended.</summary>
    [Test]
    public void ImmutableBuildersDoNotAliasAndTakeCanBeExtended()
    {
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options(4, 16));
        Assert.True(channel.TrySend("a"u8).IsPublished);
        Assert.True(channel.TrySend("b"u8).IsPublished);

        ShmConsume baseRecipe = channel.Consume();
        ShmConsume rejectAll = baseRecipe.KeepIf(static _ => false);
        ShmConsume acceptAll = baseRecipe.KeepIf(static _ => true);
        bool rejectCalled = false;
        ShmDrainResult rejected = rejectAll.Take(1).TryForEach(_ =>
        {
            rejectCalled = true;
            return ShmFlow.Continue;
        });
        Assert.AreEqual(ShmDrainStatus.Empty, rejected.Status);
        Assert.False(rejectCalled);
        Assert.AreEqual(2, rejected.Releases);

        Assert.True(channel.TrySend("c"u8).IsPublished);
        ShmDrainResult accepted = acceptAll.Take(1).KeepIf(static payload => payload.Size == 1)
            .TryForEach(static _ => ShmFlow.Continue);
        Assert.AreEqual(ShmDrainStatus.Completed, accepted.Status);
        Assert.AreEqual(1, accepted.Matches);

        bool defaultThrew = false;
        try
        {
            ShmConsume invalid = default;
            _ = invalid.TryForEach(static _ => ShmFlow.Continue);
        }
        catch (InvalidOperationException)
        {
            defaultThrew = true;
        }
        Assert.True(defaultThrew);
    }

    /// <summary>Verifies cancellation before receive does not consume.</summary>
    [Test]
    public void CancellationBeforeReceiveDoesNotConsume()
    {
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options(2, 16));
        Assert.True(channel.TrySend("kept"u8).IsPublished);

        using CancellationTokenSource canceled = new();
        canceled.Cancel();
        bool called = false;
        ShmDrainResult result = channel.Consume()
            .WithCancellation(canceled.Token)
            .TryForEach(_ =>
            {
                called = true;
                return ShmFlow.Continue;
            });
        Assert.AreEqual(ShmDrainStatus.Canceled, result.Status);
        Assert.AreEqual(0, result.Attempts);
        Assert.False(called);

        ShmDrainResult remaining = channel.Consume().Take(1).TryForEach(
            static _ => ShmFlow.Continue);
        Assert.AreEqual(ShmDrainStatus.Completed, remaining.Status);
    }

    /// <summary>Verifies throwing predicate releases the slot.</summary>
    [Test]
    public void ThrowingPredicateReleasesTheSlot()
    {
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options(2, 16));
        Assert.True(channel.TrySend("one"u8).IsPublished);

        bool caught = false;
        try
        {
            _ = channel.Consume()
                .KeepIf(static _ => throw new InvalidOperationException("predicate"))
                .Take(1)
                .TryForEach(static _ => ShmFlow.Continue);
        }
        catch (InvalidOperationException)
        {
            caught = true;
        }
        Assert.True(caught);
        Assert.AreEqual(0, channel.RecycleFailures);

        Assert.True(channel.TrySend("two"u8).IsPublished);
        ShmDrainResult result = channel.Consume().Take(1).TryForEach(
            static _ => ShmFlow.Continue);
        Assert.AreEqual(ShmDrainStatus.Completed, result.Status);
        Assert.AreEqual(0, channel.RecycleFailures);
    }

    /// <summary>Verifies throwing action releases the slot.</summary>
    [Test]
    public void ThrowingActionReleasesTheSlot()
    {
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options(2, 16));
        Assert.True(channel.TrySend("one"u8).IsPublished);
        Assert.True(channel.TrySend("two"u8).IsPublished);

        bool caught = false;
        try
        {
            _ = channel.Consume().Take(1).TryForEach(
                static _ => throw new InvalidOperationException("callback"));
        }
        catch (InvalidOperationException)
        {
            caught = true;
        }
        Assert.True(caught);

        Assert.True(channel.TrySend("three"u8).IsPublished);
    }

    /// <summary>Verifies drain result keeps its positional shape.</summary>
    [Test]
    public void DrainResultKeepsItsPositionalShape()
    {
        ShmDrainResult result = new(
            ShmDrainStatus.Requeued, 1, 2, 3, 4, TakeSatisfied: true)
        {
            Requeues = 5,
        };
        (ShmDrainStatus status, long attempts, long receives, long matches, long releases, bool takeSatisfied) = result;
        Assert.AreEqual(ShmDrainStatus.Requeued, status);
        Assert.AreEqual(1, attempts);
        Assert.AreEqual(2, receives);
        Assert.AreEqual(3, matches);
        Assert.AreEqual(4, releases);
        Assert.True(takeSatisfied);
        Assert.AreEqual(5, result.Requeues);
    }

    /// <summary>Verifies the ack, stop, and requeue dispositions.</summary>
    [Test]
    public void DispositionAckStopAndRequeue()
    {
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options(8, 16));
        Assert.True(channel.TrySend("a"u8).IsPublished);
        Assert.True(channel.TrySend("b"u8).IsPublished);

        int ackedSize = 0;
        ShmDrainResult acked = channel.Consume().Take(1).TryForEachDisposition(
            0,
            (_, scoped payload) =>
            {
                ackedSize = payload.Size;
                return ShmDisposition.Ack;
            });
        Assert.AreEqual(ShmDrainStatus.Completed, acked.Status);
        Assert.AreEqual(1, acked.Attempts);
        Assert.AreEqual(1, acked.Receives);
        Assert.AreEqual(1, acked.Matches);
        Assert.AreEqual(1, acked.Releases);
        Assert.AreEqual(0, acked.Requeues);
        Assert.AreEqual(1, ackedSize);

        Assert.True(channel.TrySend("c"u8).IsPublished);
        ShmDrainResult stopped = channel.Consume().Take(2).ForEachDisposition(
            0, static (_, scoped _) => ShmDisposition.AckAndStop);
        Assert.AreEqual(ShmDrainStatus.Stopped, stopped.Status);
        Assert.AreEqual(1, stopped.Receives);
        Assert.AreEqual(1, stopped.Matches);
        Assert.AreEqual(1, stopped.Releases);
        Assert.AreEqual(0, stopped.Requeues);

        Assert.True(channel.TrySend("r"u8).IsPublished);
        ShmDrainResult requeued = channel.Consume().Take(2).TryForEachDisposition(
            0, static (_, scoped _) => ShmDisposition.Requeue);
        Assert.AreEqual(ShmDrainStatus.Requeued, requeued.Status);
        Assert.AreEqual(1, requeued.Attempts);
        Assert.AreEqual(1, requeued.Receives);
        Assert.AreEqual(1, requeued.Matches);
        Assert.AreEqual(0, requeued.Releases);
        Assert.AreEqual(1, requeued.Requeues);
        Assert.False(requeued.TakeSatisfied);
        Assert.True(requeued.IsOk);
    }

    /// <summary>Verifies requeue moves message to the tail.</summary>
    [Test]
    public void RequeueMovesMessageToTheTail()
    {
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options(4, 16));
        Assert.True(channel.TrySend("A"u8).IsPublished);
        Assert.True(channel.TrySend("B"u8).IsPublished);

        ShmDrainResult requeued = channel.Consume().Take(1).TryForEachDisposition(
            0,
            static (_, payload) =>
            {
                Assert.AreEqual(1, payload.Size);
                Assert.AreEqual((byte)'A', payload.At(0));
                return ShmDisposition.Requeue;
            });
        Assert.AreEqual(ShmDrainStatus.Requeued, requeued.Status);
        Assert.AreEqual(1, requeued.Matches);
        Assert.AreEqual(0, requeued.Releases);
        Assert.AreEqual(1, requeued.Requeues);
        Assert.True(requeued.TakeSatisfied);

        byte[] buffer = new byte[channel.SlotSize];
        Assert.True(channel.TryReceive(buffer, out int length).IsDelivered);
        Assert.AreEqual(1, length);
        Assert.AreEqual((byte)'B', buffer[0]);
        Assert.True(channel.TryReceive(buffer, out length).IsDelivered);
        Assert.AreEqual(1, length);
        Assert.AreEqual((byte)'A', buffer[0]);
        Assert.AreEqual(ShmReceiveStatus.Empty, channel.TryReceive(buffer, out _).Status);
    }

    /// <summary>Verifies requeue preserves empty payload.</summary>
    [Test]
    public void RequeuePreservesEmptyPayload()
    {
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options(4, 16));
        Assert.True(channel.TrySend([]).IsPublished);
        Assert.True(channel.TrySend("x"u8).IsPublished);

        ShmDrainResult requeued = channel.Consume().Take(1).TryForEachDisposition(
            0,
            static (_, scoped payload) =>
            {
                Assert.True(payload.IsEmpty);
                return ShmDisposition.Requeue;
            });
        Assert.AreEqual(ShmDrainStatus.Requeued, requeued.Status);
        Assert.AreEqual(1, requeued.Requeues);

        byte[] buffer = new byte[channel.SlotSize];
        Assert.True(channel.TryReceive(buffer, out int length).IsDelivered);
        Assert.AreEqual(1, length);
        Assert.AreEqual((byte)'x', buffer[0]);
        Assert.True(channel.TryReceive(buffer, out length).IsDelivered);
        Assert.AreEqual(0, length);
        Assert.AreEqual(ShmReceiveStatus.Empty, channel.TryReceive(buffer, out _).Status);
    }

    /// <summary>Verifies timeout precedence and validation.</summary>
    [Test]
    public void TimeoutPrecedenceAndValidation()
    {
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options(2, 16));
        Assert.True(channel.TrySend("kept"u8).IsPublished);

        ShmDrainResult completed = channel.Consume()
            .WithTimeout(TimeSpan.Zero)
            .Take(0)
            .TryForEachDisposition(
                0, static (_, scoped _) => ShmDisposition.Ack);
        Assert.AreEqual(ShmDrainStatus.Completed, completed.Status);

        using CancellationTokenSource canceled = new();
        canceled.Cancel();
        bool called = false;
        ShmDrainResult canceledResult = channel.Consume()
            .WithTimeout(TimeSpan.Zero)
            .WithCancellation(canceled.Token)
            .TryForEachDisposition(
                0,
                (_, scoped _) =>
                {
                    called = true;
                    return ShmDisposition.Ack;
                });
        Assert.AreEqual(ShmDrainStatus.Canceled, canceledResult.Status);

        ShmDrainResult timedOut = channel.Consume()
            .WithTimeout(TimeSpan.Zero)
            .AttemptBudget(0)
            .TryForEachDisposition(
                0, static (_, scoped _) => ShmDisposition.Ack);
        Assert.AreEqual(ShmDrainStatus.TimedOut, timedOut.Status);
        Assert.AreEqual(0, timedOut.Attempts);
        Assert.AreEqual(0, timedOut.Receives);
        Assert.True(timedOut.IsOk);
        Assert.False(called);

        ArgumentOutOfRangeException? timeoutFailure = Assert.Throws<ArgumentOutOfRangeException>(
            () => channel.Consume().WithTimeout(TimeSpan.FromMilliseconds(-1)));
        Assert.IsNull(timeoutFailure?.ActualValue);
        _ = Assert.Throws<ArgumentOutOfRangeException>(
            () => channel.Consume().Take(1).WithTimeout(TimeSpan.FromTicks(-1)));

        ShmDrainResult remaining = channel.Consume().Take(1).TryForEach(
            static _ => ShmFlow.Continue);
        Assert.AreEqual(ShmDrainStatus.Completed, remaining.Status);
    }

    /// <summary>Verifies timeout after work is observed at the next boundary.</summary>
    [Test]
    public void TimeoutAfterWorkIsObservedAtTheNextBoundary()
    {
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options(2, 16));
        Assert.True(channel.TrySend("one"u8).IsPublished);

        ShmDrainResult result = channel.Consume()
            .WithTimeout(TimeSpan.FromMilliseconds(100))
            .Take(4)
            .TryForEachDisposition(
                0,
                static (_, scoped _) =>
                {
                    Thread.Sleep(200);
                    return ShmDisposition.Ack;
                });
        Assert.AreEqual(ShmDrainStatus.TimedOut, result.Status);
        Assert.AreEqual(1, result.Attempts);
        Assert.AreEqual(1, result.Receives);
        Assert.AreEqual(1, result.Matches);
        Assert.AreEqual(1, result.Releases);
        Assert.True(result.IsOk);
    }

    /// <summary>Verifies a blocking timeout stops an empty wait.</summary>
    [Test]
    public void BlockingTimeoutStopsEmptyWait()
    {
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options(2, 16));

        ShmDrainResult result = channel.Consume()
            .WithTimeout(TimeSpan.FromMilliseconds(100))
            .Take(1)
            .ForEachDisposition(
                0, static (_, scoped _) => ShmDisposition.Ack);
        Assert.AreEqual(ShmDrainStatus.TimedOut, result.Status);
        Assert.Greater(result.Attempts, 0);
        Assert.AreEqual(0, result.Receives);
        Assert.True(result.IsOk);
    }

    /// <summary>Verifies invalid disposition releases once and throws.</summary>
    [Test]
    public void InvalidDispositionReleasesOnceAndThrows()
    {
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options(4, 16));
        Assert.True(channel.TrySend("bad"u8).IsPublished);
        Assert.True(channel.TrySend("good"u8).IsPublished);

        bool caught = false;
        try
        {
            _ = channel.Consume().Take(1).TryForEachDisposition(
                0,
                static (_, scoped _) => (ShmDisposition)99);
        }
        catch (InvalidOperationException)
        {
            caught = true;
        }
        Assert.True(caught);
        Assert.AreEqual(0, channel.RecycleFailures);

        byte[] buffer = new byte[channel.SlotSize];
        Assert.True(channel.TryReceive(buffer, out int length).IsDelivered);
        Assert.AreEqual(4, length);
        Assert.AreEqual((byte)'g', buffer[0]);
        Assert.AreEqual(ShmReceiveStatus.Empty, channel.TryReceive(buffer, out _).Status);
    }

    /// <summary>Verifies requeue failure preserves snapshot and does not release.</summary>
    [Test]
    public void RequeueFailurePreservesSnapshotAndDoesNotRelease()
    {
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options(4, 16));
        Assert.True(channel.TrySend("first"u8).IsPublished);
        Assert.True(channel.TrySend("second"u8).IsPublished);

        ShmChannel.TestResetReleaseAttempts();
        ShmException failure = Assert.Throws<ShmException>(
            () => channel.Consume().Take(4).TryForEachDisposition(
                channel,
                static (owner, scoped _) =>
                {
                    owner.TestExhaustDataQueue();
                    return ShmDisposition.Requeue;
                }))!;

        Assert.AreEqual(ShmStatus.Exhausted, failure.Status);
        Assert.AreEqual(1, failure.Attempts);
        Assert.AreEqual(1, failure.Receives);
        Assert.AreEqual(1, failure.Matches);
        Assert.AreEqual(0, failure.Releases);
        Assert.AreEqual(0, failure.Requeues);
        Assert.AreEqual(ShmCleanupOutcome.Failed, failure.Cleanup);
        Assert.AreEqual(ShmStatus.Exhausted, failure.CleanupStatus);
        Assert.AreEqual(ShmDisposition.Requeue, failure.Disposition);
        Assert.True(failure.ActionInvoked);
        Assert.AreEqual(1, channel.RecycleFailures);
        Assert.AreEqual(0, ShmChannel.TestReleaseAttempts());

        /* Two sends consumed two of four slots; the requeue failure abandoned
         * the received slot.  Restore the test horizon and fill the remaining
         * two free slots; the next send must report backpressure, not a
         * silently recycled slot. */
        channel.TestRestoreLimits();
        Assert.True(channel.TrySend("third"u8).IsPublished);
        Assert.True(channel.TrySend("fourth"u8).IsPublished);
        Assert.AreEqual(ShmSendStatus.NoBuffer, channel.TrySend("fifth"u8).Status);
    }

    /// <summary>Verifies filter cleanup failure does not report an action disposition.</summary>
    [Test]
    public void FilterCleanupFailureDoesNotReportAnActionDisposition()
    {
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options(4, 16));
        Assert.True(channel.TrySend("filtered"u8).IsPublished);

        ShmChannel.TestResetReleaseAttempts();
        ShmException failure = Assert.Throws<ShmException>(
            () => channel.Consume()
                .KeepIf(_ =>
                {
                    channel.TestExhaustDataQueue();
                    return false;
                })
                .Take(1)
                .TryForEachDisposition(
                    static _ => ShmDisposition.Ack))!;

        /* The failure is fully materialized; restore the production horizon
         * before assertions so a failed assert cannot leave the shared queue
         * limits at zero. */
        channel.TestRestoreLimits();

        Assert.AreEqual(ShmStatus.Exhausted, failure.Status);
        Assert.AreEqual(ShmStatus.Exhausted, failure.CleanupStatus);
        Assert.AreEqual(1, failure.Receives);
        Assert.AreEqual(0, failure.Matches);
        Assert.AreEqual(0, failure.Releases);
        Assert.AreEqual(0, failure.Requeues);
        Assert.False(failure.ActionInvoked);
        Assert.IsNull(failure.Disposition);
        Assert.AreEqual(ShmCleanupOutcome.Failed, failure.Cleanup);
        Assert.AreEqual(1, channel.RecycleFailures);
        Assert.AreEqual(1, ShmChannel.TestReleaseAttempts());
    }

    /// <summary>Verifies disposition callback exception releases once.</summary>
    [Test]
    public void DispositionCallbackExceptionReleasesOnce()
    {
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options(4, 16));
        Assert.True(channel.TrySend("one"u8).IsPublished);
        Assert.True(channel.TrySend("two"u8).IsPublished);

        _ = Assert.Throws<InvalidOperationException>(
            () => channel.Consume().Take(1).TryForEachDisposition(
                0,
                static (_, scoped _) =>
                    throw new InvalidOperationException("callback")));
        Assert.AreEqual(0, channel.RecycleFailures);

        byte[] buffer = new byte[channel.SlotSize];
        Assert.True(channel.TryReceive(buffer, out int length).IsDelivered);
        Assert.AreEqual(3, length);
        Assert.AreEqual((byte)'t', buffer[0]);
        Assert.True(channel.TrySend("three"u8).IsPublished);
    }

    /// <summary>Verifies callback can dispose its channel and requeue.</summary>
    [Test]
    public void CallbackCanDisposeItsChannelAndRequeue()
    {
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel owner = ShmChannel.Connect(name, Options(4, 16));
        using ShmChannel survivor = ShmChannel.Connect(name, Options(4, 16));
        Assert.True(owner.TrySend("held"u8).IsPublished);

        ShmDrainResult result = owner.Consume().Take(1).TryForEachDisposition(
            owner,
            static (channel, scoped payload) =>
            {
                Assert.AreEqual(4, payload.Size);
                channel.Dispose();
                return ShmDisposition.Requeue;
            });
        Assert.AreEqual(ShmDrainStatus.Requeued, result.Status);
        Assert.AreEqual(1, result.Receives);
        Assert.AreEqual(1, result.Matches);
        Assert.AreEqual(0, result.Releases);
        Assert.AreEqual(1, result.Requeues);
        _ = Assert.Throws<ObjectDisposedException>(() => owner.TrySend("x"u8));

        byte[] buffer = new byte[survivor.SlotSize];
        Assert.True(survivor.TryReceive(buffer, out int length).IsDelivered);
        Assert.AreEqual(4, length);
        Assert.AreEqual((byte)'h', buffer[0]);
    }

}
