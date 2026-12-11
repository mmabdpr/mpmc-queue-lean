// Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
// SPDX-License-Identifier: CPAL-1.0

using System.Diagnostics.CodeAnalysis;
using NUnit.Framework;

namespace Mpmc.Lean.Tests;

/// <summary>Exercises the value types, result shapes, and borrowed payload views.</summary>
[SuppressMessage("Design", "CA1515:Consider making public types internal",
    Justification = "NUnit discovers public test fixtures; the test assembly is not a shipped API.")]
public sealed class TypesCoverageTests
{
    /// <summary>Verifies send result delivery and cancellation predicates.</summary>
    [Test]
    public void SendResultPredicatesDistinguishDelivery()
    {
        ShmSendResult published = new(
            ShmSendDisposition.Published,
            ShmSendStatus.Ok,
            ShmCleanupOutcome.Succeeded,
            ShmStatus.Ok);
        Assert.That(published.IsPublished, Is.True);
        Assert.That(published.IsCanceled, Is.False);

        ShmSendResult canceled = new(
            ShmSendDisposition.Canceled,
            ShmSendStatus.Ok,
            ShmCleanupOutcome.NotAttempted,
            ShmStatus.Ok);
        Assert.That(canceled.IsPublished, Is.False);
        Assert.That(canceled.IsCanceled, Is.True);

        ShmSendResult failed = new(
            ShmSendDisposition.Failed,
            ShmSendStatus.Corrupt,
            ShmCleanupOutcome.Failed,
            ShmStatus.Corrupt);
        Assert.That(failed.IsPublished, Is.False);
        Assert.That(failed.IsCanceled, Is.False);
    }

    /// <summary>Verifies the receive result exposes delivery and native fields.</summary>
    [Test]
    public void ReceiveResultExposesDelivery()
    {
        ShmReceiveResult delivered = new(
            ShmReceiveStatus.Ok,
            ShmCleanupOutcome.Succeeded,
            ShmStatus.Ok);
        Assert.That(delivered.IsDelivered, Is.True);

        ShmReceiveResult empty = new(
            ShmReceiveStatus.Empty,
            ShmCleanupOutcome.NotAttempted,
            ShmStatus.Empty);
        Assert.That(empty.IsDelivered, Is.False);
        Assert.That(empty.Status, Is.EqualTo(ShmReceiveStatus.Empty));
        Assert.That(empty.Cleanup, Is.EqualTo(ShmCleanupOutcome.NotAttempted));
        Assert.That(empty.CleanupStatus, Is.EqualTo(ShmStatus.Empty));
    }

    /// <summary>Verifies exception metadata, including the native status code.</summary>
    [Test]
    public void ExceptionExposesNativeMetadata()
    {
        ShmException exception = new(ShmStatus.Busy)
        {
            Attempts = 1,
            Receives = 2,
            Matches = 3,
            Releases = 4,
            ReceiveStatus = ShmReceiveStatus.Corrupt,
            Cleanup = ShmCleanupOutcome.Failed,
            CleanupStatus = ShmStatus.Io,
            ActionInvoked = true,
            Disposition = ShmDisposition.Requeue,
            Requeues = 5,
        };

        Assert.That(exception.Status, Is.EqualTo(ShmStatus.Busy));
        Assert.That(exception.NativeStatusCode, Is.EqualTo((int)ShmStatus.Busy));
        Assert.That(exception.Attempts, Is.EqualTo(1));
        Assert.That(exception.Receives, Is.EqualTo(2));
        Assert.That(exception.Matches, Is.EqualTo(3));
        Assert.That(exception.Releases, Is.EqualTo(4));
        Assert.That(exception.ReceiveStatus, Is.EqualTo(ShmReceiveStatus.Corrupt));
        Assert.That(exception.Cleanup, Is.EqualTo(ShmCleanupOutcome.Failed));
        Assert.That(exception.CleanupStatus, Is.EqualTo(ShmStatus.Io));
        Assert.That(exception.ActionInvoked, Is.True);
        Assert.That(exception.Disposition, Is.EqualTo(ShmDisposition.Requeue));
        Assert.That(exception.Requeues, Is.EqualTo(5));
    }

