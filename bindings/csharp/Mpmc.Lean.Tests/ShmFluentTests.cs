// Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
// SPDX-License-Identifier: CPAL-1.0

using NUnit.Framework;

namespace Mpmc.Lean.Tests;

public sealed class ShmFluentTests
{
    private static ShmOptions Options(int slots = 8, int slotSize = 64) =>
        new(slots, slotSize, ShmPeers.SameUid);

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

    [Test]
    public void FiltersTakeAndEmptyPayloads()
    {
        using var scope = TestEnvironment.NewChannelScope(out string name);
        using var channel = ShmChannel.Connect(name, Options());
        Assert.True(channel.TrySend("a"u8).IsPublished);
        Assert.True(channel.TrySend(ReadOnlySpan<byte>.Empty).IsPublished);
        Assert.True(channel.TrySend("abc"u8).IsPublished);
        Assert.True(channel.TrySend("abcd"u8).IsPublished);

        var seen = new List<string>();
        var result = channel.Consume()
            .KeepIf(static payload => !payload.IsEmpty)
            .KeepIf(static payload => payload.Size >= 3)
            .Take(1)
            .TryForEach(payload =>
            {
                seen.Add(payload.Size.ToString());
                return ShmFlow.Continue;
            });
        Assert.AreEqual(ShmDrainStatus.Completed, result.Status);
        Assert.True(result.TakeSatisfied);
        Assert.AreEqual(3, result.Receives);
        Assert.AreEqual(1, result.Matches);
        Assert.AreEqual(3, result.Releases);
        CollectionAssert.AreEqual(new[] { "3" }, seen);

        Assert.True(channel.TrySend(ReadOnlySpan<byte>.Empty).IsPublished);
        bool sawEmpty = false;
        var empty = channel.Consume()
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

    [Test]
    public void TakeZeroAndBudgetZeroReceiveNothing()
    {
        using var scope = TestEnvironment.NewChannelScope(out string name);
        using var channel = ShmChannel.Connect(name, Options(4, 16));
        Assert.True(channel.TrySend("x"u8).IsPublished);

        bool called = false;
        var takeZero = channel.Consume().Take(0).TryForEach(_ =>
        {
            called = true;
            return ShmFlow.Continue;
        });
        Assert.AreEqual(ShmDrainStatus.Completed, takeZero.Status);
        Assert.AreEqual(0, takeZero.Attempts);
        Assert.False(called);

        var budgetZero = channel.Consume().AttemptBudget(0).TryForEach(
            static _ => ShmFlow.Continue);
        Assert.AreEqual(ShmDrainStatus.AttemptBudget, budgetZero.Status);
        Assert.AreEqual(0, budgetZero.Attempts);

        var remaining = channel.Consume().Take(1).TryForEach(
            static _ => ShmFlow.Continue);
        Assert.AreEqual(ShmDrainStatus.Completed, remaining.Status);
    }

    [Test]
    public void RejectedMessagesAreReleased()
    {
        using var scope = TestEnvironment.NewChannelScope(out string name);
        using var channel = ShmChannel.Connect(name, Options(2, 16));
        Assert.True(channel.TrySend("drop"u8).IsPublished);
        Assert.True(channel.TrySend("keep"u8).IsPublished);

        var result = channel.Consume()
            .KeepIf(static payload => payload.Size == 4 && payload.At(0) == (byte)'k')
            .Take(1)
            .TryForEach(static _ => ShmFlow.Continue);
        Assert.AreEqual(ShmDrainStatus.Completed, result.Status);
        Assert.AreEqual(2, result.Releases);

        Assert.True(channel.TrySend("one"u8).IsPublished);
        Assert.True(channel.TrySend("two"u8).IsPublished);
    }

    [Test]
    public void BorrowBuiltinsAndBounds()
    {
        using var scope = TestEnvironment.NewChannelScope(out string name);
        using var channel = ShmChannel.Connect(name, Options(4, 32));
        byte[] payloadBytes = [0x01, 0x00, 0x00, 0x00, 0x41, 0x42];
        Assert.True(channel.TrySend(payloadBytes).IsPublished);

        bool checkedValues = false;
        var result = channel.Consume().Take(1).TryForEach(payload =>
        {
            Assert.AreEqual(payloadBytes.Length, payload.Size);
            Assert.False(payload.IsEmpty);
            Assert.AreEqual((byte)0x01, payload.At(0));
            Assert.AreEqual(1u, payload.LoadUInt32(0, littleEndian: true));
            payload.At(0);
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
                payload.At(payload.Size);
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

        var empty = default(ShmBorrow);
        Assert.AreEqual(0, empty.Size);
        Assert.True(empty.IsEmpty);
        bool defaultThrew = false;
        try
        {
            empty.At(0);
        }
        catch (ArgumentOutOfRangeException)
        {
            defaultThrew = true;
        }
        Assert.True(defaultThrew);
    }

    [Test]
    public void ActionStopAndRemoved()
    {
        using var scope = TestEnvironment.NewChannelScope(out string name);
        using var channel = ShmChannel.Connect(name, Options(4, 16));
        Assert.True(channel.TrySend("a"u8).IsPublished);
        Assert.True(channel.TrySend("b"u8).IsPublished);

        var stopped = channel.Consume().Take(10).TryForEach(
            static _ => ShmFlow.Stop);
        Assert.AreEqual(ShmDrainStatus.Stopped, stopped.Status);
        Assert.AreEqual(1, stopped.Matches);
        Assert.AreEqual(1, stopped.Releases);

        Assert.True(channel.TrySend("kept"u8).IsPublished);
        Assert.AreEqual(ShmStatus.Ok, ShmChannel.Remove(name));
        var removed = channel.Consume().TryForEach(static _ => ShmFlow.Continue);
        Assert.AreEqual(ShmDrainStatus.Removed, removed.Status);
        Assert.True(removed.IsOk);
    }

    [Test]
    public void BlockingTerminalWakesOnCancellation()
    {
        using var scope = TestEnvironment.NewChannelScope(out string name);
        using var channel = ShmChannel.Connect(name, Options(2, 16));
        using var cancellation = new CancellationTokenSource();
        var task = Task.Run(() => channel.Consume()
            .WithCancellation(cancellation.Token)
            .Take(10)
            .ForEach(static _ => ShmFlow.Continue));
        Thread.Sleep(20);
        cancellation.Cancel();
        var result = task.GetAwaiter().GetResult();
        Assert.AreEqual(ShmDrainStatus.Canceled, result.Status);
        Assert.AreEqual(0, result.Receives);
        Assert.True(result.IsOk);
    }
    [Test]
    public void ImmutableBuildersDoNotAliasAndTakeCanBeExtended()
    {
        using var scope = TestEnvironment.NewChannelScope(out string name);
        using var channel = ShmChannel.Connect(name, Options(4, 16));
        Assert.True(channel.TrySend("a"u8).IsPublished);
        Assert.True(channel.TrySend("b"u8).IsPublished);

        var baseRecipe = channel.Consume();
        var rejectAll = baseRecipe.KeepIf(static _ => false);
        var acceptAll = baseRecipe.KeepIf(static _ => true);
        bool rejectCalled = false;
        var rejected = rejectAll.Take(1).TryForEach(_ =>
        {
            rejectCalled = true;
            return ShmFlow.Continue;
        });
        Assert.AreEqual(ShmDrainStatus.Empty, rejected.Status);
        Assert.False(rejectCalled);
        Assert.AreEqual(2, rejected.Releases);

        Assert.True(channel.TrySend("c"u8).IsPublished);
        var accepted = acceptAll.Take(1).KeepIf(static payload => payload.Size == 1)
            .TryForEach(static _ => ShmFlow.Continue);
        Assert.AreEqual(ShmDrainStatus.Completed, accepted.Status);
        Assert.AreEqual(1, accepted.Matches);

        bool defaultThrew = false;
        try
        {
            var invalid = default(ShmConsume);
            _ = invalid.TryForEach(static _ => ShmFlow.Continue);
        }
        catch (InvalidOperationException)
        {
            defaultThrew = true;
        }
        Assert.True(defaultThrew);
    }

    [Test]
    public void CancellationBeforeReceiveDoesNotConsume()
    {
        using var scope = TestEnvironment.NewChannelScope(out string name);
        using var channel = ShmChannel.Connect(name, Options(2, 16));
        Assert.True(channel.TrySend("kept"u8).IsPublished);

        using var canceled = new CancellationTokenSource();
        canceled.Cancel();
        bool called = false;
        var result = channel.Consume()
            .WithCancellation(canceled.Token)
            .TryForEach(_ =>
            {
                called = true;
                return ShmFlow.Continue;
            });
        Assert.AreEqual(ShmDrainStatus.Canceled, result.Status);
        Assert.AreEqual(0, result.Attempts);
        Assert.False(called);

        var remaining = channel.Consume().Take(1).TryForEach(
            static _ => ShmFlow.Continue);
        Assert.AreEqual(ShmDrainStatus.Completed, remaining.Status);
    }

    [Test]
    public void ThrowingPredicateReleasesTheSlot()
    {
        using var scope = TestEnvironment.NewChannelScope(out string name);
        using var channel = ShmChannel.Connect(name, Options(2, 16));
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
        var result = channel.Consume().Take(1).TryForEach(
            static _ => ShmFlow.Continue);
        Assert.AreEqual(ShmDrainStatus.Completed, result.Status);
        Assert.AreEqual(0, channel.RecycleFailures);
    }

    [Test]
    public void ThrowingActionReleasesTheSlot()
    {
        using var scope = TestEnvironment.NewChannelScope(out string name);
        using var channel = ShmChannel.Connect(name, Options(2, 16));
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

}
