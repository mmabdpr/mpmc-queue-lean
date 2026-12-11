// Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
// SPDX-License-Identifier: CPAL-1.0

using System.Diagnostics.CodeAnalysis;
using NUnit.Framework;

namespace Mpmc.Lean.Tests;

/// <summary>Exercises the value types, result shapes, and borrowed payload views.</summary>
/// <remarks>
/// Value-shape tests construct the values under test in the Act phase and assert
/// on their public properties afterwards. The enumeration tests that build a
/// result per status use an Act loop that materializes the results, followed by
/// a separate Assert loop.
/// </remarks>
[SuppressMessage("Design", "CA1515:Consider making public types internal",
    Justification = "NUnit discovers public test fixtures; the test assembly is not a shipped API.")]
public sealed class TypesCoverageTests
{
    /// <summary>Verifies send result delivery and cancellation predicates.</summary>
    [Test]
    public void SendResultPredicatesDistinguishDelivery()
    {
        // Act
        ShmSendResult published = new(
            ShmSendDisposition.Published,
            ShmSendStatus.Ok,
            ShmCleanupOutcome.Succeeded,
            ShmStatus.Ok);
        ShmSendResult canceled = new(
            ShmSendDisposition.Canceled,
            ShmSendStatus.Ok,
            ShmCleanupOutcome.NotAttempted,
            ShmStatus.Ok);
        ShmSendResult failed = new(
            ShmSendDisposition.Failed,
            ShmSendStatus.Corrupt,
            ShmCleanupOutcome.Failed,
            ShmStatus.Corrupt);

        // Assert
        Assert.That(published.IsPublished, Is.True);
        Assert.That(published.IsCanceled, Is.False);
        Assert.That(canceled.IsPublished, Is.False);
        Assert.That(canceled.IsCanceled, Is.True);
        Assert.That(failed.IsPublished, Is.False);
        Assert.That(failed.IsCanceled, Is.False);
    }

    /// <summary>Verifies the receive result exposes delivery and native fields.</summary>
    [Test]
    public void ReceiveResultExposesDelivery()
    {
        // Act
        ShmReceiveResult delivered = new(
            ShmReceiveStatus.Ok,
            ShmCleanupOutcome.Succeeded,
            ShmStatus.Ok);
        ShmReceiveResult empty = new(
            ShmReceiveStatus.Empty,
            ShmCleanupOutcome.NotAttempted,
            ShmStatus.Empty);

        // Assert
        Assert.That(delivered.IsDelivered, Is.True);
        Assert.That(empty.IsDelivered, Is.False);
        Assert.That(empty.Status, Is.EqualTo(ShmReceiveStatus.Empty));
        Assert.That(empty.Cleanup, Is.EqualTo(ShmCleanupOutcome.NotAttempted));
        Assert.That(empty.CleanupStatus, Is.EqualTo(ShmStatus.Empty));
    }

    /// <summary>Verifies exception metadata, including the native status code.</summary>
    [Test]
    public void ExceptionExposesNativeMetadata()
    {
        // Act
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

        // Assert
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
        // Arrange
        UInt128 value = new(0x1234_5678_9abc_def0UL, 0x0fed_cba9_8765_4321UL);

        // Act
        ShmGeneration generation = new(value);
        ShmOptions options = new(16, 64);

        // Assert
        Assert.That(generation.Value, Is.EqualTo(value));
        Assert.That(options.Capacity, Is.EqualTo(16));
        Assert.That(options.SlotSize, Is.EqualTo(64));
        Assert.That(options.Peers, Is.EqualTo(ShmPeers.None));
    }

    /// <summary>Verifies every normal drain status is successful and unknown values are not.</summary>
    [Test]
    public void DrainResultIsOkForEveryNormalStatus()
    {
        // Arrange and Act
        List<(ShmDrainStatus Status, ShmDrainResult Result)> normal = [];
        foreach (ShmDrainStatus status in Enum.GetValues<ShmDrainStatus>())
        {
            normal.Add(
                (status, new ShmDrainResult(status, 0, 0, 0, 0, false) { Requeues = 1 }));
        }
        ShmDrainResult unknown = new((ShmDrainStatus)99, 1, 2, 3, 4, true);

        // Assert
        foreach ((ShmDrainStatus status, ShmDrainResult result) in normal)
        {
            Assert.That(result.IsOk, Is.True, status.ToString());
            Assert.That(result.Requeues, Is.EqualTo(1));
        }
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
        // Act
        ShmWriteDecision cancel = ShmWriteDecision.Cancel;
        ShmWriteDecision empty = ShmWriteDecision.Publish(0);
        ShmWriteDecision publish = ShmWriteDecision.Publish(7);
        Exception? negativeLengthFailure = TestEnvironment.CaptureException(
            () => _ = ShmWriteDecision.Publish(-1));

        // Assert
        Assert.That(cancel.ShouldPublish, Is.False);
        Assert.That(cancel.Length, Is.Zero);
        Assert.That(empty.ShouldPublish, Is.True);
        Assert.That(empty.Length, Is.Zero);
        Assert.That(publish == ShmWriteDecision.Publish(7), Is.True);
        Assert.That(publish != cancel, Is.True);
        Assert.That(publish.Equals((object)ShmWriteDecision.Publish(7)), Is.True);
        Assert.That(publish.Equals("not a decision"), Is.False);
        Assert.That(publish.GetHashCode(), Is.EqualTo(ShmWriteDecision.Publish(7).GetHashCode()));
        Assert.That(cancel == default, Is.True);
        Assert.That(negativeLengthFailure, Is.TypeOf<ArgumentOutOfRangeException>());
    }

