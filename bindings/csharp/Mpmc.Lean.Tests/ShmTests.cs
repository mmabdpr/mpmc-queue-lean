// Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
// SPDX-License-Identifier: CPAL-1.0

using System.Diagnostics.CodeAnalysis;
using NUnit.Framework;

namespace Mpmc.Lean.Tests;

/// <summary>Verifies shared-memory send, receive, session, disposal, and allocation contracts.</summary>
/// <remarks>
/// Concurrency and finalization tests run workers and handshakes in the Act
/// phase and assert their collected results afterwards. The dispose-hook helper
/// returns its handshake outcome instead of asserting mid-operation, and the
/// race and finalization loops assert once the exercised loop has completed.
/// </remarks>
[SuppressMessage("Design", "CA1515:Consider making public types internal",
    Justification = "NUnit discovers public test fixtures; the test assembly is not a shipped API.")]
public sealed class ShmTests
{
    private static ShmOptions Options(int slots = 16, int slotSize = 64)
    {
        return new(slots, slotSize, ShmPeers.SameUid);
    }

    /// <summary>Verifies copy send and zero-copy receive.</summary>
    [Test]
    public void CopySendAndZeroCopyReceive()
    {
        // Arrange
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options());
        Capture capture = new();

        // Act
        int capacity = channel.Capacity;
        int slotSize = channel.SlotSize;
        bool hasGeneration = channel.Generation.Value != 0;
        ShmSendResult sent = channel.TrySend([1, 2, 3, 4]);
        ShmReceiveResult received = channel.TryReceive(
            capture,
            static (c, bytes) => c.Bytes = bytes.ToArray());

