// Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
// SPDX-License-Identifier: CPAL-1.0

using System.Diagnostics.CodeAnalysis;
using NUnit.Framework;

namespace Mpmc.Lean.Tests;

/// <summary>Verifies shared-memory send, receive, session, disposal, and allocation contracts.</summary>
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
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options());
        Assert.AreEqual(16, channel.Capacity);
        Assert.AreEqual(64, channel.SlotSize);
        Assert.True(channel.Generation.Value != 0);

        ShmSendResult sent = channel.TrySend([1, 2, 3, 4]);
        Assert.True(sent.IsPublished);

        Capture capture = new();
        ShmReceiveResult received = channel.TryReceive(
            capture,
            static (c, bytes) => c.Bytes = bytes.ToArray());
        Assert.AreEqual(ShmReceiveStatus.Ok, received.Status);
        Assert.True(received.IsDelivered);
        Assert.AreEqual(new byte[] { 1, 2, 3, 4 }, capture.Bytes);
    }

    /// <summary>Verifies zero-copy send with empty and oversized messages.</summary>
    [Test]
    public void ZeroCopySendEmptyMessageAndTooLarge()
    {
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options(slotSize: 8));
        ShmSendResult sent = channel.TrySendWith(
            0,
            static (_, slot) =>
            {
                slot[0] = 0xAB;
                slot[1] = 0xCD;
                return ShmWriteDecision.Publish(2);
            });
        Assert.True(sent.IsPublished);

        Capture capture = new();
        ShmReceiveResult received = channel.TryReceive(
            capture,
            static (c, bytes) => c.Bytes = bytes.ToArray());
        Assert.AreEqual(ShmReceiveStatus.Ok, received.Status);
        Assert.AreEqual(new byte[] { 0xAB, 0xCD }, capture.Bytes);

        ShmSendResult empty = channel.TrySend([]);
        Assert.True(empty.IsPublished);
        Capture emptyCapture = new();
        Assert.AreEqual(
            ShmReceiveStatus.Ok,
            channel.TryReceive(emptyCapture,
                static (c, bytes) => c.Bytes = bytes.ToArray()).Status);
        Assert.That(emptyCapture.Bytes, Is.Empty);

        ShmSendResult tooLarge = channel.TrySend(new byte[9]);
        Assert.AreEqual(ShmSendDisposition.Failed, tooLarge.Disposition);
        Assert.AreEqual(ShmSendStatus.TooLarge, tooLarge.Status);
    }

    /// <summary>Verifies trust must be declared and names are strict.</summary>
    [Test]
    public void TrustMustBeDeclaredAndNamesAreStrict()
    {
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        ShmStatus status = ConnectStatus(name, new ShmOptions(4, 8));
        Assert.AreEqual(ShmStatus.TrustNotDeclared, status);

        Assert.AreEqual(ShmStatus.InvalidName, ConnectStatus("", Options()));
        Assert.AreEqual(ShmStatus.InvalidName, ConnectStatus("a/b", Options()));
        Assert.AreEqual(ShmStatus.InvalidName, ConnectStatus("..", Options()));
        string maximal = new('m', 200);
        Assert.AreEqual(ShmStatus.Ok, ConnectStatus(maximal, Options()));
        Assert.AreEqual(ShmStatus.InvalidName, ConnectStatus(new string('x', 201), Options()));
        Assert.AreEqual(ShmStatus.InvalidName, ConnectStatus("\uD800", Options()));
        Assert.AreEqual(ShmStatus.InvalidConfig, ConnectStatus(name, new ShmOptions(3, 8, ShmPeers.SameUid)));
        Assert.AreEqual(ShmStatus.InvalidConfig, ConnectStatus(name, new ShmOptions(4, 0, ShmPeers.SameUid)));
    }

    /// <summary>Verifies remove retires live holder and generation changes.</summary>
    [Test]
    public void RemoveRetiresLiveHolderAndGenerationChanges()
    {
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options());
        ShmGeneration generation = channel.Generation;
        Assert.AreEqual(ShmStatus.Ok, ShmChannel.Remove(name));
        ShmSendResult removed = channel.TrySend([1]);
        Assert.AreEqual(ShmSendDisposition.Failed, removed.Disposition);
        Assert.AreEqual(ShmSendStatus.Removed, removed.Status);

        channel.Dispose();
        using ShmChannel recreated = ShmChannel.Connect(name, Options());
        Assert.AreNotEqual(generation, recreated.Generation);
    }

    /// <summary>Verifies remove-if-generation fences stale and matching removals.</summary>
    [Test]
    public void RemoveIfGenerationFencesStaleAndMatchingRemovals()
    {
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        ShmGeneration oldGeneration;
        using (ShmChannel first = ShmChannel.Connect(name, Options()))
        {
            oldGeneration = first.Generation;
            Assert.AreEqual(ShmStatus.Ok, ShmChannel.RemoveIfGeneration(name, oldGeneration));
            ShmSendResult removed = first.TrySend([1]);
            Assert.AreEqual(ShmSendDisposition.Failed, removed.Disposition);
            Assert.AreEqual(ShmSendStatus.Removed, removed.Status);
        }

        using ShmChannel replacement = ShmChannel.Connect(name, Options());
        ShmGeneration newGeneration = replacement.Generation;
        Assert.AreNotEqual(oldGeneration, newGeneration);

        Assert.AreEqual(ShmStatus.Mismatch, ShmChannel.RemoveIfGeneration(name, oldGeneration));
        Assert.True(replacement.TrySend([2]).IsPublished);
        byte[] destination = new byte[replacement.SlotSize];
        ShmReceiveResult received = replacement.TryReceive(destination, out int length);
        Assert.True(received.IsDelivered);
        Assert.AreEqual(1, length);
        Assert.AreEqual(2, destination[0]);

        Assert.AreEqual(ShmStatus.Ok, ShmChannel.RemoveIfGeneration(name, newGeneration));
        Assert.AreEqual(ShmSendStatus.Removed, replacement.TrySend([3]).Status);
        Assert.AreEqual(
            ShmStatus.NotFound,
            ShmChannel.RemoveIfGeneration(TestEnvironment.NewChannelName(), newGeneration));
    }

    /// <summary>Verifies copy-out receive and sessions.</summary>
    [Test]
    public void CopyOutReceiveAndSessions()
    {
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options());
        Assert.True(channel.TrySend([10, 20, 30]).IsPublished);
        byte[] destination = new byte[channel.SlotSize];
        ShmReceiveResult received = channel.TryReceive(destination, out int length);
        Assert.AreEqual(ShmReceiveStatus.Ok, received.Status);
        Assert.AreEqual(3, length);
        Assert.AreEqual(new byte[] { 10, 20, 30 }, destination[..length]);

        using ReservationSession reservation = channel.CreateReservationSession();
        Assert.AreEqual(ShmSendStatus.Ok, reservation.TryReserve());
        Assert.True(reservation.IsReserved);
        reservation.WithBuffer(
            7,
            static (value, slot) =>
            {
                slot[0] = (byte)value;
                slot[1] = 9;
            });
        ShmSendResult published = reservation.Publish(2);
        Assert.True(published.IsPublished);

        using ReceiveSession receiver = channel.CreateReceiveSession();
        Assert.AreEqual(ShmReceiveStatus.Ok, receiver.TryReceive());
        Assert.True(receiver.HasMessage);
        Assert.AreEqual(2, receiver.PayloadLength);
        receiver.WithPayload(
            0,
            static (_, bytes) => Assert.AreEqual(2, bytes.Length));
        ShmReceiveResult released = receiver.Release();
        Assert.True(released.IsDelivered);
        Assert.AreEqual(ShmCleanupOutcome.Succeeded, released.Cleanup);
    }

    /// <summary>Verifies session callback exception cleans and leaves session reusable.</summary>
    [Test]
    public void SessionCallbackExceptionCleansAndLeavesSessionReusable()
    {
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options());
        using ReservationSession reservation = channel.CreateReservationSession();
        Assert.AreEqual(ShmSendStatus.Ok, reservation.TryReserve());
        _ = Assert.Throws<InvalidOperationException>(
            () => reservation.WithBuffer(0, static (_, _) =>
                throw new InvalidOperationException("writer failed")));
        Assert.False(reservation.IsReserved);
        Assert.AreEqual(ShmSendStatus.Ok, reservation.TryReserve());
        Assert.True(reservation.Cancel().IsCanceled);

        Assert.True(channel.TrySend([1, 2]).IsPublished);
        using ReceiveSession receiver = channel.CreateReceiveSession();
        Assert.AreEqual(ShmReceiveStatus.Ok, receiver.TryReceive());
        _ = Assert.Throws<InvalidOperationException>(
            () => receiver.WithPayload(0, static (_, _) =>
                throw new InvalidOperationException("reader failed")));
        Assert.False(receiver.HasMessage);
        Assert.AreEqual(ShmReceiveStatus.Empty, receiver.TryReceive());
    }

    /// <summary>Verifies session dispose during blocked callback is deferred.</summary>
    [Test]
    public async Task SessionDisposeDuringBlockedCallbackIsDeferred()
    {
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options());
        Assert.True(channel.TrySend([1]).IsPublished);
        using ReceiveSession receiver = channel.CreateReceiveSession();
        Assert.AreEqual(ShmReceiveStatus.Ok, receiver.TryReceive());
        using ManualResetEventSlim entered = new();
        using ManualResetEventSlim release = new();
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
        await Task.Run(() => Assert.True(entered.Wait(TimeSpan.FromSeconds(5)))).ConfigureAwait(false);
        receiver.Dispose();
        release.Set();
        await task.WaitAsync(TimeSpan.FromSeconds(5)).ConfigureAwait(false);
        Assert.False(receiver.HasMessage);
        _ = Assert.Throws<ObjectDisposedException>(() => receiver.TryReceive());
    }

    /// <summary>Verifies abandoned reservation does not prevent channel disposal or reuse.</summary>
    [Test]
    public void AbandonedReservationDoesNotPreventChannelDisposalOrReuse()
    {
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name, "cs-abandoned");
        using ShmChannel channel = ShmChannel.Connect(name, new ShmOptions(4, 8, ShmPeers.SameUid));
        using ReservationSession session = channel.CreateReservationSession();
        Assert.AreEqual(ShmSendStatus.Ok, session.TryReserve());
        Assert.True(session.IsReserved);

        // A held token leases the handle only for an operation, so the
        // mapping is allowed to close while the token is still outstanding.
        channel.Dispose();
        GC.KeepAlive(session);

        _ = Assert.Throws<ObjectDisposedException>(
            () => session.WithBuffer(0, static (_, _) => { }));
        session.Dispose();

        using ShmChannel reopened = ShmChannel.Connect(
                   name,
                   new ShmOptions(4, 8, ShmPeers.SameUid));
        Assert.True(reopened.TrySend([1]).IsPublished);
        Assert.AreEqual(ShmStatus.Ok, ShmChannel.Remove(name));
    }

    /// <summary>Verifies held session cannot touch native memory after channel disposal.</summary>
    [Test]
    public void HeldSessionCannotTouchNativeMemoryAfterChannelDisposal()
    {
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name, "cs-held-close");
        ShmChannel channel = ShmChannel.Connect(name, new ShmOptions(8, 8, ShmPeers.SameUid));
        using ReservationSession bufferSession = channel.CreateReservationSession();
        using ReservationSession publishSession = channel.CreateReservationSession();
        using ReservationSession cancelSession = channel.CreateReservationSession();
        Assert.AreEqual(ShmSendStatus.Ok, bufferSession.TryReserve());
        Assert.AreEqual(ShmSendStatus.Ok, publishSession.TryReserve());
        Assert.AreEqual(ShmSendStatus.Ok, cancelSession.TryReserve());

        Assert.True(channel.TrySend([1, 2]).IsPublished);
        Assert.True(channel.TrySend([3, 4]).IsPublished);
        using ReceiveSession payloadReceiver = channel.CreateReceiveSession();
        using ReceiveSession releaseReceiver = channel.CreateReceiveSession();
        Assert.AreEqual(ShmReceiveStatus.Ok, payloadReceiver.TryReceive());
        Assert.AreEqual(ShmReceiveStatus.Ok, releaseReceiver.TryReceive());
        Assert.AreEqual(2, payloadReceiver.PayloadLength);
        Assert.AreEqual(2, releaseReceiver.PayloadLength);

        channel.Dispose();

        // Every operation that would dereference a held slot must fail at
        // the SafeHandle lease before touching the closed mapping.
        _ = Assert.Throws<ObjectDisposedException>(
            () => bufferSession.WithBuffer(0, static (_, slot) => slot[0] = 1));
        _ = Assert.Throws<ObjectDisposedException>(() => publishSession.Publish(1));
        _ = Assert.Throws<ObjectDisposedException>(() => cancelSession.Cancel());
        _ = Assert.Throws<ObjectDisposedException>(
            () => payloadReceiver.WithPayload(0, static (_, _) => { }));
        _ = Assert.Throws<ObjectDisposedException>(() => releaseReceiver.Release());

        GC.Collect();
        GC.WaitForPendingFinalizers();
        bufferSession.Dispose();
        publishSession.Dispose();
        cancelSession.Dispose();
        payloadReceiver.Dispose();
        releaseReceiver.Dispose();
        Assert.False(bufferSession.IsReserved);
        Assert.False(publishSession.IsReserved);
        Assert.False(cancelSession.IsReserved);
        Assert.False(payloadReceiver.HasMessage);
        Assert.False(releaseReceiver.HasMessage);
    }

    /// <summary>Verifies held session survives forced GC.</summary>
    [Test]
    public void HeldSessionSurvivesForcedGc()
    {
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name, "cs-gc");
        using ShmChannel channel = ShmChannel.Connect(name, new ShmOptions(4, 8, ShmPeers.SameUid));
        using ReservationSession session = channel.CreateReservationSession();
        Assert.AreEqual(ShmSendStatus.Ok, session.TryReserve());
        for (int i = 0; i < 3; i++)
        {
            GC.Collect();
            GC.WaitForPendingFinalizers();
        }
        Assert.True(session.IsReserved);
        Assert.True(session.Cancel().IsCanceled);
    }

    /// <summary>Verifies dispose while reservation is acquiring ends disposed.</summary>
    [Test]
    [SuppressMessage("Design", "CA1031:Do not catch general exception types",
        Justification = "Background test worker captures the exception so the test can assert the exact failure mode.")]
    public void DisposeWhileReservationIsAcquiringEndsDisposed()
    {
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
            thread.Start();
            Assert.True(entered.Wait(TimeSpan.FromSeconds(20)));
            session.Dispose();
            release.Set();
            Assert.True(thread.Join(TimeSpan.FromSeconds(20)));
            Assert.That(failure, Is.TypeOf<ObjectDisposedException>());
            Assert.False(session.IsReserved);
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
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name, "cs-receiving");
        using ShmChannel channel = ShmChannel.Connect(name, new ShmOptions(4, 8, ShmPeers.SameUid));
        Assert.True(channel.TrySend([1]).IsPublished);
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
            Assert.True(entered.Wait(TimeSpan.FromSeconds(20)));
            session.Dispose();
            release.Set();
            Assert.True(thread.Join(TimeSpan.FromSeconds(20)));
            Assert.That(failure, Is.TypeOf<ObjectDisposedException>());
            Assert.False(session.HasMessage);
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
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name, "cs-reserved");
        using ShmChannel channel = ShmChannel.Connect(name, new ShmOptions(4, 8, ShmPeers.SameUid));
        Assert.True(channel.TrySend([10]).IsPublished);
        Assert.True(channel.TrySend([11]).IsPublished);
        using ReservationSession session = channel.CreateReservationSession();
        Exception? failure = RunWithDisposeHook(
            "reservation-acquired",
            () => session.TryReserve(),
            session.Dispose);
        Assert.That(failure, Is.TypeOf<ObjectDisposedException>());
        Assert.False(session.IsReserved);

        ReservationSession[] reservations = new ReservationSession[4];
        try
        {
            int available = 0;
            for (int i = 0; i < reservations.Length; i++)
            {
                reservations[i] = channel.CreateReservationSession();
                if (reservations[i].TryReserve() == ShmSendStatus.Ok)
                {
                    available++;
                }
            }
            Assert.AreEqual(2, available);
        }
        finally
        {
            foreach (ReservationSession reservation in reservations)
            {
                reservation?.Dispose();
            }
        }
        byte[] destination = new byte[channel.SlotSize];
        Assert.True(channel.TryReceive(destination, out _).IsDelivered);
        Assert.True(channel.TryReceive(destination, out _).IsDelivered);
    }

    /// <summary>Verifies dispose before reservation held publication cancels once.</summary>
    [Test]
    public void DisposeBeforeReservationHeldPublicationCancelsOnce()
    {
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name, "cs-before-held");
        using ShmChannel channel = ShmChannel.Connect(name, new ShmOptions(4, 8, ShmPeers.SameUid));
        Assert.True(channel.TrySend([10]).IsPublished);
        Assert.True(channel.TrySend([11]).IsPublished);
        using ReservationSession session = channel.CreateReservationSession();
        Exception? failure = RunWithDisposeHook(
            "before-reservation-held",
            () => session.TryReserve(),
            session.Dispose);
        Assert.That(failure, Is.TypeOf<ObjectDisposedException>());

        ReservationSession[] reservations = new ReservationSession[4];
        try
        {
            int available = 0;
            for (int i = 0; i < reservations.Length; i++)
            {
                reservations[i] = channel.CreateReservationSession();
                if (reservations[i].TryReserve() == ShmSendStatus.Ok)
                {
                    available++;
                }
            }
            Assert.AreEqual(2, available);
        }
        finally
        {
            foreach (ReservationSession reservation in reservations)
            {
                reservation?.Dispose();
            }
        }
        byte[] destination = new byte[channel.SlotSize];
        Assert.True(channel.TryReceive(destination, out _).IsDelivered);
        Assert.True(channel.TryReceive(destination, out _).IsDelivered);
    }

    /// <summary>Verifies dispose before receive held publication releases once.</summary>
    [Test]
    public void DisposeBeforeReceiveHeldPublicationReleasesOnce()
    {
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name, "cs-before-receive-held");
        using ShmChannel channel = ShmChannel.Connect(name, new ShmOptions(4, 8, ShmPeers.SameUid));
        Assert.True(channel.TrySend([1]).IsPublished);
        Assert.True(channel.TrySend([6]).IsPublished);
        using ReceiveSession session = channel.CreateReceiveSession();
        Exception? failure = RunWithDisposeHook(
            "before-receive-held",
            () => session.TryReceive(),
            session.Dispose);
        Assert.That(failure, Is.TypeOf<ObjectDisposedException>());

        int sent = 0;
        while (channel.TrySend([2]).IsPublished)
        {
            sent++;
        }
        Assert.AreEqual(3, sent);
        byte[] destination = new byte[channel.SlotSize];
        ShmReceiveResult received = channel.TryReceive(destination, out int length);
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
            worker.Start();
            Assert.True(entered.Wait(TimeSpan.FromSeconds(5)));
            session.Dispose();
            owner.Dispose();
            release.Set();
            Assert.True(worker.Join(TimeSpan.FromSeconds(5)));
            Assert.That(failure, Is.TypeOf<ObjectDisposedException>());
            Assert.AreEqual(0, Volatile.Read(ref hookTimedOut));

            using ReservationSession first = survivor.CreateReservationSession();
            using ReservationSession second = survivor.CreateReservationSession();
            Assert.AreEqual(ShmSendStatus.Ok, first.TryReserve());
            Assert.AreEqual(ShmSendStatus.Ok, second.TryReserve());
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
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name, "cs-channel-before-receive-held");
        using ShmChannel owner = ShmChannel.Connect(name, new ShmOptions(2, 8, ShmPeers.SameUid));
        using ShmChannel survivor = ShmChannel.Connect(name, new ShmOptions(2, 8, ShmPeers.SameUid));
        Assert.True(owner.TrySend([1]).IsPublished);
        using ReceiveSession session = owner.CreateReceiveSession();
        using ManualResetEventSlim entered = new();
        using ManualResetEventSlim release = new();
        Thread? worker = null;
        int hookTimedOut = 0;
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
            Exception? failure = null;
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
            Assert.True(entered.Wait(TimeSpan.FromSeconds(5)));
            session.Dispose();
            owner.Dispose();
            release.Set();
            Assert.True(worker.Join(TimeSpan.FromSeconds(5)));
            Assert.That(failure, Is.TypeOf<ObjectDisposedException>());
            Assert.AreEqual(0, Volatile.Read(ref hookTimedOut));

            Assert.True(survivor.TrySend([3]).IsPublished);
            Assert.True(survivor.TrySend([4]).IsPublished);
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
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name, "cs-received");
        using ShmChannel channel = ShmChannel.Connect(name, new ShmOptions(4, 8, ShmPeers.SameUid));
        Assert.True(channel.TrySend([7]).IsPublished);
        Assert.True(channel.TrySend([6]).IsPublished);
        using ReceiveSession session = channel.CreateReceiveSession();
        Exception? failure = RunWithDisposeHook(
            "receive-acquired",
            () => session.TryReceive(),
            session.Dispose);
        Assert.That(failure, Is.TypeOf<ObjectDisposedException>());
        Assert.False(session.HasMessage);

        byte[] destination = new byte[channel.SlotSize];
        int sent = 0;
        while (channel.TrySend([8]).IsPublished)
        {
            sent++;
        }
        Assert.AreEqual(3, sent);
        Assert.True(channel.TryReceive(destination, out int length).IsDelivered);
        Assert.AreEqual(1, length);
        Assert.AreEqual(6, destination[0]);
    }

    /// <summary>Verifies dispose during publish completion keeps published message.</summary>
    [Test]
    public void DisposeDuringPublishCompletionKeepsPublishedMessage()
    {
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name, "cs-publishing");
        using ShmChannel channel = ShmChannel.Connect(name, new ShmOptions(4, 8, ShmPeers.SameUid));
        using ReservationSession session = channel.CreateReservationSession();
        Assert.AreEqual(ShmSendStatus.Ok, session.TryReserve());
        session.WithBuffer(0, static (_, slot) => slot[0] = 9);
        ShmSendResult result = default;
        Exception? failure = RunWithDisposeHook(
            "publish-complete",
            () => result = session.Publish(1),
            session.Dispose);
        Assert.Null(failure);
        Assert.True(result.IsPublished);
        Assert.False(session.IsReserved);

        byte[] destination = new byte[channel.SlotSize];
        ShmReceiveResult received = channel.TryReceive(destination, out int length);
        Assert.True(received.IsDelivered);
        Assert.AreEqual(1, length);
        Assert.AreEqual(9, destination[0]);
    }

    /// <summary>Verifies dispose during cancel completion keeps cancellation result.</summary>
    [Test]
    public void DisposeDuringCancelCompletionKeepsCancellationResult()
    {
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name, "cs-cancelling");
        using ShmChannel channel = ShmChannel.Connect(name, new ShmOptions(4, 8, ShmPeers.SameUid));
        using ReservationSession session = channel.CreateReservationSession();
        Assert.AreEqual(ShmSendStatus.Ok, session.TryReserve());
        ShmSendResult result = default;
        Exception? failure = RunWithDisposeHook(
            "cancel-complete",
            () => result = session.Cancel(),
            session.Dispose);
        Assert.Null(failure);
        Assert.True(result.IsCanceled);
        Assert.False(session.IsReserved);

        Assert.True(channel.TrySend([5]).IsPublished);
        byte[] destination = new byte[channel.SlotSize];
        ShmReceiveResult received = channel.TryReceive(destination, out int length);
        Assert.True(received.IsDelivered);
        Assert.AreEqual(1, length);
        Assert.AreEqual(5, destination[0]);
    }

    /// <summary>Verifies dispose during release completion keeps delivery result.</summary>
    [Test]
    public void DisposeDuringReleaseCompletionKeepsDeliveryResult()
    {
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name, "cs-releasing");
        using ShmChannel channel = ShmChannel.Connect(name, new ShmOptions(4, 8, ShmPeers.SameUid));
        Assert.True(channel.TrySend([3]).IsPublished);
        using ReceiveSession session = channel.CreateReceiveSession();
        Assert.AreEqual(ShmReceiveStatus.Ok, session.TryReceive());
        ShmReceiveResult result = default;
        Exception? failure = RunWithDisposeHook(
            "release-complete",
            () => result = session.Release(),
            session.Dispose);
        Assert.Null(failure);
        Assert.True(result.IsDelivered);
        Assert.False(session.HasMessage);

        Assert.True(channel.TrySend([4]).IsPublished);
    }

    /// <summary>Verifies dispose during callback exception cleanup preserves exception.</summary>
    [Test]
    public void DisposeDuringCallbackExceptionCleanupPreservesException()
    {
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name, "cs-callback-exception");
        using ShmChannel channel = ShmChannel.Connect(name, new ShmOptions(4, 8, ShmPeers.SameUid));
        using ReservationSession session = channel.CreateReservationSession();
        Assert.AreEqual(ShmSendStatus.Ok, session.TryReserve());
        Exception? failure = RunWithDisposeHook(
            "reservation-callback-exception",
            () => session.WithBuffer(0, static (_, _) =>
                throw new InvalidOperationException("writer failed")),
            session.Dispose);
        Assert.That(failure, Is.TypeOf<InvalidOperationException>());
        Assert.AreEqual("writer failed", failure!.Message);
        Assert.False(session.IsReserved);

        using ReservationSession next = channel.CreateReservationSession();
        Assert.AreEqual(ShmSendStatus.Ok, next.TryReserve());
        Assert.True(next.Cancel().IsCanceled);
    }

    /// <summary>Verifies abandoned sessions and channels finalize without use-after-free.</summary>
    [Test]
    public void AbandonedSessionAndChannelFinalizeWithoutUseAfterFree()
    {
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
                Assert.False(session.IsAlive);

                // The abandoned token may leak its slot, but the surviving
                // channel must keep working and never resolve stale memory
                // from the collected channel.
                Assert.True(survivor.TrySend([42]).IsPublished);
                byte[] destination = new byte[survivor.SlotSize];
                ShmReceiveResult received = survivor.TryReceive(destination, out int length);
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

        start.Set();
        Thread.Sleep(20);
        queue.Dispose();
        foreach (Thread thread in threads)
        {
            Assert.True(thread.Join(TimeSpan.FromSeconds(20)));
        }
        _ = Assert.Throws<ObjectDisposedException>(() => queue.TryPush(1));
    }

    /// <summary>Verifies channel dispose races entrants safely.</summary>
    [Test]
    public void ChannelDisposeRacesEntrantsSafely()
    {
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

        start.Set();
        Thread.Sleep(20);
        channel.Dispose();
        foreach (Thread thread in threads)
        {
            Assert.True(thread.Join(TimeSpan.FromSeconds(20)));
        }
        ObjectDisposedException? sendFailure =
            Assert.Throws<ObjectDisposedException>(() => channel.TrySend(payload));
        Assert.AreEqual("ShmChannel", sendFailure?.ObjectName);
        _ = Assert.Throws<ObjectDisposedException>(() => channel.TryReceive(destination, out _));
    }

    /// <summary>Verifies a session rejects use after channel disposal.</summary>
    [Test]
    public void SessionRejectsUseAfterChannelDisposal()
    {
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        ShmChannel channel = ShmChannel.Connect(name, Options());
        using ReservationSession reservation = channel.CreateReservationSession();
        channel.Dispose();
        _ = Assert.Throws<ObjectDisposedException>(() => reservation.TryReserve());
        using ReceiveSession receiver = channel.CreateReceiveSession();
        _ = Assert.Throws<ObjectDisposedException>(() => receiver.TryReceive());
    }

    /// <summary>Verifies disposed sessions report their public type name.</summary>
    [Test]
    public void DisposedSessionsReportTheirPublicTypeName()
    {
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options());
        using ReservationSession reservation = channel.CreateReservationSession();
        reservation.Dispose();
        ObjectDisposedException? reserveFailure =
            Assert.Throws<ObjectDisposedException>(() => reservation.TryReserve());
        Assert.AreEqual("ReservationSession", reserveFailure?.ObjectName);

        using ReceiveSession receiver = channel.CreateReceiveSession();
        receiver.Dispose();
        ObjectDisposedException? receiveFailure =
            Assert.Throws<ObjectDisposedException>(() => receiver.TryReceive());
        Assert.AreEqual("ReceiveSession", receiveFailure?.ObjectName);
    }

    /// <summary>Verifies a zero-copy writer can cancel or reject a length.</summary>
    [Test]
    public void ZeroCopyWriterCanCancelOrRejectLength()
    {
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options(slotSize: 8));
        ShmSendResult canceled = channel.TrySendWith(
            0,
            static (_, _) => ShmWriteDecision.Cancel);
        Assert.AreEqual(ShmSendDisposition.Canceled, canceled.Disposition);
        Assert.False(channel.TryReceive(new byte[8], out _).IsDelivered);

        ShmSendResult tooLarge = channel.TrySendWith(
            0,
            static (_, _) => ShmWriteDecision.Publish(9));
        Assert.AreEqual(ShmSendDisposition.Failed, tooLarge.Disposition);
        Assert.AreEqual(ShmSendStatus.TooLarge, tooLarge.Status);
        Assert.False(channel.TryReceive(new byte[8], out _).IsDelivered);
    }

    /// <summary>Verifies copy paths also avoid allocations.</summary>
    [Test]
    public void CopyPathsAlsoAvoidAllocations()
    {
#if DEBUG
        Assert.Ignore("allocation assertions require an optimized build");
#else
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

            bool ok = true;
            long before = GC.GetAllocatedBytesForCurrentThread();
            for (int i = 0; i < 1000; i++)
            {
                ok &= channel.TrySend(one).IsPublished;
                ok &= channel.TryReceive(destination, out _).IsDelivered;
            }
            long after = GC.GetAllocatedBytesForCurrentThread();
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
        foreach (ShmStatus status in Enum.GetValues<ShmStatus>())
        {
            string text = ShmNative.StatusText(status);
            Assert.False(string.IsNullOrWhiteSpace(text));
        }
    }

    /// <summary>Verifies copy-out requires a slot-sized destination.</summary>
    [Test]
    public void CopyOutRequiresSlotSizedDestination()
    {
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options());
        _ = Assert.Throws<ArgumentException>(() => channel.TryReceive(new byte[1], out _));
        Assert.AreEqual(ShmStatus.NotFound, ShmChannel.Remove(TestEnvironment.NewChannelName()));
        Assert.AreEqual(ShmStatus.NotFound, ShmChannel.Recover(TestEnvironment.NewChannelName()));
    }

    /// <summary>Verifies callback can dispose channel.</summary>
    [Test]
    public void CallbackCanDisposeChannel()
    {
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        ShmChannel channel = ShmChannel.Connect(name, Options());
        Assert.True(channel.TrySend([1]).IsPublished);
        ShmReceiveResult result = channel.TryReceive(
            channel,
            static (c, _) =>
            {
                c.Dispose();
                // The outer receive still holds a lease, so physical
                // release is deferred; logical admission must still
                // reject this new operation.
                Assert.That(
                    () => c.TrySend([9]),
                    Throws.TypeOf<ObjectDisposedException>());
            });
        Assert.True(result.IsDelivered);
        _ = Assert.Throws<ObjectDisposedException>(() => channel.TrySend([2]));
        channel.Dispose();
    }

    /// <summary>Verifies disposal while callback blocked keeps payload mapped.</summary>
    [Test]
    public async Task DisposalWhileCallbackBlockedKeepsPayloadMapped()
    {
        string name = TestEnvironment.NewChannelName();
        using ManualResetEventSlim release = new();
        try
        {
            using ShmChannel channel = ShmChannel.Connect(name, Options());
            Assert.True(channel.TrySend([5, 6, 7]).IsPublished);
            using ManualResetEventSlim entered = new();
            int observed = 0;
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
                Assert.True(result.IsDelivered);
            });

            await Task.Run(() => Assert.True(entered.Wait(TimeSpan.FromSeconds(5)))).ConfigureAwait(false);
            channel.Dispose();
            release.Set();
            await task.WaitAsync(TimeSpan.FromSeconds(5)).ConfigureAwait(false);
            Assert.AreEqual(5 + 6 + 7, observed);
            _ = Assert.Throws<ObjectDisposedException>(() => channel.TrySend([8]));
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

            long before = GC.GetAllocatedBytesForCurrentThread();
            for (int i = 0; i < 1000; i++)
            {
                _ = SendWith(channel);
                _ = Receive(channel);
            }
            long after = GC.GetAllocatedBytesForCurrentThread();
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
    private static Exception? RunWithDisposeHook(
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
            Assert.True(entered.Wait(TimeSpan.FromSeconds(20)));
            dispose();
            release.Set();
            Assert.True(thread.Join(TimeSpan.FromSeconds(20)));
            return failure;
        }
        finally
        {
            SessionTestHooks.Hit = null;
        }
    }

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