    /// <summary>Verifies the borrowed view reports size, emptiness, and indexing.</summary>
    [Test]
    public void BorrowExposesPayloadProperties()
    {
        // Arrange
        ShmBorrow empty = default;

        // Act
        ShmBorrow borrow = new([1, 2, 3]);
        Exception? negativeIndexFailure = TestEnvironment.CaptureException(() => _ = new ShmBorrow([1]).At(-1));
        Exception? pastEndIndexFailure = TestEnvironment.CaptureException(() => _ = new ShmBorrow([1]).At(1));

        // Assert
        Assert.That(empty.IsEmpty, Is.True);
        Assert.That(empty.Size, Is.Zero);
        Assert.That(borrow.IsEmpty, Is.False);
        Assert.That(borrow.Size, Is.EqualTo(3));
        Assert.That(borrow.At(0), Is.EqualTo((byte)1));
        Assert.That(borrow.At(2), Is.EqualTo((byte)3));
        Assert.That(negativeIndexFailure, Is.TypeOf<ArgumentOutOfRangeException>());
        Assert.That(pastEndIndexFailure, Is.TypeOf<ArgumentOutOfRangeException>());
    }

    /// <summary>Verifies hashing, comparison, searching, and prefix matching.</summary>
    [Test]
    public void BorrowSupportsHashCompareFindAndPrefix()
    {
        // Arrange
        ShmBorrow empty = default;

        // Act
        ShmBorrow borrow = new([1, 2, 3]);
        ShmBorrow same = new([1, 2, 3]);
        ShmBorrow larger = new([1, 2, 4]);
        ulong emptyHash = empty.Hash();
        ulong borrowHash = borrow.Hash();

        // Assert
        Assert.That(emptyHash, Is.EqualTo(14695981039346656037UL));
        Assert.That(borrowHash, Is.EqualTo(0xd0aa6218672cf5abUL));
        Assert.That(borrow.Find(2), Is.EqualTo(1));
        Assert.That(borrow.Find(9), Is.EqualTo(-1));
        Assert.That(borrow.StartsWith([1, 2]), Is.True);
        Assert.That(borrow.StartsWith([2]), Is.False);
        Assert.That(borrow.Compare(same), Is.Zero);
        Assert.That(borrow.Compare(larger), Is.LessThan(0));
        Assert.That(larger.Compare(borrow), Is.GreaterThan(0));
    }

    /// <summary>Verifies CRC-32 against the standard check vector.</summary>
    [Test]
    public void BorrowComputesCrc32()
    {
        // Act
        ShmBorrow empty = new([]);
        ShmBorrow checkVector = new("123456789"u8);

        // Assert
        Assert.That(empty.Crc32(), Is.Zero);
        Assert.That(checkVector.Crc32(), Is.EqualTo(0xCBF43926u));
    }

    /// <summary>Verifies little- and big-endian primitive reads.</summary>
    [Test]
    public void BorrowReadsBothEndiannesses()
    {
        // Arrange
        byte[] bytes = [0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08];

        // Act
        ShmBorrow borrow = new(bytes);

        // Assert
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
        // Act
        Exception?[] failures =
        [
            TestEnvironment.CaptureException(() => _ = new ShmBorrow(new byte[8]).LoadUInt16(-1)),
            TestEnvironment.CaptureException(() => _ = new ShmBorrow(new byte[8]).LoadUInt16(9)),
            TestEnvironment.CaptureException(() => _ = new ShmBorrow(new byte[8]).LoadUInt16(7)),
            TestEnvironment.CaptureException(() => _ = new ShmBorrow(new byte[8]).LoadUInt32(-1)),
            TestEnvironment.CaptureException(() => _ = new ShmBorrow(new byte[8]).LoadUInt32(9)),
            TestEnvironment.CaptureException(() => _ = new ShmBorrow(new byte[8]).LoadUInt32(5)),
            TestEnvironment.CaptureException(() => _ = new ShmBorrow(new byte[8]).LoadUInt64(-1)),
            TestEnvironment.CaptureException(() => _ = new ShmBorrow(new byte[8]).LoadUInt64(9)),
            TestEnvironment.CaptureException(() => _ = new ShmBorrow(new byte[8]).LoadUInt64(1)),
        ];

        // Assert
        Assert.That(failures[0], Is.TypeOf<ArgumentOutOfRangeException>());
        Assert.That(failures[1], Is.TypeOf<ArgumentOutOfRangeException>());
        Assert.That(failures[2], Is.TypeOf<ArgumentOutOfRangeException>());
        Assert.That(failures[3], Is.TypeOf<ArgumentOutOfRangeException>());
        Assert.That(failures[4], Is.TypeOf<ArgumentOutOfRangeException>());
        Assert.That(failures[5], Is.TypeOf<ArgumentOutOfRangeException>());
        Assert.That(failures[6], Is.TypeOf<ArgumentOutOfRangeException>());
        Assert.That(failures[7], Is.TypeOf<ArgumentOutOfRangeException>());
        Assert.That(failures[8], Is.TypeOf<ArgumentOutOfRangeException>());
    }

    /// <summary>Verifies the warm-up path initializes the lookup table.</summary>
    [Test]
    public void BorrowWarmUpInitializesTable()
    {
        // Arrange
        ShmBorrow borrow = new([0]);

        // Act
        ShmBorrow.WarmUp();

        // Assert
        Assert.That(borrow.Crc32(), Is.EqualTo(0xD202EF8Du));
    }
}