    /// <summary>Verifies the generation nonce and option defaults.</summary>
    [Test]
    public void GenerationAndOptionsCarryValues()
    {
        UInt128 value = new(0x1234_5678_9abc_def0UL, 0x0fed_cba9_8765_4321UL);
        ShmGeneration generation = new(value);
        Assert.That(generation.Value, Is.EqualTo(value));

        ShmOptions options = new(16, 64);
        Assert.That(options.Capacity, Is.EqualTo(16));
        Assert.That(options.SlotSize, Is.EqualTo(64));
        Assert.That(options.Peers, Is.EqualTo(ShmPeers.None));
    }

    /// <summary>Verifies every normal drain status is successful and unknown values are not.</summary>
    [Test]
    public void DrainResultIsOkForEveryNormalStatus()
    {
        foreach (ShmDrainStatus status in Enum.GetValues<ShmDrainStatus>())
        {
            ShmDrainResult result = new(status, 0, 0, 0, 0, false) { Requeues = 1 };
            Assert.That(result.IsOk, Is.True, status.ToString());
            Assert.That(result.Requeues, Is.EqualTo(1));
        }

        ShmDrainResult unknown = new((ShmDrainStatus)99, 1, 2, 3, 4, true);
        Assert.That(unknown.IsOk, Is.False);
        Assert.That(unknown.Attempts, Is.EqualTo(1));
        Assert.That(unknown.Receives, Is.EqualTo(2));
        Assert.That(unknown.Matches, Is.EqualTo(3));
        Assert.That(unknown.Releases, Is.EqualTo(4));
        Assert.That(unknown.TakeSatisfied, Is.True);
    }

    /// <summary>Verifies write decisions compare by publish flag and length.</summary>
    [Test]
    public void WriteDecisionComparesAndValidatesLength()
    {
        ShmWriteDecision cancel = ShmWriteDecision.Cancel;
        Assert.That(cancel.ShouldPublish, Is.False);
        Assert.That(cancel.Length, Is.Zero);

        ShmWriteDecision empty = ShmWriteDecision.Publish(0);
        Assert.That(empty.ShouldPublish, Is.True);
        Assert.That(empty.Length, Is.Zero);

        ShmWriteDecision publish = ShmWriteDecision.Publish(7);
        Assert.That(publish == ShmWriteDecision.Publish(7), Is.True);
        Assert.That(publish != cancel, Is.True);
        Assert.That(publish.Equals((object)ShmWriteDecision.Publish(7)), Is.True);
        Assert.That(publish.Equals("not a decision"), Is.False);
        Assert.That(publish.GetHashCode(), Is.EqualTo(ShmWriteDecision.Publish(7).GetHashCode()));
        Assert.That(cancel == default, Is.True);

        _ = Assert.Throws<ArgumentOutOfRangeException>(
            () => _ = ShmWriteDecision.Publish(-1));
    }

    /// <summary>Verifies the borrowed view reports size, emptiness, and indexing.</summary>
    [Test]
    public void BorrowExposesPayloadProperties()
    {
        ShmBorrow empty = default;
        Assert.That(empty.IsEmpty, Is.True);
        Assert.That(empty.Size, Is.Zero);

        ShmBorrow borrow = new([1, 2, 3]);
        Assert.That(borrow.IsEmpty, Is.False);
        Assert.That(borrow.Size, Is.EqualTo(3));
        Assert.That(borrow.At(0), Is.EqualTo((byte)1));
        Assert.That(borrow.At(2), Is.EqualTo((byte)3));
        _ = Assert.Throws<ArgumentOutOfRangeException>(() => _ = new ShmBorrow([1]).At(-1));
        _ = Assert.Throws<ArgumentOutOfRangeException>(() => _ = new ShmBorrow([1]).At(1));
    }