        // Assert
        Assert.AreEqual(16, capacity);
        Assert.AreEqual(64, slotSize);
        Assert.True(hasGeneration);
        Assert.True(sent.IsPublished);
        Assert.AreEqual(ShmReceiveStatus.Ok, received.Status);
        Assert.True(received.IsDelivered);
        Assert.AreEqual(new byte[] { 1, 2, 3, 4 }, capture.Bytes);
    }

    /// <summary>Verifies zero-copy send with empty and oversized messages.</summary>
    [Test]
    public void ZeroCopySendEmptyMessageAndTooLarge()
    {
        // Arrange
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options(slotSize: 8));

        // Act
        ShmSendResult sent = channel.TrySendWith(
            0,
            static (_, slot) =>
            {
                slot[0] = 0xAB;
                slot[1] = 0xCD;
                return ShmWriteDecision.Publish(2);
            });
        Capture capture = new();
        ShmReceiveResult received = channel.TryReceive(
            capture,
            static (c, bytes) => c.Bytes = bytes.ToArray());
        ShmSendResult empty = channel.TrySend([]);
        Capture emptyCapture = new();
        ShmReceiveResult emptyReceived = channel.TryReceive(
            emptyCapture,
            static (c, bytes) => c.Bytes = bytes.ToArray());
        ShmSendResult tooLarge = channel.TrySend(new byte[9]);

        // Assert
        Assert.True(sent.IsPublished);
        Assert.AreEqual(ShmReceiveStatus.Ok, received.Status);
        Assert.AreEqual(new byte[] { 0xAB, 0xCD }, capture.Bytes);
        Assert.True(empty.IsPublished);
        Assert.AreEqual(ShmReceiveStatus.Ok, emptyReceived.Status);
        Assert.That(emptyCapture.Bytes, Is.Empty);
        Assert.AreEqual(ShmSendDisposition.Failed, tooLarge.Disposition);
        Assert.AreEqual(ShmSendStatus.TooLarge, tooLarge.Status);
    }

    /// <summary>Verifies trust must be declared and names are strict.</summary>
    [Test]
    public void TrustMustBeDeclaredAndNamesAreStrict()
    {
        // Arrange
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        string maximal = new('m', 200);

        // Act
        ShmStatus undeclaredTrust = ConnectStatus(name, new ShmOptions(4, 8));
        ShmStatus emptyName = ConnectStatus("", Options());
        ShmStatus slashName = ConnectStatus("a/b", Options());
        ShmStatus dotName = ConnectStatus("..", Options());
        ShmStatus maximalName = ConnectStatus(maximal, Options());
        ShmStatus tooLongName = ConnectStatus(new string('x', 201), Options());
        ShmStatus surrogateName = ConnectStatus("\uD800", Options());
        ShmStatus invalidCapacity = ConnectStatus(name, new ShmOptions(3, 8, ShmPeers.SameUid));
        ShmStatus invalidSlot = ConnectStatus(name, new ShmOptions(4, 0, ShmPeers.SameUid));

        // Assert
        Assert.AreEqual(ShmStatus.TrustNotDeclared, undeclaredTrust);
        Assert.AreEqual(ShmStatus.InvalidName, emptyName);
        Assert.AreEqual(ShmStatus.InvalidName, slashName);
        Assert.AreEqual(ShmStatus.InvalidName, dotName);
        Assert.AreEqual(ShmStatus.Ok, maximalName);
        Assert.AreEqual(ShmStatus.InvalidName, tooLongName);
        Assert.AreEqual(ShmStatus.InvalidName, surrogateName);
        Assert.AreEqual(ShmStatus.InvalidConfig, invalidCapacity);
        Assert.AreEqual(ShmStatus.InvalidConfig, invalidSlot);
    }

    /// <summary>Verifies remove retires live holder and generation changes.</summary>
    [Test]
    public void RemoveRetiresLiveHolderAndGenerationChanges()
    {
        // Arrange
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options());

        // Act
        ShmGeneration generation = channel.Generation;
        ShmStatus removedStatus = ShmChannel.Remove(name);
        ShmSendResult removed = channel.TrySend([1]);
        channel.Dispose();
        using ShmChannel recreated = ShmChannel.Connect(name, Options());
        ShmGeneration recreatedGeneration = recreated.Generation;

        // Assert
        Assert.AreEqual(ShmStatus.Ok, removedStatus);
        Assert.AreEqual(ShmSendDisposition.Failed, removed.Disposition);
        Assert.AreEqual(ShmSendStatus.Removed, removed.Status);
        Assert.AreNotEqual(generation, recreatedGeneration);
    }

    /// <summary>Verifies remove-if-generation fences stale and matching removals.</summary>
    [Test]
    public void RemoveIfGenerationFencesStaleAndMatchingRemovals()
    {
        // Arrange
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);

        // Act
        ShmGeneration oldGeneration;
        ShmStatus matchingRemoval;
        ShmSendResult removed;
        using (ShmChannel first = ShmChannel.Connect(name, Options()))
        {
            oldGeneration = first.Generation;
            matchingRemoval = ShmChannel.RemoveIfGeneration(name, oldGeneration);
            removed = first.TrySend([1]);
        }

        using ShmChannel replacement = ShmChannel.Connect(name, Options());
        ShmGeneration newGeneration = replacement.Generation;
        ShmStatus staleRemoval = ShmChannel.RemoveIfGeneration(name, oldGeneration);
        bool sent = replacement.TrySend([2]).IsPublished;
        byte[] destination = new byte[replacement.SlotSize];
        ShmReceiveResult received = replacement.TryReceive(destination, out int length);
        ShmStatus newRemoval = ShmChannel.RemoveIfGeneration(name, newGeneration);
        ShmSendStatus sendAfterRemoval = replacement.TrySend([3]).Status;
        ShmStatus missingRemoval = ShmChannel.RemoveIfGeneration(
            TestEnvironment.NewChannelName(),
            newGeneration);

        // Assert
        Assert.AreEqual(ShmStatus.Ok, matchingRemoval);
        Assert.AreEqual(ShmSendDisposition.Failed, removed.Disposition);
        Assert.AreEqual(ShmSendStatus.Removed, removed.Status);
        Assert.AreNotEqual(oldGeneration, newGeneration);
        Assert.AreEqual(ShmStatus.Mismatch, staleRemoval);
        Assert.True(sent);
        Assert.True(received.IsDelivered);
        Assert.AreEqual(1, length);
        Assert.AreEqual(2, destination[0]);
        Assert.AreEqual(ShmStatus.Ok, newRemoval);
        Assert.AreEqual(ShmSendStatus.Removed, sendAfterRemoval);
        Assert.AreEqual(ShmStatus.NotFound, missingRemoval);
    }

    /// <summary>Verifies copy-out receive and sessions.</summary>
    [Test]
    public void CopyOutReceiveAndSessions()
    {
        // Arrange
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options());
        int callbackLength = 0;

        // Act
        bool sent = channel.TrySend([10, 20, 30]).IsPublished;
        byte[] destination = new byte[channel.SlotSize];
        ShmReceiveResult received = channel.TryReceive(destination, out int length);
        byte[] receivedBytes = destination[..length];

        using ReservationSession reservation = channel.CreateReservationSession();
        ShmSendStatus reserve = reservation.TryReserve();
        bool reserved = reservation.IsReserved;
        reservation.WithBuffer(
            7,
            static (value, slot) =>
            {
                slot[0] = (byte)value;
                slot[1] = 9;
            });
        ShmSendResult published = reservation.Publish(2);

        using ReceiveSession receiver = channel.CreateReceiveSession();
        ShmReceiveStatus receive = receiver.TryReceive();
        bool hasMessage = receiver.HasMessage;
        int payloadLength = receiver.PayloadLength;
        receiver.WithPayload(
            0,
            (_, bytes) => callbackLength = bytes.Length);
        ShmReceiveResult released = receiver.Release();

        // Assert
        Assert.True(sent);
        Assert.AreEqual(ShmReceiveStatus.Ok, received.Status);
        Assert.AreEqual(3, length);
        Assert.AreEqual(new byte[] { 10, 20, 30 }, receivedBytes);
        Assert.AreEqual(ShmSendStatus.Ok, reserve);
        Assert.True(reserved);
        Assert.True(published.IsPublished);
        Assert.AreEqual(ShmReceiveStatus.Ok, receive);
        Assert.True(hasMessage);
        Assert.AreEqual(2, payloadLength);
        Assert.AreEqual(2, callbackLength);
        Assert.True(released.IsDelivered);
        Assert.AreEqual(ShmCleanupOutcome.Succeeded, released.Cleanup);
    }

    /// <summary>Verifies session callback exception cleans and leaves session reusable.</summary>
    [Test]
    public void SessionCallbackExceptionCleansAndLeavesSessionReusable()
    {
        // Arrange
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options());
        using ReservationSession reservation = channel.CreateReservationSession();

        // Act
        ShmSendStatus firstReserve = reservation.TryReserve();
        Exception? writerFailure = TestEnvironment.CaptureException(
            () => reservation.WithBuffer(0, static (_, _) =>
                throw new InvalidOperationException("writer failed")));
        bool reservedAfterFailure = reservation.IsReserved;
        ShmSendStatus secondReserve = reservation.TryReserve();
        bool canceled = reservation.Cancel().IsCanceled;
        bool sent = channel.TrySend([1, 2]).IsPublished;

        using ReceiveSession receiver = channel.CreateReceiveSession();
        ShmReceiveStatus receive = receiver.TryReceive();
        Exception? readerFailure = TestEnvironment.CaptureException(
            () => receiver.WithPayload(0, static (_, _) =>
                throw new InvalidOperationException("reader failed")));
        bool receiverHasMessage = receiver.HasMessage;
        ShmReceiveStatus emptyReceive = receiver.TryReceive();

        // Assert
        Assert.AreEqual(ShmSendStatus.Ok, firstReserve);
        Assert.That(writerFailure, Is.TypeOf<InvalidOperationException>());
        Assert.False(reservedAfterFailure);
        Assert.AreEqual(ShmSendStatus.Ok, secondReserve);
        Assert.True(canceled);
        Assert.True(sent);
        Assert.AreEqual(ShmReceiveStatus.Ok, receive);
        Assert.That(readerFailure, Is.TypeOf<InvalidOperationException>());
        Assert.False(receiverHasMessage);
        Assert.AreEqual(ShmReceiveStatus.Empty, emptyReceive);
    }

    /// <summary>Verifies session dispose during blocked callback is deferred.</summary>
    [Test]
    public async Task SessionDisposeDuringBlockedCallbackIsDeferred()
    {
        // Arrange
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options());
        using ManualResetEventSlim entered = new();
        using ManualResetEventSlim release = new();

        // Act
        bool sent = channel.TrySend([1]).IsPublished;
        using ReceiveSession receiver = channel.CreateReceiveSession();
        ShmReceiveStatus receive = receiver.TryReceive();
        Task task = Task.Run(() =>
        {
            receiver.WithPayload(
                0,
                (_, _) =>
                {
                    entered.Set();
                    release.Wait();
                });
        });
        bool callbackEntered = await Task.Run(
            () => entered.Wait(TimeSpan.FromSeconds(5))).ConfigureAwait(false);
        receiver.Dispose();
        release.Set();
        await task.WaitAsync(TimeSpan.FromSeconds(5)).ConfigureAwait(false);
        bool hasMessage = receiver.HasMessage;
        Exception? disposedReceive = TestEnvironment.CaptureException(() => receiver.TryReceive());

        // Assert
        Assert.True(sent);
        Assert.AreEqual(ShmReceiveStatus.Ok, receive);
        Assert.True(callbackEntered);
        Assert.False(hasMessage);
        Assert.That(disposedReceive, Is.TypeOf<ObjectDisposedException>());
    }

    /// <summary>Verifies abandoned reservation does not prevent channel disposal or reuse.</summary>
    [Test]
    public void AbandonedReservationDoesNotPreventChannelDisposalOrReuse()
    {
        // Arrange
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name, "cs-abandoned");
        using ShmChannel channel = ShmChannel.Connect(name, new ShmOptions(4, 8, ShmPeers.SameUid));
        using ReservationSession session = channel.CreateReservationSession();

        // Act
        ShmSendStatus reserve = session.TryReserve();
        bool reserved = session.IsReserved;

        // A held token leases the handle only for an operation, so the
        // mapping is allowed to close while the token is still outstanding.
        channel.Dispose();
        GC.KeepAlive(session);
        Exception? bufferFailure = TestEnvironment.CaptureException(
            () => session.WithBuffer(0, static (_, _) => { }));
        session.Dispose();

        using ShmChannel reopened = ShmChannel.Connect(
                   name,
                   new ShmOptions(4, 8, ShmPeers.SameUid));
        bool reopenedSent = reopened.TrySend([1]).IsPublished;
        ShmStatus removed = ShmChannel.Remove(name);

        // Assert
        Assert.AreEqual(ShmSendStatus.Ok, reserve);
        Assert.True(reserved);
        Assert.That(bufferFailure, Is.TypeOf<ObjectDisposedException>());
        Assert.True(reopenedSent);
        Assert.AreEqual(ShmStatus.Ok, removed);
    }

    /// <summary>Verifies held session cannot touch native memory after channel disposal.</summary>
    [Test]
    public void HeldSessionCannotTouchNativeMemoryAfterChannelDisposal()
    {
        // Arrange
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name, "cs-held-close");
        ShmChannel channel = ShmChannel.Connect(name, new ShmOptions(8, 8, ShmPeers.SameUid));
        using ReservationSession bufferSession = channel.CreateReservationSession();
        using ReservationSession publishSession = channel.CreateReservationSession();
        using ReservationSession cancelSession = channel.CreateReservationSession();
        using ReceiveSession payloadReceiver = channel.CreateReceiveSession();
        using ReceiveSession releaseReceiver = channel.CreateReceiveSession();

        // Act
        ShmSendStatus bufferReserve = bufferSession.TryReserve();
        ShmSendStatus publishReserve = publishSession.TryReserve();
        ShmSendStatus cancelReserve = cancelSession.TryReserve();
        bool firstSent = channel.TrySend([1, 2]).IsPublished;
        bool secondSent = channel.TrySend([3, 4]).IsPublished;
        ShmReceiveStatus payloadReceive = payloadReceiver.TryReceive();
        ShmReceiveStatus releaseReceive = releaseReceiver.TryReceive();
        int payloadLength = payloadReceiver.PayloadLength;
        int releaseLength = releaseReceiver.PayloadLength;

        channel.Dispose();

        // Every operation that would dereference a held slot must fail at
        // the SafeHandle lease before touching the closed mapping.
        Exception? bufferFailure = TestEnvironment.CaptureException(
            () => bufferSession.WithBuffer(0, static (_, slot) => slot[0] = 1));
        Exception? publishFailure = TestEnvironment.CaptureException(() => publishSession.Publish(1));
        Exception? cancelFailure = TestEnvironment.CaptureException(() => cancelSession.Cancel());
        Exception? payloadFailure = TestEnvironment.CaptureException(
            () => payloadReceiver.WithPayload(0, static (_, _) => { }));
        Exception? releaseFailure = TestEnvironment.CaptureException(() => releaseReceiver.Release());

        GC.Collect();
        GC.WaitForPendingFinalizers();
        bufferSession.Dispose();
        publishSession.Dispose();
        cancelSession.Dispose();
        payloadReceiver.Dispose();
        releaseReceiver.Dispose();
        bool bufferReserved = bufferSession.IsReserved;
        bool publishReserved = publishSession.IsReserved;
        bool cancelReserved = cancelSession.IsReserved;
        bool payloadHasMessage = payloadReceiver.HasMessage;
        bool releaseHasMessage = releaseReceiver.HasMessage;

        // Assert
        Assert.AreEqual(ShmSendStatus.Ok, bufferReserve);
        Assert.AreEqual(ShmSendStatus.Ok, publishReserve);
        Assert.AreEqual(ShmSendStatus.Ok, cancelReserve);
        Assert.True(firstSent);
        Assert.True(secondSent);
        Assert.AreEqual(ShmReceiveStatus.Ok, payloadReceive);
        Assert.AreEqual(ShmReceiveStatus.Ok, releaseReceive);
        Assert.AreEqual(2, payloadLength);
        Assert.AreEqual(2, releaseLength);
        Assert.That(bufferFailure, Is.TypeOf<ObjectDisposedException>());
        Assert.That(publishFailure, Is.TypeOf<ObjectDisposedException>());
        Assert.That(cancelFailure, Is.TypeOf<ObjectDisposedException>());
        Assert.That(payloadFailure, Is.TypeOf<ObjectDisposedException>());
        Assert.That(releaseFailure, Is.TypeOf<ObjectDisposedException>());
        Assert.False(bufferReserved);
        Assert.False(publishReserved);
        Assert.False(cancelReserved);
        Assert.False(payloadHasMessage);
        Assert.False(releaseHasMessage);
    }

    /// <summary>Verifies held session survives forced GC.</summary>
    [Test]
    public void HeldSessionSurvivesForcedGc()
    {
        // Arrange
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name, "cs-gc");
        using ShmChannel channel = ShmChannel.Connect(name, new ShmOptions(4, 8, ShmPeers.SameUid));
        using ReservationSession session = channel.CreateReservationSession();

        // Act
        ShmSendStatus reserve = session.TryReserve();
        for (int i = 0; i < 3; i++)
        {
            GC.Collect();
            GC.WaitForPendingFinalizers();
        }
        bool reserved = session.IsReserved;
        bool canceled = session.Cancel().IsCanceled;

        // Assert
        Assert.AreEqual(ShmSendStatus.Ok, reserve);
        Assert.True(reserved);
        Assert.True(canceled);
    }

    /// <summary>Verifies dispose while reservation is acquiring ends disposed.</summary>
    [Test]
    [SuppressMessage("Design", "CA1031:Do not catch general exception types",
        Justification = "Background test worker captures the exception so the test can assert the exact failure mode.")]
    public void DisposeWhileReservationIsAcquiringEndsDisposed()
    {
        // Arrange
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name, "cs-reserving");
        using ShmChannel channel = ShmChannel.Connect(name, new ShmOptions(4, 8, ShmPeers.SameUid));
        using ReservationSession session = channel.CreateReservationSession();
        using ManualResetEventSlim entered = new();
        using ManualResetEventSlim release = new();
        SessionWord.TestStateChanged = word =>
        {
            if (SessionWord.State(word) == SessionWord.Reserving)
            {
                entered.Set();
                release.Wait();
            }
        };
        try
        {
            Exception? failure = null;
            Thread thread = new(() =>
            {
                try
                {
                    _ = session.TryReserve();
                }
                catch (Exception error)
                {
                    failure = error;
                }
            })
            {
                IsBackground = true
            };

            // Act
            thread.Start();
            bool handshake = entered.Wait(TimeSpan.FromSeconds(20));
            session.Dispose();
            release.Set();
            bool joined = thread.Join(TimeSpan.FromSeconds(20));
            bool reserved = session.IsReserved;

            // Assert
            Assert.True(handshake);
            Assert.True(joined);
            Assert.That(failure, Is.TypeOf<ObjectDisposedException>());
            Assert.False(reserved);
        }
        finally
        {
            SessionWord.TestStateChanged = null;
        }
    }

    /// <summary>Verifies dispose while receive is acquiring ends disposed.</summary>
    [Test]
    [SuppressMessage("Design", "CA1031:Do not catch general exception types",
        Justification = "Background test worker captures the exception so the test can assert the exact failure mode.")]
    public void DisposeWhileReceiveIsAcquiringEndsDisposed()
    {
        // Arrange
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name, "cs-receiving");
        using ShmChannel channel = ShmChannel.Connect(name, new ShmOptions(4, 8, ShmPeers.SameUid));
        using ReceiveSession session = channel.CreateReceiveSession();
        using ManualResetEventSlim entered = new();
        using ManualResetEventSlim release = new();
        SessionWord.TestStateChanged = word =>
        {
            if (SessionWord.State(word) == SessionWord.Receiving)
            {
                entered.Set();
                release.Wait();
            }
        };
        try
        {
            // Act
            bool sent = channel.TrySend([1]).IsPublished;
            Exception? failure = null;
            Thread thread = new(() =>
            {
                try
                {
                    _ = session.TryReceive();
                }
                catch (Exception error)
                {
                    failure = error;
                }
            })
            {
                IsBackground = true
            };
            thread.Start();
            bool handshake = entered.Wait(TimeSpan.FromSeconds(20));
            session.Dispose();
            release.Set();
            bool joined = thread.Join(TimeSpan.FromSeconds(20));
            bool hasMessage = session.HasMessage;

            // Assert
            Assert.True(sent);
            Assert.True(handshake);
            Assert.True(joined);
            Assert.That(failure, Is.TypeOf<ObjectDisposedException>());
            Assert.False(hasMessage);
        }
        finally
        {
            SessionWord.TestStateChanged = null;
        }
    }

    /// <summary>Verifies dispose after reservation token is acquired cleans up.</summary>
    [Test]
    public void DisposeAfterReservationTokenIsAcquiredCleansUp()
    {
        // Arrange
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name, "cs-reserved");
        using ShmChannel channel = ShmChannel.Connect(name, new ShmOptions(4, 8, ShmPeers.SameUid));
        using ReservationSession session = channel.CreateReservationSession();

        // Act
        bool firstSent = channel.TrySend([10]).IsPublished;
        bool secondSent = channel.TrySend([11]).IsPublished;
        DisposeHookResult run = RunWithDisposeHook(
            "reservation-acquired",
            () => session.TryReserve(),
            session.Dispose);
        bool reserved = session.IsReserved;

        ReservationSession[] reservations = new ReservationSession[4];
        int available = 0;
        try
        {
            for (int i = 0; i < reservations.Length; i++)
            {
                reservations[i] = channel.CreateReservationSession();
                if (reservations[i].TryReserve() == ShmSendStatus.Ok)
                {
                    available++;
                }
            }
        }
        finally
        {
            foreach (ReservationSession reservation in reservations)
            {
                reservation?.Dispose();
            }
        }
        byte[] destination = new byte[channel.SlotSize];
        bool firstReceive = channel.TryReceive(destination, out _).IsDelivered;
        bool secondReceive = channel.TryReceive(destination, out _).IsDelivered;

        // Assert
        Assert.True(firstSent);
        Assert.True(secondSent);
        Assert.True(run.Entered);
        Assert.True(run.Joined);
        Assert.That(run.Failure, Is.TypeOf<ObjectDisposedException>());
        Assert.False(reserved);
        Assert.AreEqual(2, available);
        Assert.True(firstReceive);
        Assert.True(secondReceive);
    }

    /// <summary>Verifies dispose before reservation held publication cancels once.</summary>
    [Test]
    public void DisposeBeforeReservationHeldPublicationCancelsOnce()
    {
        // Arrange
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name, "cs-before-held");
        using ShmChannel channel = ShmChannel.Connect(name, new ShmOptions(4, 8, ShmPeers.SameUid));
        using ReservationSession session = channel.CreateReservationSession();

        // Act
        bool firstSent = channel.TrySend([10]).IsPublished;
        bool secondSent = channel.TrySend([11]).IsPublished;
        DisposeHookResult run = RunWithDisposeHook(
            "before-reservation-held",
            () => session.TryReserve(),
            session.Dispose);

        ReservationSession[] reservations = new ReservationSession[4];
        int available = 0;
        try
        {
            for (int i = 0; i < reservations.Length; i++)
            {
                reservations[i] = channel.CreateReservationSession();
                if (reservations[i].TryReserve() == ShmSendStatus.Ok)
                {
                    available++;
                }
            }
        }
        finally
        {
            foreach (ReservationSession reservation in reservations)
            {
                reservation?.Dispose();
            }
        }
        byte[] destination = new byte[channel.SlotSize];
        bool firstReceive = channel.TryReceive(destination, out _).IsDelivered;
        bool secondReceive = channel.TryReceive(destination, out _).IsDelivered;

        // Assert
        Assert.True(firstSent);
        Assert.True(secondSent);
        Assert.True(run.Entered);
        Assert.True(run.Joined);
        Assert.That(run.Failure, Is.TypeOf<ObjectDisposedException>());
        Assert.AreEqual(2, available);
        Assert.True(firstReceive);
        Assert.True(secondReceive);
    }

    /// <summary>Verifies dispose before receive held publication releases once.</summary>
    [Test]
    public void DisposeBeforeReceiveHeldPublicationReleasesOnce()
    {
        // Arrange
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name, "cs-before-receive-held");
        using ShmChannel channel = ShmChannel.Connect(name, new ShmOptions(4, 8, ShmPeers.SameUid));
        using ReceiveSession session = channel.CreateReceiveSession();

        // Act
        bool firstSent = channel.TrySend([1]).IsPublished;
        bool secondSent = channel.TrySend([6]).IsPublished;
        DisposeHookResult run = RunWithDisposeHook(
            "before-receive-held",
            () => session.TryReceive(),
            session.Dispose);
        int sent = 0;
        while (channel.TrySend([2]).IsPublished)
        {
            sent++;
        }
        byte[] destination = new byte[channel.SlotSize];
        ShmReceiveResult received = channel.TryReceive(destination, out int length);

        // Assert
        Assert.True(firstSent);
        Assert.True(secondSent);
        Assert.True(run.Entered);
        Assert.True(run.Joined);
        Assert.That(run.Failure, Is.TypeOf<ObjectDisposedException>());
        Assert.AreEqual(3, sent);
        Assert.True(received.IsDelivered);
        Assert.AreEqual(1, length);
        Assert.AreEqual(6, destination[0]);
    }

    /// <summary>Verifies channel dispose before reservation held recycles under the acquisition lease.</summary>
    [Test]
    [SuppressMessage("Design", "CA1031:Do not catch general exception types",
        Justification = "Background test worker captures the exception so the test can assert the exact failure mode.")]
    public void ChannelDisposeBeforeReservationHeldRecyclesUnderTheAcquisitionLease()
    {
        // Arrange
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name, "cs-channel-before-held");
        using ShmChannel owner = ShmChannel.Connect(name, new ShmOptions(2, 8, ShmPeers.SameUid));
        using ShmChannel survivor = ShmChannel.Connect(name, new ShmOptions(2, 8, ShmPeers.SameUid));
        using ReservationSession session = owner.CreateReservationSession();
        using ManualResetEventSlim entered = new();
        using ManualResetEventSlim release = new();
        int hookTimedOut = 0;
        SessionTestHooks.Hit = phase =>
        {
            if (phase == "before-reservation-held")
            {
                entered.Set();
                if (!release.Wait(TimeSpan.FromSeconds(30)))
                {
                    Volatile.Write(ref hookTimedOut, 1);
                }
            }
        };
        Exception? failure = null;
        Thread worker = new(() =>
        {
            try
            {
                _ = session.TryReserve();
            }
            catch (Exception error)
            {
                failure = error;
            }
        });
        try
        {
            // Act
            worker.Start();
            bool handshake = entered.Wait(TimeSpan.FromSeconds(5));
            session.Dispose();
            owner.Dispose();
            release.Set();
            bool joined = worker.Join(TimeSpan.FromSeconds(5));
            int timedOut = Volatile.Read(ref hookTimedOut);

            using ReservationSession first = survivor.CreateReservationSession();
            using ReservationSession second = survivor.CreateReservationSession();
            ShmSendStatus firstReserve = first.TryReserve();
            ShmSendStatus secondReserve = second.TryReserve();

            // Assert
            Assert.True(handshake);
            Assert.True(joined);
            Assert.That(failure, Is.TypeOf<ObjectDisposedException>());
            Assert.AreEqual(0, timedOut);
            Assert.AreEqual(ShmSendStatus.Ok, firstReserve);
            Assert.AreEqual(ShmSendStatus.Ok, secondReserve);
        }
        finally
        {
            release.Set();
            SessionTestHooks.Hit = null;
            _ = worker.Join(TimeSpan.FromSeconds(5));
        }
    }

    /// <summary>Verifies channel dispose before receive held recycles under the acquisition lease.</summary>
    [Test]
    [SuppressMessage("Design", "CA1031:Do not catch general exception types",
        Justification = "Background test worker captures the exception so the test can assert the exact failure mode.")]
    public void ChannelDisposeBeforeReceiveHeldRecyclesUnderTheAcquisitionLease()
    {
        // Arrange
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name, "cs-channel-before-receive-held");
        using ShmChannel owner = ShmChannel.Connect(name, new ShmOptions(2, 8, ShmPeers.SameUid));
        using ShmChannel survivor = ShmChannel.Connect(name, new ShmOptions(2, 8, ShmPeers.SameUid));
        using ReceiveSession session = owner.CreateReceiveSession();
        using ManualResetEventSlim entered = new();
        using ManualResetEventSlim release = new();
        Thread? worker = null;
        int hookTimedOut = 0;
        Exception? failure = null;
        SessionTestHooks.Hit = phase =>
        {
            if (phase == "before-receive-held")
            {
                entered.Set();
                if (!release.Wait(TimeSpan.FromSeconds(30)))
                {
                    Volatile.Write(ref hookTimedOut, 1);
                }
            }
        };
        try
        {
            // Act
            bool sent = owner.TrySend([1]).IsPublished;
            worker = new Thread(() =>
            {
                try
                {
                    _ = session.TryReceive();
                }
                catch (Exception error)
                {
                    failure = error;
                }
            });
            worker.Start();
            bool handshake = entered.Wait(TimeSpan.FromSeconds(5));
            session.Dispose();
            owner.Dispose();
            release.Set();
            bool joined = worker.Join(TimeSpan.FromSeconds(5));
            int timedOut = Volatile.Read(ref hookTimedOut);
            bool firstSent = survivor.TrySend([3]).IsPublished;
            bool secondSent = survivor.TrySend([4]).IsPublished;

            // Assert
            Assert.True(sent);
            Assert.True(handshake);
            Assert.True(joined);
            Assert.That(failure, Is.TypeOf<ObjectDisposedException>());
            Assert.AreEqual(0, timedOut);
            Assert.True(firstSent);
            Assert.True(secondSent);
        }
        finally
        {
            release.Set();
            SessionTestHooks.Hit = null;
            _ = worker?.Join(TimeSpan.FromSeconds(5));
        }
    }

    /// <summary>Verifies dispose after receive token is acquired returns the message.</summary>
    [Test]
    public void DisposeAfterReceiveTokenIsAcquiredReturnsTheMessage()
    {
        // Arrange
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name, "cs-received");
        using ShmChannel channel = ShmChannel.Connect(name, new ShmOptions(4, 8, ShmPeers.SameUid));
        using ReceiveSession session = channel.CreateReceiveSession();

        // Act
        bool firstSent = channel.TrySend([7]).IsPublished;
        bool secondSent = channel.TrySend([6]).IsPublished;
        DisposeHookResult run = RunWithDisposeHook(
            "receive-acquired",
            () => session.TryReceive(),
            session.Dispose);
        bool hasMessage = session.HasMessage;
        byte[] destination = new byte[channel.SlotSize];
        int sent = 0;
        while (channel.TrySend([8]).IsPublished)
        {
            sent++;
        }
        ShmReceiveResult received = channel.TryReceive(destination, out int length);

        // Assert
        Assert.True(firstSent);
        Assert.True(secondSent);
        Assert.True(run.Entered);
        Assert.True(run.Joined);
        Assert.That(run.Failure, Is.TypeOf<ObjectDisposedException>());
        Assert.False(hasMessage);
        Assert.AreEqual(3, sent);
        Assert.True(received.IsDelivered);
        Assert.AreEqual(1, length);
        Assert.AreEqual(6, destination[0]);
    }

    /// <summary>Verifies dispose during publish completion keeps published message.</summary>
    [Test]
    public void DisposeDuringPublishCompletionKeepsPublishedMessage()
    {
        // Arrange
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name, "cs-publishing");
        using ShmChannel channel = ShmChannel.Connect(name, new ShmOptions(4, 8, ShmPeers.SameUid));
        using ReservationSession session = channel.CreateReservationSession();

        // Act
        ShmSendStatus reserve = session.TryReserve();
        session.WithBuffer(0, static (_, slot) => slot[0] = 9);
        ShmSendResult result = default;
        DisposeHookResult run = RunWithDisposeHook(
            "publish-complete",
            () => result = session.Publish(1),
            session.Dispose);
        bool reserved = session.IsReserved;
        byte[] destination = new byte[channel.SlotSize];
        ShmReceiveResult received = channel.TryReceive(destination, out int length);

        // Assert
        Assert.AreEqual(ShmSendStatus.Ok, reserve);
        Assert.True(run.Entered);
        Assert.True(run.Joined);
        Assert.Null(run.Failure);
        Assert.True(result.IsPublished);
        Assert.False(reserved);
        Assert.True(received.IsDelivered);
        Assert.AreEqual(1, length);
        Assert.AreEqual(9, destination[0]);
    }

    /// <summary>Verifies dispose during cancel completion keeps cancellation result.</summary>
    [Test]
    public void DisposeDuringCancelCompletionKeepsCancellationResult()
    {
        // Arrange
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name, "cs-cancelling");
        using ShmChannel channel = ShmChannel.Connect(name, new ShmOptions(4, 8, ShmPeers.SameUid));
        using ReservationSession session = channel.CreateReservationSession();

        // Act
        ShmSendStatus reserve = session.TryReserve();
        ShmSendResult result = default;
        DisposeHookResult run = RunWithDisposeHook(
            "cancel-complete",
            () => result = session.Cancel(),
            session.Dispose);
        bool reserved = session.IsReserved;
        bool sent = channel.TrySend([5]).IsPublished;
        byte[] destination = new byte[channel.SlotSize];
        ShmReceiveResult received = channel.TryReceive(destination, out int length);

        // Assert
        Assert.AreEqual(ShmSendStatus.Ok, reserve);
        Assert.True(run.Entered);
        Assert.True(run.Joined);
        Assert.Null(run.Failure);
        Assert.True(result.IsCanceled);
        Assert.False(reserved);
        Assert.True(sent);
        Assert.True(received.IsDelivered);
        Assert.AreEqual(1, length);
        Assert.AreEqual(5, destination[0]);
    }

    /// <summary>Verifies dispose during release completion keeps delivery result.</summary>
    [Test]
    public void DisposeDuringReleaseCompletionKeepsDeliveryResult()
    {
        // Arrange
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name, "cs-releasing");
        using ShmChannel channel = ShmChannel.Connect(name, new ShmOptions(4, 8, ShmPeers.SameUid));
        using ReceiveSession session = channel.CreateReceiveSession();

        // Act
        bool sent = channel.TrySend([3]).IsPublished;
        ShmReceiveStatus receive = session.TryReceive();
        ShmReceiveResult result = default;
        DisposeHookResult run = RunWithDisposeHook(
            "release-complete",
            () => result = session.Release(),
            session.Dispose);
        bool hasMessage = session.HasMessage;
        bool sentAfterRelease = channel.TrySend([4]).IsPublished;

        // Assert
        Assert.True(sent);
        Assert.AreEqual(ShmReceiveStatus.Ok, receive);
        Assert.True(run.Entered);
        Assert.True(run.Joined);
        Assert.Null(run.Failure);
        Assert.True(result.IsDelivered);
        Assert.False(hasMessage);
        Assert.True(sentAfterRelease);
    }

    /// <summary>Verifies dispose during callback exception cleanup preserves exception.</summary>
    [Test]
    public void DisposeDuringCallbackExceptionCleanupPreservesException()
    {
        // Arrange
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name, "cs-callback-exception");
        using ShmChannel channel = ShmChannel.Connect(name, new ShmOptions(4, 8, ShmPeers.SameUid));
        using ReservationSession session = channel.CreateReservationSession();

        // Act
        ShmSendStatus reserve = session.TryReserve();
        DisposeHookResult run = RunWithDisposeHook(
            "reservation-callback-exception",
            () => session.WithBuffer(0, static (_, _) =>
                throw new InvalidOperationException("writer failed")),
            session.Dispose);
        bool reserved = session.IsReserved;
        using ReservationSession next = channel.CreateReservationSession();
        ShmSendStatus nextReserve = next.TryReserve();
        bool canceled = next.Cancel().IsCanceled;

        // Assert
        Assert.AreEqual(ShmSendStatus.Ok, reserve);
        Assert.True(run.Entered);
        Assert.True(run.Joined);
        Assert.That(run.Failure, Is.TypeOf<InvalidOperationException>());
        Assert.AreEqual("writer failed", run.Failure!.Message);
        Assert.False(reserved);
        Assert.AreEqual(ShmSendStatus.Ok, nextReserve);
        Assert.True(canceled);
    }

    /// <summary>Verifies abandoned sessions and channels finalize without use-after-free.</summary>
    [Test]
    public void AbandonedSessionAndChannelFinalizeWithoutUseAfterFree()
    {
        // Arrange and Act
        for (int round = 0; round < 3; round++)
        {
            string name = TestEnvironment.NewChannelName("cs-finalize");
            try
            {
                using ShmChannel survivor = ShmChannel.Connect(
                    name,
                    new ShmOptions(4, 8, ShmPeers.SameUid));
                WeakReference session = AbandonSessionAndChannel(name);
                for (int i = 0; i < 3; i++)
                {
                    GC.Collect();
                    GC.WaitForPendingFinalizers();
                }
                bool alive = session.IsAlive;

                // The abandoned token may leak its slot, but the surviving
                // channel must keep working and never resolve stale memory
                // from the collected channel.
                bool sent = survivor.TrySend([42]).IsPublished;
                byte[] destination = new byte[survivor.SlotSize];
                ShmReceiveResult received = survivor.TryReceive(destination, out int length);

                // Assert
                Assert.False(alive);
                Assert.True(sent);
                Assert.True(received.IsDelivered);
                Assert.AreEqual(1, length);
                Assert.AreEqual(42, destination[0]);
            }
            finally
            {
                _ = ShmChannel.Remove(name);
            }
        }
    }

    /// <summary>Verifies queue dispose races entrants safely.</summary>
    [Test]
    public void QueueDisposeRacesEntrantsSafely()
    {
        // Arrange
        using MpmcQueue queue = new(64);
        using ManualResetEventSlim start = new();
        Thread[] threads = [.. Enumerable.Range(0, 16).Select(unused => new Thread(() =>
        {
            start.Wait();
            while (true)
            {
                try
                {
                    _ = queue.TryPush(1);
                    _ = queue.TryPop(out _);
                }
                catch (ObjectDisposedException)
                {
                    return;
                }
            }
        }))];
        foreach (Thread thread in threads)
        {
            thread.IsBackground = true;
            thread.Start();
        }

        // Act
        start.Set();
        Thread.Sleep(20);
        queue.Dispose();
        List<bool> joins = [.. threads.Select(thread => thread.Join(TimeSpan.FromSeconds(20)))];
        Exception? disposedPush = TestEnvironment.CaptureException(() => queue.TryPush(1));

        // Assert
        foreach (bool joined in joins)
        {
            Assert.True(joined);
        }
        Assert.That(disposedPush, Is.TypeOf<ObjectDisposedException>());
    }

    /// <summary>Verifies channel dispose races entrants safely.</summary>
    [Test]
    public void ChannelDisposeRacesEntrantsSafely()
    {
        // Arrange
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name, "cs-dispose-race");
        ShmChannel channel = ShmChannel.Connect(name, Options());
        using ManualResetEventSlim start = new();
        byte[] payload = [1];
        byte[] destination = new byte[channel.SlotSize];
        Thread[] threads = [.. Enumerable.Range(0, 8).Select(unused => new Thread(() =>
        {
            start.Wait();
            while (true)
            {
                try
                {
                    _ = channel.TrySend(payload);
                    _ = channel.TryReceive(destination, out _);
                }
                catch (ObjectDisposedException)
                {
                    return;
                }
            }
        }))];
        foreach (Thread thread in threads)
        {
            thread.IsBackground = true;
            thread.Start();
        }

        // Act
        start.Set();
        Thread.Sleep(20);
        channel.Dispose();
        List<bool> joins = [.. threads.Select(thread => thread.Join(TimeSpan.FromSeconds(20)))];
        Exception? sendFailure = TestEnvironment.CaptureException(() => channel.TrySend(payload));
        Exception? receiveFailure = TestEnvironment.CaptureException(
            () => channel.TryReceive(destination, out _));

        // Assert
        ObjectDisposedException? disposed = sendFailure as ObjectDisposedException;
        foreach (bool joined in joins)
        {
            Assert.True(joined);
        }
        Assert.That(disposed, Is.Not.Null);
        Assert.AreEqual("ShmChannel", disposed?.ObjectName);
        Assert.That(receiveFailure, Is.TypeOf<ObjectDisposedException>());
    }

    /// <summary>Verifies a session rejects use after channel disposal.</summary>
    [Test]
    public void SessionRejectsUseAfterChannelDisposal()
    {
        // Arrange
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        ShmChannel channel = ShmChannel.Connect(name, Options());
        using ReservationSession reservation = channel.CreateReservationSession();
        channel.Dispose();

        // Act
        Exception? reserveFailure = TestEnvironment.CaptureException(() => reservation.TryReserve());
        using ReceiveSession receiver = channel.CreateReceiveSession();
        Exception? receiveFailure = TestEnvironment.CaptureException(() => receiver.TryReceive());

        // Assert
        Assert.That(reserveFailure, Is.TypeOf<ObjectDisposedException>());
        Assert.That(receiveFailure, Is.TypeOf<ObjectDisposedException>());
    }

    /// <summary>Verifies disposed sessions report their public type name.</summary>
    [Test]
    public void DisposedSessionsReportTheirPublicTypeName()
    {
        // Arrange
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options());
        using ReservationSession reservation = channel.CreateReservationSession();
        using ReceiveSession receiver = channel.CreateReceiveSession();

        // Act
        reservation.Dispose();
        receiver.Dispose();
        Exception? reserveFailure = TestEnvironment.CaptureException(() => reservation.TryReserve());
        Exception? receiveFailure = TestEnvironment.CaptureException(() => receiver.TryReceive());

        // Assert
        ObjectDisposedException? reserveDisposed = reserveFailure as ObjectDisposedException;
        ObjectDisposedException? receiveDisposed = receiveFailure as ObjectDisposedException;
        Assert.That(reserveDisposed, Is.Not.Null);
        Assert.AreEqual("ReservationSession", reserveDisposed?.ObjectName);
        Assert.That(receiveDisposed, Is.Not.Null);
        Assert.AreEqual("ReceiveSession", receiveDisposed?.ObjectName);
    }

    /// <summary>Verifies a zero-copy writer can cancel or reject a length.</summary>
    [Test]
    public void ZeroCopyWriterCanCancelOrRejectLength()
    {
        // Arrange
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options(slotSize: 8));

        // Act
        ShmSendResult canceled = channel.TrySendWith(
            0,
            static (_, _) => ShmWriteDecision.Cancel);
        bool canceledReceived = channel.TryReceive(new byte[8], out _).IsDelivered;
        ShmSendResult tooLarge = channel.TrySendWith(
            0,
            static (_, _) => ShmWriteDecision.Publish(9));
        bool oversizedReceived = channel.TryReceive(new byte[8], out _).IsDelivered;

        // Assert
        Assert.AreEqual(ShmSendDisposition.Canceled, canceled.Disposition);
        Assert.False(canceledReceived);
        Assert.AreEqual(ShmSendDisposition.Failed, tooLarge.Disposition);
        Assert.AreEqual(ShmSendStatus.TooLarge, tooLarge.Status);
        Assert.False(oversizedReceived);
    }

    /// <summary>Verifies copy paths also avoid allocations.</summary>
    [Test]
    public void CopyPathsAlsoAvoidAllocations()
    {
#if DEBUG
        Assert.Ignore("allocation assertions require an optimized build");
#else
        // Arrange
        string name = TestEnvironment.NewChannelName();
        try
        {
            using ShmChannel channel = ShmChannel.Connect(name, Options(slotSize: 32));
            byte[] destination = new byte[channel.SlotSize];
            byte[] one = [1];
            for (int i = 0; i < 50; i++)
            {
                _ = channel.TrySend(one);
                _ = channel.TryReceive(destination, out _);
            }

            // Act
            bool ok = true;
            long before = GC.GetAllocatedBytesForCurrentThread();
            for (int i = 0; i < 1000; i++)
            {
                ok &= channel.TrySend(one).IsPublished;
                ok &= channel.TryReceive(destination, out _).IsDelivered;
            }
            long after = GC.GetAllocatedBytesForCurrentThread();

            // Assert
            Assert.True(ok);
            Assert.AreEqual(0, after - before);
        }
        finally
        {
            _ = ShmChannel.Remove(name);
        }
#endif
    }

    /// <summary>Verifies status text covers every native status.</summary>
    [Test]
    public void StatusTextCoversEveryNativeStatus()
    {
        // Act
        List<string> texts = [];
        foreach (ShmStatus status in Enum.GetValues<ShmStatus>())
        {
            texts.Add(ShmNative.StatusText(status));
        }

        // Assert
        foreach (string text in texts)
        {
            Assert.False(string.IsNullOrWhiteSpace(text));
        }
    }

    /// <summary>Verifies copy-out requires a slot-sized destination.</summary>
    [Test]
    public void CopyOutRequiresSlotSizedDestination()
    {
        // Arrange
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options());

        // Act
        Exception? shortDestination = TestEnvironment.CaptureException(
            () => channel.TryReceive(new byte[1], out _));
        ShmStatus missingRemoval = ShmChannel.Remove(TestEnvironment.NewChannelName());
        ShmStatus missingRecovery = ShmChannel.Recover(TestEnvironment.NewChannelName());

        // Assert
        Assert.That(shortDestination, Is.TypeOf<ArgumentException>());
        Assert.AreEqual(ShmStatus.NotFound, missingRemoval);
        Assert.AreEqual(ShmStatus.NotFound, missingRecovery);
    }

    /// <summary>Verifies callback can dispose channel.</summary>
    [Test]
    public void CallbackCanDisposeChannel()
    {
        // Arrange
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        ShmChannel channel = ShmChannel.Connect(name, Options());
        Exception? callbackSendFailure = null;

        // Act
        bool sent = channel.TrySend([1]).IsPublished;
        ShmReceiveResult result = channel.TryReceive(
            channel,
            (c, _) =>
            {
                c.Dispose();
                // The outer receive still holds a lease, so physical
                // release is deferred; logical admission must still
                // reject this new operation.
                callbackSendFailure = TestEnvironment.CaptureException(() => c.TrySend([9]));
            });
        Exception? outerSendFailure = TestEnvironment.CaptureException(() => channel.TrySend([2]));
        channel.Dispose();

        // Assert
        Assert.True(sent);
        Assert.True(result.IsDelivered);
        Assert.That(callbackSendFailure, Is.TypeOf<ObjectDisposedException>());
        Assert.That(outerSendFailure, Is.TypeOf<ObjectDisposedException>());
    }

    /// <summary>Verifies disposal while callback blocked keeps payload mapped.</summary>
    [Test]
    public async Task DisposalWhileCallbackBlockedKeepsPayloadMapped()
    {
        // Arrange
        string name = TestEnvironment.NewChannelName();
        using ManualResetEventSlim release = new();
        try
        {
            using ShmChannel channel = ShmChannel.Connect(name, Options());
            using ManualResetEventSlim entered = new();

            // Act
            bool sent = channel.TrySend([5, 6, 7]).IsPublished;
            int observed = 0;
            bool delivered = false;
            Task task = Task.Run(() =>
            {
                ShmReceiveResult result = channel.TryReceive(
                    0,
                    (_, bytes) =>
                    {
                        entered.Set();
                        release.Wait();
                        observed = bytes.Length == 3
                            ? bytes[0] + bytes[1] + bytes[2]
                            : -1;
                    });
                delivered = result.IsDelivered;
            });

            bool callbackEntered = await Task.Run(
                () => entered.Wait(TimeSpan.FromSeconds(5))).ConfigureAwait(false);
            channel.Dispose();
            release.Set();
            await task.WaitAsync(TimeSpan.FromSeconds(5)).ConfigureAwait(false);
            Exception? disposedSend = TestEnvironment.CaptureException(() => channel.TrySend([8]));

            // Assert
            Assert.True(sent);
            Assert.True(callbackEntered);
            Assert.True(delivered);
            Assert.AreEqual(5 + 6 + 7, observed);
            Assert.That(disposedSend, Is.TypeOf<ObjectDisposedException>());
        }
        finally
        {
            release.Set();
            _ = ShmChannel.Remove(name);
        }
    }

    /// <summary>Verifies session paths also avoid allocations.</summary>
    [Test]
    public void SessionPathsAlsoAvoidAllocations()
    {
#if DEBUG
        Assert.Ignore("allocation assertions require an optimized build");
#else
        // Arrange
        string name = TestEnvironment.NewChannelName();
        try
        {
            using ShmChannel channel = ShmChannel.Connect(name, Options(slotSize: 32));
            using ReservationSession reservation = channel.CreateReservationSession();
            using ReceiveSession receiver = channel.CreateReceiveSession();
            static void Writer(int _, Span<byte> slot)
            {
                slot[0] = 1;
            }
            static void Reader(int state, ReadOnlySpan<byte> payload)
            {
                _ = state;
                _ = payload.Length;
            }
            ShmBufferWriter<int> writer = Writer;
            ShmMessageReader<int> reader = Reader;
            for (int i = 0; i < 200; i++)
            {
                _ = reservation.TryReserve();
                reservation.WithBuffer(0, writer);
                _ = reservation.Publish(1);
                _ = receiver.TryReceive();
                receiver.WithPayload(0, reader);
                _ = receiver.Release();
            }

            // Act
            long before = GC.GetAllocatedBytesForCurrentThread();
            bool ok = true;
            for (int i = 0; i < 1000; i++)
            {
                ok &= reservation.TryReserve() == ShmSendStatus.Ok;
                reservation.WithBuffer(0, writer);
                ok &= reservation.Publish(1).IsPublished;
                ok &= receiver.TryReceive() == ShmReceiveStatus.Ok;
                receiver.WithPayload(0, reader);
                ok &= receiver.Release().IsDelivered;
            }
            long after = GC.GetAllocatedBytesForCurrentThread();

            // Assert
            Assert.True(ok);
            Assert.AreEqual(0, after - before);
        }
        finally
        {
            _ = ShmChannel.Remove(name);
        }
#endif
    }

    /// <summary>Verifies hot paths do not allocate.</summary>
    [Test]
    public void HotPathsDoNotAllocate()
    {
#if DEBUG
        Assert.Ignore("allocation assertions require an optimized build");
#else
        // Arrange
        string name = TestEnvironment.NewChannelName();
        try
        {
            using ShmChannel channel = ShmChannel.Connect(name, Options());
            static ShmReceiveResult Receive(ShmChannel ch)
            {
                return ch.TryReceive(0, static (_, _) => { });
            }
            static ShmSendResult SendWith(ShmChannel ch)
            {
                return ch.TrySendWith(
                    0,
                    static (_, slot) =>
                    {
                        slot[0] = 1;
                        return ShmWriteDecision.Publish(1);
                    });
            }

            for (int i = 0; i < 50; i++)
            {
                _ = SendWith(channel);
                _ = Receive(channel);
            }

            // Act
            long before = GC.GetAllocatedBytesForCurrentThread();
            for (int i = 0; i < 1000; i++)
            {
                _ = SendWith(channel);
                _ = Receive(channel);
            }
            long after = GC.GetAllocatedBytesForCurrentThread();

            // Assert
            Assert.AreEqual(0, after - before);
        }
        finally
        {
            _ = ShmChannel.Remove(name);
        }
#endif
    }

    [System.Runtime.CompilerServices.MethodImpl(System.Runtime.CompilerServices.MethodImplOptions.NoInlining)]
    private static WeakReference AbandonSessionAndChannel(string name)
    {
        ShmChannel channel = ShmChannel.Connect(name, new ShmOptions(4, 8, ShmPeers.SameUid));
        ReservationSession session = channel.CreateReservationSession();
        Assert.AreEqual(ShmSendStatus.Ok, session.TryReserve());
        return new WeakReference(session);
    }

    [SuppressMessage("Design", "CA1031:Do not catch general exception types",
        Justification = "Background test worker captures the exception so the test can assert the exact failure mode.")]
    private static DisposeHookResult RunWithDisposeHook(
        string phase,
        Action operation,
        Action dispose)
    {
        using ManualResetEventSlim entered = new();
        using ManualResetEventSlim release = new();
        SessionTestHooks.Hit = reached =>
        {
            if (reached == phase)
            {
                entered.Set();
                release.Wait();
            }
        };
        try
        {
            Exception? failure = null;
            Thread thread = new(() =>
            {
                try
                {
                    operation();
                }
                catch (Exception error)
                {
                    failure = error;
                }
            })
            {
                IsBackground = true
            };
            thread.Start();
            bool handshake = entered.Wait(TimeSpan.FromSeconds(20));
            dispose();
            release.Set();
            bool joined = thread.Join(TimeSpan.FromSeconds(20));
            return new DisposeHookResult(failure, handshake, joined);
        }
        finally
        {
            SessionTestHooks.Hit = null;
        }
    }

    private sealed record DisposeHookResult(Exception? Failure, bool Entered, bool Joined);

    private static ShmStatus ConnectStatus(string name, ShmOptions options)
    {
        if (ShmChannel.TryConnect(name, options, out ShmChannel? channel, out ShmStatus status))
        {
            channel.Dispose();
            _ = ShmChannel.Remove(name);
            return ShmStatus.Ok;
        }
        return status;
    }

    private sealed class Capture
    {
        public byte[]? Bytes { get; set; }
    }
}
