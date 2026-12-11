// Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
// SPDX-License-Identifier: CPAL-1.0

using System.Diagnostics.CodeAnalysis;
using System.Globalization;
using NUnit.Framework;

namespace Mpmc.Lean.Tests;

/// <summary>Verifies the fluent shared-memory receive, filter, disposition, and timeout contract.</summary>
/// <remarks>
/// Callbacks observe payloads during the Act phase. They copy the observed
/// values into locals; the Assert phase checks those locals together with the
/// drain result.
/// </remarks>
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
        // Arrange
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options());

        // Act
        List<bool> sends =
        [
            channel.TrySend("a"u8).IsPublished,
            channel.TrySend([]).IsPublished,
            channel.TrySend("abc"u8).IsPublished,
            channel.TrySend("abcd"u8).IsPublished,
        ];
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
        bool emptySent = channel.TrySend([]).IsPublished;
        bool sawEmpty = false;
        ShmDrainResult empty = channel.Consume()
            .KeepIf(static payload => payload.IsEmpty)
            .Take(1)
            .TryForEach(payload =>
            {
                sawEmpty = payload.IsEmpty;
                return ShmFlow.Continue;
            });

        // Assert
        Assert.True(sends[0]);
        Assert.True(sends[1]);
        Assert.True(sends[2]);
        Assert.True(sends[3]);
        Assert.AreEqual(ShmDrainStatus.Completed, result.Status);
        Assert.True(result.TakeSatisfied);
        Assert.AreEqual(3, result.Receives);
        Assert.AreEqual(1, result.Matches);
        Assert.AreEqual(3, result.Releases);
        CollectionAssert.AreEqual(ExpectedSingleMatch, seen);
        Assert.True(emptySent);
        Assert.AreEqual(ShmDrainStatus.Completed, empty.Status);
        Assert.True(sawEmpty);
    }

    /// <summary>Verifies take zero and budget zero receive nothing.</summary>
    [Test]
    public void TakeZeroAndBudgetZeroReceiveNothing()
    {
        // Arrange
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options(4, 16));

        // Act
        bool sent = channel.TrySend("x"u8).IsPublished;
        bool called = false;
        ShmDrainResult takeZero = channel.Consume().Take(0).TryForEach(_ =>
        {
            called = true;
            return ShmFlow.Continue;
        });
        ShmDrainResult budgetZero = channel.Consume().AttemptBudget(0).TryForEach(
            static _ => ShmFlow.Continue);
        ShmDrainResult remaining = channel.Consume().Take(1).TryForEach(
            static _ => ShmFlow.Continue);

        // Assert
        Assert.True(sent);
        Assert.AreEqual(ShmDrainStatus.Completed, takeZero.Status);
        Assert.AreEqual(0, takeZero.Attempts);
        Assert.False(called);
        Assert.AreEqual(ShmDrainStatus.AttemptBudget, budgetZero.Status);
        Assert.AreEqual(0, budgetZero.Attempts);
        Assert.AreEqual(ShmDrainStatus.Completed, remaining.Status);
    }

    /// <summary>Verifies rejected messages are released.</summary>
    [Test]
    public void RejectedMessagesAreReleased()
    {
        // Arrange
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options(2, 16));

        // Act
        List<bool> sends =
        [
            channel.TrySend("drop"u8).IsPublished,
            channel.TrySend("keep"u8).IsPublished,
        ];
        ShmDrainResult result = channel.Consume()
            .KeepIf(static payload => payload.Size == 4 && payload.At(0) == (byte)'k')
            .Take(1)
            .TryForEach(static _ => ShmFlow.Continue);
        sends.Add(channel.TrySend("one"u8).IsPublished);
        sends.Add(channel.TrySend("two"u8).IsPublished);

        // Assert
        Assert.True(sends[0]);
        Assert.True(sends[1]);
        Assert.True(sends[2]);
        Assert.True(sends[3]);
        Assert.AreEqual(ShmDrainStatus.Completed, result.Status);
        Assert.AreEqual(2, result.Releases);
    }

    /// <summary>Verifies borrow builtins and bounds.</summary>
    [Test]
    public void BorrowBuiltinsAndBounds()
    {
        // Arrange
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options(4, 32));
        byte[] payloadBytes = [0x01, 0x00, 0x00, 0x00, 0x41, 0x42];
        int size = 0;
        bool isEmpty = true;
        byte first = 0;
        uint littleEndian = 0;
        uint bigEndian = 0;
        int found = -1;
        int missing = 0;
        bool startsWith = false;
        bool startsWithOther = true;
        ulong hash = 0;
        uint crc = 0;
        int selfCompare = -1;
        bool checkedValues = false;
        bool outOfRange = false;

        // Act
        bool sent = channel.TrySend(payloadBytes).IsPublished;
        ShmDrainResult result = channel.Consume().Take(1).TryForEach(payload =>
        {
            size = payload.Size;
            isEmpty = payload.IsEmpty;
            first = payload.At(0);
            littleEndian = payload.LoadUInt32(0, littleEndian: true);
            _ = payload.At(0);
            bigEndian = payload.LoadUInt32(0, littleEndian: false);
            found = payload.Find(0x41);
            missing = payload.Find(0x7f);
            startsWith = payload.StartsWith(payloadBytes.AsSpan(0, 4));
            startsWithOther = payload.StartsWith([0x02]);
            hash = payload.Hash();
            crc = payload.Crc32();
            selfCompare = payload.Compare(payload);
            try
            {
                _ = payload.At(payload.Size);
            }
            catch (ArgumentOutOfRangeException)
            {
                outOfRange = true;
            }
            checkedValues = true;
            return ShmFlow.Continue;
        });

        ShmBorrow empty = default;
        int emptySize = empty.Size;
        bool emptyIsEmpty = empty.IsEmpty;
        bool defaultOutOfRange = false;
        try
        {
            _ = empty.At(0);
        }
        catch (ArgumentOutOfRangeException)
        {
            defaultOutOfRange = true;
        }

        // Assert
        Assert.True(sent);
        Assert.AreEqual(payloadBytes.Length, size);
        Assert.False(isEmpty);
        Assert.AreEqual((byte)0x01, first);
        Assert.AreEqual(1u, littleEndian);
        Assert.AreEqual(0x01000000u, bigEndian);
        Assert.AreEqual(4, found);
        Assert.AreEqual(-1, missing);
        Assert.True(startsWith);
        Assert.False(startsWithOther);
        Assert.AreEqual(Fnv1a(payloadBytes), hash);
        Assert.AreEqual(Crc32(payloadBytes), crc);
        Assert.AreEqual(0, selfCompare);
        Assert.True(outOfRange);
        Assert.AreEqual(ShmDrainStatus.Completed, result.Status);
        Assert.True(checkedValues);
        Assert.AreEqual(0, emptySize);
        Assert.True(emptyIsEmpty);
        Assert.True(defaultOutOfRange);
    }

    /// <summary>Verifies the stop and removed action terminals.</summary>
    [Test]
    public void ActionStopAndRemoved()
    {
        // Arrange
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options(4, 16));

        // Act
        List<bool> sends =
        [
            channel.TrySend("a"u8).IsPublished,
            channel.TrySend("b"u8).IsPublished,
        ];
        ShmDrainResult stopped = channel.Consume().Take(10).TryForEach(
            static _ => ShmFlow.Stop);
        sends.Add(channel.TrySend("kept"u8).IsPublished);
        ShmStatus removedStatus = ShmChannel.Remove(name);
        ShmDrainResult removed = channel.Consume().TryForEach(static _ => ShmFlow.Continue);

        // Assert
        Assert.True(sends[0]);
        Assert.True(sends[1]);
        Assert.True(sends[2]);
        Assert.AreEqual(ShmDrainStatus.Stopped, stopped.Status);
        Assert.AreEqual(1, stopped.Matches);
        Assert.AreEqual(1, stopped.Releases);
        Assert.AreEqual(ShmStatus.Ok, removedStatus);
        Assert.AreEqual(ShmDrainStatus.Removed, removed.Status);
        Assert.True(removed.IsOk);
    }

    /// <summary>Verifies blocking terminal wakes on cancellation.</summary>
    [Test]
    public void BlockingTerminalWakesOnCancellation()
    {
        // Arrange
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options(2, 16));
        using CancellationTokenSource cancellation = new();

        // Act
        Task<ShmDrainResult> task = Task.Run(() => channel.Consume()
            .WithCancellation(cancellation.Token)
            .Take(10)
            .ForEach(static _ => ShmFlow.Continue));
        Thread.Sleep(20);
        cancellation.Cancel();
        ShmDrainResult result = task.GetAwaiter().GetResult();

        // Assert
        Assert.AreEqual(ShmDrainStatus.Canceled, result.Status);
        Assert.AreEqual(0, result.Receives);
        Assert.True(result.IsOk);
    }

    /// <summary>Verifies immutable builders do not alias and take can be extended.</summary>
    [Test]
    public void ImmutableBuildersDoNotAliasAndTakeCanBeExtended()
    {
        // Arrange
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options(4, 16));

        // Act
        List<bool> sends =
        [
            channel.TrySend("a"u8).IsPublished,
            channel.TrySend("b"u8).IsPublished,
        ];
        ShmConsume baseRecipe = channel.Consume();
        ShmConsume rejectAll = baseRecipe.KeepIf(static _ => false);
        ShmConsume acceptAll = baseRecipe.KeepIf(static _ => true);
        bool rejectCalled = false;
        ShmDrainResult rejected = rejectAll.Take(1).TryForEach(_ =>
        {
            rejectCalled = true;
            return ShmFlow.Continue;
        });
        sends.Add(channel.TrySend("c"u8).IsPublished);
        ShmDrainResult accepted = acceptAll.Take(1).KeepIf(static payload => payload.Size == 1)
            .TryForEach(static _ => ShmFlow.Continue);
        ShmConsume invalid = default;
        bool defaultThrew = false;
        try
        {
            _ = invalid.TryForEach(static _ => ShmFlow.Continue);
        }
        catch (InvalidOperationException)
        {
            defaultThrew = true;
        }

        // Assert
        Assert.True(sends[0]);
        Assert.True(sends[1]);
        Assert.True(sends[2]);
        Assert.AreEqual(ShmDrainStatus.Empty, rejected.Status);
        Assert.False(rejectCalled);
        Assert.AreEqual(2, rejected.Releases);
        Assert.AreEqual(ShmDrainStatus.Completed, accepted.Status);
        Assert.AreEqual(1, accepted.Matches);
        Assert.True(defaultThrew);
    }

    /// <summary>Verifies cancellation before receive does not consume.</summary>
    [Test]
    public void CancellationBeforeReceiveDoesNotConsume()
    {
        // Arrange
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options(2, 16));
        using CancellationTokenSource canceled = new();

        // Act
        bool sent = channel.TrySend("kept"u8).IsPublished;
        canceled.Cancel();
        bool called = false;
        ShmDrainResult result = channel.Consume()
            .WithCancellation(canceled.Token)
            .TryForEach(_ =>
            {
                called = true;
                return ShmFlow.Continue;
            });
        ShmDrainResult remaining = channel.Consume().Take(1).TryForEach(
            static _ => ShmFlow.Continue);

        // Assert
        Assert.True(sent);
        Assert.AreEqual(ShmDrainStatus.Canceled, result.Status);
        Assert.AreEqual(0, result.Attempts);
        Assert.False(called);
        Assert.AreEqual(ShmDrainStatus.Completed, remaining.Status);
    }

    /// <summary>Verifies throwing predicate releases the slot.</summary>
    [Test]
    public void ThrowingPredicateReleasesTheSlot()
    {
        // Arrange
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options(2, 16));

        // Act
        bool sent = channel.TrySend("one"u8).IsPublished;
        Exception? failure = TestEnvironment.CaptureException(
            () => _ = channel.Consume()
                .KeepIf(static _ => throw new InvalidOperationException("predicate"))
                .Take(1)
                .TryForEach(static _ => ShmFlow.Continue));
        long recycleAfterFailure = channel.RecycleFailures;
        bool sentAgain = channel.TrySend("two"u8).IsPublished;
        ShmDrainResult result = channel.Consume().Take(1).TryForEach(
            static _ => ShmFlow.Continue);
        long recycleAfterSuccess = channel.RecycleFailures;

        // Assert
        Assert.True(sent);
        Assert.That(failure, Is.TypeOf<InvalidOperationException>());
        Assert.AreEqual(0, recycleAfterFailure);
        Assert.True(sentAgain);
        Assert.AreEqual(ShmDrainStatus.Completed, result.Status);
        Assert.AreEqual(0, recycleAfterSuccess);
    }

    /// <summary>Verifies throwing action releases the slot.</summary>
    [Test]
    public void ThrowingActionReleasesTheSlot()
    {
        // Arrange
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options(2, 16));

        // Act
        List<bool> sends =
        [
            channel.TrySend("one"u8).IsPublished,
            channel.TrySend("two"u8).IsPublished,
        ];
        Exception? failure = TestEnvironment.CaptureException(
            () => _ = channel.Consume().Take(1).TryForEach(
                static _ => throw new InvalidOperationException("callback")));
        sends.Add(channel.TrySend("three"u8).IsPublished);

        // Assert
        Assert.True(sends[0]);
        Assert.True(sends[1]);
        Assert.True(sends[2]);
        Assert.That(failure, Is.TypeOf<InvalidOperationException>());
    }

    /// <summary>Verifies drain result keeps its positional shape.</summary>
    [Test]
    public void DrainResultKeepsItsPositionalShape()
    {
        // Act
        ShmDrainResult result = new(
            ShmDrainStatus.Requeued, 1, 2, 3, 4, TakeSatisfied: true)
        {
            Requeues = 5,
        };
        (ShmDrainStatus status, long attempts, long receives, long matches, long releases, bool takeSatisfied) = result;

        // Assert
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
        // Arrange
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options(8, 16));

        // Act
        List<bool> sends =
        [
            channel.TrySend("a"u8).IsPublished,
            channel.TrySend("b"u8).IsPublished,
        ];
        int ackedSize = 0;
        ShmDrainResult acked = channel.Consume().Take(1).TryForEachDisposition(
            0,
            (_, scoped payload) =>
            {
                ackedSize = payload.Size;
                return ShmDisposition.Ack;
            });
        sends.Add(channel.TrySend("c"u8).IsPublished);
        ShmDrainResult stopped = channel.Consume().Take(2).ForEachDisposition(
            0, static (_, scoped _) => ShmDisposition.AckAndStop);
        sends.Add(channel.TrySend("r"u8).IsPublished);
        ShmDrainResult requeued = channel.Consume().Take(2).TryForEachDisposition(
            0, static (_, scoped _) => ShmDisposition.Requeue);

        // Assert
        Assert.True(sends[0]);
        Assert.True(sends[1]);
        Assert.True(sends[2]);
        Assert.True(sends[3]);
        Assert.AreEqual(ShmDrainStatus.Completed, acked.Status);
        Assert.AreEqual(1, acked.Attempts);
        Assert.AreEqual(1, acked.Receives);
        Assert.AreEqual(1, acked.Matches);
        Assert.AreEqual(1, acked.Releases);
        Assert.AreEqual(0, acked.Requeues);
        Assert.AreEqual(1, ackedSize);
        Assert.AreEqual(ShmDrainStatus.Stopped, stopped.Status);
        Assert.AreEqual(1, stopped.Receives);
        Assert.AreEqual(1, stopped.Matches);
        Assert.AreEqual(1, stopped.Releases);
        Assert.AreEqual(0, stopped.Requeues);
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
        // Arrange
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options(4, 16));
        int callbackSize = 0;
        byte callbackFirst = 0;

        // Act
        List<bool> sends =
        [
            channel.TrySend("A"u8).IsPublished,
            channel.TrySend("B"u8).IsPublished,
        ];
        ShmDrainResult requeued = channel.Consume().Take(1).TryForEachDisposition(
            0,
            (_, payload) =>
            {
                callbackSize = payload.Size;
                callbackFirst = payload.At(0);
                return ShmDisposition.Requeue;
            });

        byte[] buffer = new byte[channel.SlotSize];
        bool firstDelivered = channel.TryReceive(buffer, out int firstLength).IsDelivered;
        byte firstByte = buffer[0];
        bool secondDelivered = channel.TryReceive(buffer, out int secondLength).IsDelivered;
        byte secondByte = buffer[0];
        ShmReceiveStatus emptyStatus = channel.TryReceive(buffer, out _).Status;

        // Assert
        Assert.True(sends[0]);
        Assert.True(sends[1]);
        Assert.AreEqual(1, callbackSize);
        Assert.AreEqual((byte)'A', callbackFirst);
        Assert.AreEqual(ShmDrainStatus.Requeued, requeued.Status);
        Assert.AreEqual(1, requeued.Matches);
        Assert.AreEqual(0, requeued.Releases);
        Assert.AreEqual(1, requeued.Requeues);
        Assert.True(requeued.TakeSatisfied);
        Assert.True(firstDelivered);
        Assert.AreEqual(1, firstLength);
        Assert.AreEqual((byte)'B', firstByte);
        Assert.True(secondDelivered);
        Assert.AreEqual(1, secondLength);
        Assert.AreEqual((byte)'A', secondByte);
        Assert.AreEqual(ShmReceiveStatus.Empty, emptyStatus);
    }

    /// <summary>Verifies requeue preserves empty payload.</summary>
    [Test]
    public void RequeuePreservesEmptyPayload()
    {
        // Arrange
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options(4, 16));
        bool callbackEmpty = false;

        // Act
        List<bool> sends =
        [
            channel.TrySend([]).IsPublished,
            channel.TrySend("x"u8).IsPublished,
        ];
        ShmDrainResult requeued = channel.Consume().Take(1).TryForEachDisposition(
            0,
            (_, scoped payload) =>
            {
                callbackEmpty = payload.IsEmpty;
                return ShmDisposition.Requeue;
            });

        byte[] buffer = new byte[channel.SlotSize];
        bool firstDelivered = channel.TryReceive(buffer, out int firstLength).IsDelivered;
        byte firstByte = buffer[0];
        bool secondDelivered = channel.TryReceive(buffer, out int secondLength).IsDelivered;
        ShmReceiveStatus emptyStatus = channel.TryReceive(buffer, out _).Status;

        // Assert
        Assert.True(sends[0]);
        Assert.True(sends[1]);
        Assert.True(callbackEmpty);
        Assert.AreEqual(ShmDrainStatus.Requeued, requeued.Status);
        Assert.AreEqual(1, requeued.Requeues);
        Assert.True(firstDelivered);
        Assert.AreEqual(1, firstLength);
        Assert.AreEqual((byte)'x', firstByte);
        Assert.True(secondDelivered);
        Assert.AreEqual(0, secondLength);
        Assert.AreEqual(ShmReceiveStatus.Empty, emptyStatus);
    }

    /// <summary>Verifies timeout precedence and validation.</summary>
    [Test]
    public void TimeoutPrecedenceAndValidation()
    {
        // Arrange
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options(2, 16));
        using CancellationTokenSource canceled = new();

        // Act
        bool sent = channel.TrySend("kept"u8).IsPublished;
        ShmDrainResult completed = channel.Consume()
            .WithTimeout(TimeSpan.Zero)
            .Take(0)
            .TryForEachDisposition(
                0, static (_, scoped _) => ShmDisposition.Ack);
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
        ShmDrainResult timedOut = channel.Consume()
            .WithTimeout(TimeSpan.Zero)
            .AttemptBudget(0)
            .TryForEachDisposition(
                0, static (_, scoped _) => ShmDisposition.Ack);
        Exception? millisecondTimeout = TestEnvironment.CaptureException(
            () => channel.Consume().WithTimeout(TimeSpan.FromMilliseconds(-1)));
        Exception? tickTimeout = TestEnvironment.CaptureException(
            () => channel.Consume().Take(1).WithTimeout(TimeSpan.FromTicks(-1)));
        ShmDrainResult remaining = channel.Consume().Take(1).TryForEach(
            static _ => ShmFlow.Continue);

        // Assert
        Assert.True(sent);
        Assert.AreEqual(ShmDrainStatus.Completed, completed.Status);
        Assert.AreEqual(ShmDrainStatus.Canceled, canceledResult.Status);
        Assert.AreEqual(ShmDrainStatus.TimedOut, timedOut.Status);
        Assert.AreEqual(0, timedOut.Attempts);
        Assert.AreEqual(0, timedOut.Receives);
        Assert.True(timedOut.IsOk);
        Assert.False(called);
        Assert.That(millisecondTimeout, Is.TypeOf<ArgumentOutOfRangeException>());
        Assert.IsNull(((ArgumentOutOfRangeException)millisecondTimeout!).ActualValue);
        Assert.That(tickTimeout, Is.TypeOf<ArgumentOutOfRangeException>());
        Assert.AreEqual(ShmDrainStatus.Completed, remaining.Status);
    }

    /// <summary>Verifies timeout after work is observed at the next boundary.</summary>
    [Test]
    public void TimeoutAfterWorkIsObservedAtTheNextBoundary()
    {
        // Arrange
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options(2, 16));

        // Act
        bool sent = channel.TrySend("one"u8).IsPublished;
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

        // Assert
        Assert.True(sent);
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
        // Arrange
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options(2, 16));

        // Act
        ShmDrainResult result = channel.Consume()
            .WithTimeout(TimeSpan.FromMilliseconds(100))
            .Take(1)
            .ForEachDisposition(
                0, static (_, scoped _) => ShmDisposition.Ack);

        // Assert
        Assert.AreEqual(ShmDrainStatus.TimedOut, result.Status);
        Assert.Greater(result.Attempts, 0);
        Assert.AreEqual(0, result.Receives);
        Assert.True(result.IsOk);
    }

    /// <summary>Verifies invalid disposition releases once and throws.</summary>
    [Test]
    public void InvalidDispositionReleasesOnceAndThrows()
    {
        // Arrange
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options(4, 16));

        // Act
        List<bool> sends =
        [
            channel.TrySend("bad"u8).IsPublished,
            channel.TrySend("good"u8).IsPublished,
        ];
        Exception? failure = TestEnvironment.CaptureException(
            () => _ = channel.Consume().Take(1).TryForEachDisposition(
                0,
                static (_, scoped _) => (ShmDisposition)99));
        long recycleFailures = channel.RecycleFailures;
        byte[] buffer = new byte[channel.SlotSize];
        bool delivered = channel.TryReceive(buffer, out int length).IsDelivered;
        byte firstByte = buffer[0];
        ShmReceiveStatus emptyStatus = channel.TryReceive(buffer, out _).Status;

        // Assert
        Assert.True(sends[0]);
        Assert.True(sends[1]);
        Assert.That(failure, Is.TypeOf<InvalidOperationException>());
        Assert.AreEqual(0, recycleFailures);
        Assert.True(delivered);
        Assert.AreEqual(4, length);
        Assert.AreEqual((byte)'g', firstByte);
        Assert.AreEqual(ShmReceiveStatus.Empty, emptyStatus);
    }

    /// <summary>Verifies requeue failure preserves snapshot and does not release.</summary>
    [Test]
    public void RequeueFailurePreservesSnapshotAndDoesNotRelease()
    {
        // Arrange
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options(4, 16));

        // Act
        List<bool> sends =
        [
            channel.TrySend("first"u8).IsPublished,
            channel.TrySend("second"u8).IsPublished,
        ];
        ShmChannel.TestResetReleaseAttempts();
        Exception? failure = TestEnvironment.CaptureException(
            () => _ = channel.Consume().Take(4).TryForEachDisposition(
                channel,
                static (owner, scoped _) =>
                {
                    owner.TestExhaustDataQueue();
                    return ShmDisposition.Requeue;
                }));
        long recycleFailures = channel.RecycleFailures;
        ulong releaseAttempts = ShmChannel.TestReleaseAttempts();

        /* Two sends consumed two of four slots; the requeue failure abandoned
         * the received slot.  Restore the test horizon and fill the remaining
         * two free slots before asserting. */
        channel.TestRestoreLimits();
        bool thirdSent = channel.TrySend("third"u8).IsPublished;
        bool fourthSent = channel.TrySend("fourth"u8).IsPublished;
        ShmSendStatus fifthStatus = channel.TrySend("fifth"u8).Status;

        // Assert
        ShmException exception = (ShmException)failure!;
        Assert.True(sends[0]);
        Assert.True(sends[1]);
        Assert.That(failure, Is.TypeOf<ShmException>());
        Assert.AreEqual(ShmStatus.Exhausted, exception.Status);
        Assert.AreEqual(1, exception.Attempts);
        Assert.AreEqual(1, exception.Receives);
        Assert.AreEqual(1, exception.Matches);
        Assert.AreEqual(0, exception.Releases);
        Assert.AreEqual(0, exception.Requeues);
        Assert.AreEqual(ShmCleanupOutcome.Failed, exception.Cleanup);
        Assert.AreEqual(ShmStatus.Exhausted, exception.CleanupStatus);
        Assert.AreEqual(ShmDisposition.Requeue, exception.Disposition);
        Assert.True(exception.ActionInvoked);
        Assert.AreEqual(1, recycleFailures);
        Assert.AreEqual(0, releaseAttempts);
        Assert.True(thirdSent);
        Assert.True(fourthSent);
        Assert.AreEqual(ShmSendStatus.NoBuffer, fifthStatus);
    }

    /// <summary>Verifies filter cleanup failure does not report an action disposition.</summary>
    [Test]
    public void FilterCleanupFailureDoesNotReportAnActionDisposition()
    {
        // Arrange
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options(4, 16));

        // Act
        bool sent = channel.TrySend("filtered"u8).IsPublished;
        ShmChannel.TestResetReleaseAttempts();
        Exception? failure = TestEnvironment.CaptureException(
            () => _ = channel.Consume()
                .KeepIf(_ =>
                {
                    channel.TestExhaustDataQueue();
                    return false;
                })
                .Take(1)
                .TryForEachDisposition(
                    static _ => ShmDisposition.Ack));

        /* The failure is fully materialized; restore the production horizon
         * before asserting so a failed assert cannot leave the shared queue
         * limits at zero. */
        channel.TestRestoreLimits();
        long recycleFailures = channel.RecycleFailures;
        ulong releaseAttempts = ShmChannel.TestReleaseAttempts();

        // Assert
        ShmException exception = (ShmException)failure!;
        Assert.True(sent);
        Assert.That(failure, Is.TypeOf<ShmException>());
        Assert.AreEqual(ShmStatus.Exhausted, exception.Status);
        Assert.AreEqual(ShmStatus.Exhausted, exception.CleanupStatus);
        Assert.AreEqual(1, exception.Receives);
        Assert.AreEqual(0, exception.Matches);
        Assert.AreEqual(0, exception.Releases);
        Assert.AreEqual(0, exception.Requeues);
        Assert.False(exception.ActionInvoked);
        Assert.IsNull(exception.Disposition);
        Assert.AreEqual(ShmCleanupOutcome.Failed, exception.Cleanup);
        Assert.AreEqual(1, recycleFailures);
        Assert.AreEqual(1, releaseAttempts);
    }

    /// <summary>Verifies disposition callback exception releases once.</summary>
    [Test]
    public void DispositionCallbackExceptionReleasesOnce()
    {
        // Arrange
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options(4, 16));

        // Act
        List<bool> sends =
        [
            channel.TrySend("one"u8).IsPublished,
            channel.TrySend("two"u8).IsPublished,
        ];
        Exception? failure = TestEnvironment.CaptureException(
            () => _ = channel.Consume().Take(1).TryForEachDisposition(
                0,
                static (_, scoped _) =>
                    throw new InvalidOperationException("callback")));
        long recycleFailures = channel.RecycleFailures;
        byte[] buffer = new byte[channel.SlotSize];
        bool delivered = channel.TryReceive(buffer, out int length).IsDelivered;
        byte firstByte = buffer[0];
        sends.Add(channel.TrySend("three"u8).IsPublished);

        // Assert
        Assert.True(sends[0]);
        Assert.True(sends[1]);
        Assert.True(sends[2]);
        Assert.That(failure, Is.TypeOf<InvalidOperationException>());
        Assert.AreEqual(0, recycleFailures);
        Assert.True(delivered);
        Assert.AreEqual(3, length);
        Assert.AreEqual((byte)'t', firstByte);
    }

    /// <summary>Verifies callback can dispose its channel and requeue.</summary>
    [Test]
    public void CallbackCanDisposeItsChannelAndRequeue()
    {
        // Arrange
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel owner = ShmChannel.Connect(name, Options(4, 16));
        using ShmChannel survivor = ShmChannel.Connect(name, Options(4, 16));
        int callbackSize = 0;

        // Act
        bool sent = owner.TrySend("held"u8).IsPublished;
        ShmDrainResult result = owner.Consume().Take(1).TryForEachDisposition(
            owner,
            (channel, scoped payload) =>
            {
                callbackSize = payload.Size;
                channel.Dispose();
                return ShmDisposition.Requeue;
            });
        Exception? sendAfterDispose =
            TestEnvironment.CaptureException(() => owner.TrySend("x"u8));
        byte[] buffer = new byte[survivor.SlotSize];
        bool delivered = survivor.TryReceive(buffer, out int length).IsDelivered;
        byte firstByte = buffer[0];

        // Assert
        Assert.True(sent);
        Assert.AreEqual(4, callbackSize);
        Assert.AreEqual(ShmDrainStatus.Requeued, result.Status);
        Assert.AreEqual(1, result.Receives);
        Assert.AreEqual(1, result.Matches);
        Assert.AreEqual(0, result.Releases);
        Assert.AreEqual(1, result.Requeues);
        Assert.That(sendAfterDispose, Is.TypeOf<ObjectDisposedException>());
        Assert.True(delivered);
        Assert.AreEqual(4, length);
        Assert.AreEqual((byte)'h', firstByte);
    }
}