    /// <summary>Verifies hashing, comparison, searching, and prefix matching.</summary>
    [Test]
    public void BorrowSupportsHashCompareFindAndPrefix()
    {
        ShmBorrow empty = default;
        Assert.That(empty.Hash(), Is.EqualTo(14695981039346656037UL));

        ShmBorrow borrow = new([1, 2, 3]);
        Assert.That(borrow.Hash(), Is.EqualTo(0xd0aa6218672cf5abUL));
        Assert.That(borrow.Find(2), Is.EqualTo(1));
        Assert.That(borrow.Find(9), Is.EqualTo(-1));
        Assert.That(borrow.StartsWith([1, 2]), Is.True);
        Assert.That(borrow.StartsWith([2]), Is.False);

        ShmBorrow same = new([1, 2, 3]);
        ShmBorrow larger = new([1, 2, 4]);
        Assert.That(borrow.Compare(same), Is.Zero);
        Assert.That(borrow.Compare(larger), Is.LessThan(0));
        Assert.That(larger.Compare(borrow), Is.GreaterThan(0));
    }

    /// <summary>Verifies CRC-32 against the standard check vector.</summary>
    [Test]
    public void BorrowComputesCrc32()
    {
        Assert.That(new ShmBorrow([]).Crc32(), Is.Zero);
        Assert.That(new ShmBorrow("123456789"u8).Crc32(), Is.EqualTo(0xCBF43926u));
    }

    /// <summary>Verifies little- and big-endian primitive reads.</summary>
    [Test]
    public void BorrowReadsBothEndiannesses()
    {
        byte[] bytes = [0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08];
        ShmBorrow borrow = new(bytes);

        Assert.That(borrow.LoadUInt16(0), Is.EqualTo((ushort)0x0201));
        Assert.That(borrow.LoadUInt16(0, false), Is.EqualTo((ushort)0x0102));
        Assert.That(borrow.LoadUInt32(0), Is.EqualTo(0x04030201u));
        Assert.That(borrow.LoadUInt32(0, false), Is.EqualTo(0x01020304u));
        Assert.That(borrow.LoadUInt64(0), Is.EqualTo(0x0807060504030201UL));
        Assert.That(borrow.LoadUInt64(0, false), Is.EqualTo(0x0102030405060708UL));
    }

    /// <summary>Verifies every slice bound is rejected for each primitive width.</summary>
    [Test]
    public void BorrowRejectsOutOfRangeSlices()
    {
        _ = Assert.Throws<ArgumentOutOfRangeException>(
            () => _ = new ShmBorrow(new byte[8]).LoadUInt16(-1));
        _ = Assert.Throws<ArgumentOutOfRangeException>(
            () => _ = new ShmBorrow(new byte[8]).LoadUInt16(9));
        _ = Assert.Throws<ArgumentOutOfRangeException>(
            () => _ = new ShmBorrow(new byte[8]).LoadUInt16(7));

        _ = Assert.Throws<ArgumentOutOfRangeException>(
            () => _ = new ShmBorrow(new byte[8]).LoadUInt32(-1));
        _ = Assert.Throws<ArgumentOutOfRangeException>(
            () => _ = new ShmBorrow(new byte[8]).LoadUInt32(9));
        _ = Assert.Throws<ArgumentOutOfRangeException>(
            () => _ = new ShmBorrow(new byte[8]).LoadUInt32(5));

        _ = Assert.Throws<ArgumentOutOfRangeException>(
            () => _ = new ShmBorrow(new byte[8]).LoadUInt64(-1));
        _ = Assert.Throws<ArgumentOutOfRangeException>(
            () => _ = new ShmBorrow(new byte[8]).LoadUInt64(9));
        _ = Assert.Throws<ArgumentOutOfRangeException>(
            () => _ = new ShmBorrow(new byte[8]).LoadUInt64(1));
    }

    /// <summary>Verifies the warm-up path initializes the lookup table.</summary>
    [Test]
    public void BorrowWarmUpInitializesTable()
    {
        ShmBorrow.WarmUp();
        Assert.That(new ShmBorrow([0]).Crc32(), Is.EqualTo(0xD202EF8Du));
    }
}
