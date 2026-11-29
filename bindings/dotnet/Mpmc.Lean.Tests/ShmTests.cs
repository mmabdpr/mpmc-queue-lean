// Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
// SPDX-License-Identifier: CPAL-1.0

using Xunit;

namespace Mpmc.Lean.Tests;

public sealed class ShmTests
{
    private static ShmOptions Options(int slots = 16, int slotSize = 64) =>
        new(slots, slotSize, ShmPeers.SameUid);

    [Fact]
    public void CopySendAndZeroCopyReceive()
    {
        string name = TestEnvironment.NewChannelName();
        try
        {
            using var channel = ShmChannel.Connect(name, Options());
            Assert.Equal(16, channel.Capacity);
            Assert.Equal(64, channel.SlotSize);
            Assert.True(channel.Generation.Value != 0);

            var sent = channel.TrySend([1, 2, 3, 4]);
            Assert.True(sent.IsPublished);

            var capture = new Capture();
            var received = channel.TryReceive(
                capture,
                static (Capture c, ReadOnlySpan<byte> bytes) => c.Bytes = bytes.ToArray());
            Assert.Equal(ShmReceiveStatus.Ok, received.Status);
            Assert.True(received.IsDelivered);
            Assert.Equal(new byte[] { 1, 2, 3, 4 }, capture.Bytes);
        }
        finally
        {
            _ = ShmChannel.Remove(name);
        }
    }

    [Fact]
    public void ZeroCopySendEmptyMessageAndTooLarge()
    {
        string name = TestEnvironment.NewChannelName();
        try
        {
            using var channel = ShmChannel.Connect(name, Options(slotSize: 8));
            var sent = channel.TrySendWith(
                0,
                static (int _, Span<byte> slot) =>
                {
                    slot[0] = 0xAB;
                    slot[1] = 0xCD;
                    return ShmWriteDecision.Publish(2);
                });
            Assert.True(sent.IsPublished);

            var capture = new Capture();
            var received = channel.TryReceive(
                capture,
                static (Capture c, ReadOnlySpan<byte> bytes) => c.Bytes = bytes.ToArray());
            Assert.Equal(ShmReceiveStatus.Ok, received.Status);
            Assert.Equal(new byte[] { 0xAB, 0xCD }, capture.Bytes);

            var empty = channel.TrySend(ReadOnlySpan<byte>.Empty);
            Assert.True(empty.IsPublished);
            var emptyCapture = new Capture();
            Assert.Equal(
                ShmReceiveStatus.Ok,
                channel.TryReceive(emptyCapture,
                    static (Capture c, ReadOnlySpan<byte> bytes) => c.Bytes = bytes.ToArray()).Status);
            Assert.Empty(emptyCapture.Bytes!);

            var tooLarge = channel.TrySend(new byte[9]);
            Assert.Equal(ShmSendDisposition.Failed, tooLarge.Disposition);
            Assert.Equal(ShmSendStatus.TooLarge, tooLarge.Status);
        }
        finally
        {
            _ = ShmChannel.Remove(name);
        }
    }

    [Fact]
    public void TrustMustBeDeclaredAndNamesAreStrict()
    {
        string name = TestEnvironment.NewChannelName();
        try
        {
            var status = ConnectStatus(name, new ShmOptions(4, 8));
            Assert.Equal(ShmStatus.TrustNotDeclared, status);

            Assert.Equal(ShmStatus.InvalidName, ConnectStatus("", Options()));
            Assert.Equal(ShmStatus.InvalidName, ConnectStatus("a/b", Options()));
            Assert.Equal(ShmStatus.InvalidName, ConnectStatus("..", Options()));
            string maximal = new string('m', 200);
            Assert.Equal(ShmStatus.Ok, ConnectStatus(maximal, Options()));
            Assert.Equal(ShmStatus.InvalidName, ConnectStatus(new string('x', 201), Options()));
            Assert.Equal(ShmStatus.InvalidName, ConnectStatus("\uD800", Options()));
            Assert.Equal(ShmStatus.InvalidConfig, ConnectStatus(name, new ShmOptions(3, 8, ShmPeers.SameUid)));
            Assert.Equal(ShmStatus.InvalidConfig, ConnectStatus(name, new ShmOptions(4, 0, ShmPeers.SameUid)));
        }
        finally
        {
            _ = ShmChannel.Remove(name);
        }
    }

    [Fact]
    public void RemoveRetiresLiveHolderAndGenerationChanges()
    {
        string name = TestEnvironment.NewChannelName();
        try
        {
            using var channel = ShmChannel.Connect(name, Options());
            var generation = channel.Generation;
            Assert.Equal(ShmStatus.Ok, ShmChannel.Remove(name));
            var removed = channel.TrySend([1]);
            Assert.Equal(ShmSendDisposition.Failed, removed.Disposition);
            Assert.Equal(ShmSendStatus.Removed, removed.Status);

            channel.Dispose();
            using var recreated = ShmChannel.Connect(name, Options());
            Assert.NotEqual(generation, recreated.Generation);
        }
        finally
        {
            _ = ShmChannel.Remove(name);
        }
    }

    [Fact]
    public void CopyOutReceiveAndSessions()
    {
        string name = TestEnvironment.NewChannelName();
        try
        {
            using var channel = ShmChannel.Connect(name, Options());
            Assert.True(channel.TrySend([10, 20, 30]).IsPublished);
            byte[] destination = new byte[channel.SlotSize];
            var received = channel.TryReceive(destination, out int length);
            Assert.Equal(ShmReceiveStatus.Ok, received.Status);
            Assert.Equal(3, length);
            Assert.Equal(new byte[] { 10, 20, 30 }, destination[..length]);

            using var reservation = channel.CreateReservationSession();
            Assert.Equal(ShmSendStatus.Ok, reservation.TryReserve());
            Assert.True(reservation.IsReserved);
            reservation.WithBuffer(
                7,
                static (int value, Span<byte> slot) =>
                {
                    slot[0] = (byte)value;
                    slot[1] = 9;
                });
            var published = reservation.Publish(2);
            Assert.True(published.IsPublished);

            using var receiver = channel.CreateReceiveSession();
            Assert.Equal(ShmReceiveStatus.Ok, receiver.TryReceive());
            Assert.True(receiver.HasMessage);
            Assert.Equal(2, receiver.PayloadLength);
            receiver.WithPayload(
                0,
                static (int _, ReadOnlySpan<byte> bytes) => Assert.Equal(2, bytes.Length));
            var released = receiver.Release();
            Assert.True(released.IsDelivered);
            Assert.Equal(ShmCleanupOutcome.Succeeded, released.Cleanup);
        }
        finally
        {
            _ = ShmChannel.Remove(name);
        }
    }

    [Fact]
    public void SessionCallbackExceptionCleansAndLeavesSessionReusable()
    {
        string name = TestEnvironment.NewChannelName();
        try
        {
            using var channel = ShmChannel.Connect(name, Options());
            using var reservation = channel.CreateReservationSession();
            Assert.Equal(ShmSendStatus.Ok, reservation.TryReserve());
            Assert.Throws<InvalidOperationException>(
                () => reservation.WithBuffer(0, static (int _, Span<byte> _) =>
                    throw new InvalidOperationException("writer failed")));
            Assert.False(reservation.IsReserved);
            Assert.Equal(ShmSendStatus.Ok, reservation.TryReserve());
            Assert.True(reservation.Cancel().IsCanceled);

            Assert.True(channel.TrySend([1, 2]).IsPublished);
            using var receiver = channel.CreateReceiveSession();
            Assert.Equal(ShmReceiveStatus.Ok, receiver.TryReceive());
            Assert.Throws<InvalidOperationException>(
                () => receiver.WithPayload(0, static (int _, ReadOnlySpan<byte> _) =>
                    throw new InvalidOperationException("reader failed")));
            Assert.False(receiver.HasMessage);
            Assert.Equal(ShmReceiveStatus.Empty, receiver.TryReceive());
        }
        finally
        {
            _ = ShmChannel.Remove(name);
        }
    }

    [Fact]
    public async Task SessionDisposeDuringBlockedCallbackIsDeferred()
    {
        string name = TestEnvironment.NewChannelName();
        try
        {
            using var channel = ShmChannel.Connect(name, Options());
            Assert.True(channel.TrySend([1]).IsPublished);
            using var receiver = channel.CreateReceiveSession();
            Assert.Equal(ShmReceiveStatus.Ok, receiver.TryReceive());
            using var entered = new ManualResetEventSlim();
            using var release = new ManualResetEventSlim();
            var task = Task.Run(() =>
            {
                receiver.WithPayload(
                    0,
                    (int _, ReadOnlySpan<byte> _) =>
                    {
                        entered.Set();
                        release.Wait();
                    });
            });
            await Task.Run(() => Assert.True(entered.Wait(TimeSpan.FromSeconds(5))));
            receiver.Dispose();
            release.Set();
            await task.WaitAsync(TimeSpan.FromSeconds(5));
            Assert.False(receiver.HasMessage);
            Assert.Throws<ObjectDisposedException>(() => receiver.TryReceive());
        }
        finally
        {
            _ = ShmChannel.Remove(name);
        }
    }

    [Fact]
    public void AbandonedReservationDoesNotPreventChannelDisposalOrReuse()
    {
        string name = TestEnvironment.NewChannelName("cs-abandoned");
        try
        {
            using var channel = ShmChannel.Connect(name, new ShmOptions(4, 8, ShmPeers.SameUid));
            using var session = channel.CreateReservationSession();
            Assert.Equal(ShmSendStatus.Ok, session.TryReserve());
            Assert.True(session.IsReserved);

            // A held token leases the handle only for an operation, so the
            // mapping is allowed to close while the token is still outstanding.
            channel.Dispose();
            GC.KeepAlive(session);

            Assert.Throws<ObjectDisposedException>(
                () => session.WithBuffer(0, static (int _, Span<byte> _) => { }));
            session.Dispose();

            using (ShmChannel reopened = ShmChannel.Connect(
                       name,
                       new ShmOptions(4, 8, ShmPeers.SameUid)))
            {
                Assert.True(reopened.TrySend([1]).IsPublished);
                Assert.Equal(ShmStatus.Ok, ShmChannel.Remove(name));
            }
        }
        finally
        {
            _ = ShmChannel.Remove(name);
        }
    }

    [Fact]
    public void HeldSessionCannotTouchNativeMemoryAfterChannelDisposal()
    {
        string name = TestEnvironment.NewChannelName("cs-held-close");
        try
        {
            var channel = ShmChannel.Connect(name, new ShmOptions(8, 8, ShmPeers.SameUid));
            using var bufferSession = channel.CreateReservationSession();
            using var publishSession = channel.CreateReservationSession();
            using var cancelSession = channel.CreateReservationSession();
            Assert.Equal(ShmSendStatus.Ok, bufferSession.TryReserve());
            Assert.Equal(ShmSendStatus.Ok, publishSession.TryReserve());
            Assert.Equal(ShmSendStatus.Ok, cancelSession.TryReserve());

            Assert.True(channel.TrySend([1, 2]).IsPublished);
            Assert.True(channel.TrySend([3, 4]).IsPublished);
            using var payloadReceiver = channel.CreateReceiveSession();
            using var releaseReceiver = channel.CreateReceiveSession();
            Assert.Equal(ShmReceiveStatus.Ok, payloadReceiver.TryReceive());
            Assert.Equal(ShmReceiveStatus.Ok, releaseReceiver.TryReceive());
            Assert.Equal(2, payloadReceiver.PayloadLength);
            Assert.Equal(2, releaseReceiver.PayloadLength);

            channel.Dispose();

            // Every operation that would dereference a held slot must fail at
            // the SafeHandle lease before touching the closed mapping.
            Assert.Throws<ObjectDisposedException>(
                () => bufferSession.WithBuffer(0, static (int _, Span<byte> slot) => slot[0] = 1));
            Assert.Throws<ObjectDisposedException>(() => publishSession.Publish(1));
            Assert.Throws<ObjectDisposedException>(() => cancelSession.Cancel());
            Assert.Throws<ObjectDisposedException>(
                () => payloadReceiver.WithPayload(0, static (int _, ReadOnlySpan<byte> _) => { }));
            Assert.Throws<ObjectDisposedException>(() => releaseReceiver.Release());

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
        finally
        {
            _ = ShmChannel.Remove(name);
        }
    }

    [Fact]
    public void HeldSessionSurvivesForcedGc()
    {
        string name = TestEnvironment.NewChannelName("cs-gc");
        try
        {
            using var channel = ShmChannel.Connect(name, new ShmOptions(4, 8, ShmPeers.SameUid));
            using var session = channel.CreateReservationSession();
            Assert.Equal(ShmSendStatus.Ok, session.TryReserve());
            for (int i = 0; i < 3; i++)
            {
                GC.Collect();
                GC.WaitForPendingFinalizers();
            }
            Assert.True(session.IsReserved);
            Assert.True(session.Cancel().IsCanceled);
        }
        finally
        {
            _ = ShmChannel.Remove(name);
        }
    }

    [Fact]
    public void DisposeWhileReservationIsAcquiringEndsDisposed()
    {
        string name = TestEnvironment.NewChannelName("cs-reserving");
        try
        {
            using var channel = ShmChannel.Connect(name, new ShmOptions(4, 8, ShmPeers.SameUid));
            using var session = channel.CreateReservationSession();
            using var entered = new ManualResetEventSlim();
            using var release = new ManualResetEventSlim();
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
                });
                thread.IsBackground = true;
                thread.Start();
                Assert.True(entered.Wait(TimeSpan.FromSeconds(20)));
                session.Dispose();
                release.Set();
                Assert.True(thread.Join(TimeSpan.FromSeconds(20)));
                Assert.IsType<ObjectDisposedException>(failure);
                Assert.False(session.IsReserved);
            }
            finally
            {
                SessionWord.TestStateChanged = null;
            }
        }
        finally
        {
            _ = ShmChannel.Remove(name);
        }
    }

    [Fact]
    public void DisposeWhileReceiveIsAcquiringEndsDisposed()
    {
        string name = TestEnvironment.NewChannelName("cs-receiving");
        try
        {
            using var channel = ShmChannel.Connect(name, new ShmOptions(4, 8, ShmPeers.SameUid));
            Assert.True(channel.TrySend([1]).IsPublished);
            using var session = channel.CreateReceiveSession();
            using var entered = new ManualResetEventSlim();
            using var release = new ManualResetEventSlim();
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
                });
                thread.IsBackground = true;
                thread.Start();
                Assert.True(entered.Wait(TimeSpan.FromSeconds(20)));
                session.Dispose();
                release.Set();
                Assert.True(thread.Join(TimeSpan.FromSeconds(20)));
                Assert.IsType<ObjectDisposedException>(failure);
                Assert.False(session.HasMessage);
            }
            finally
            {
                SessionWord.TestStateChanged = null;
            }
        }
        finally
        {
            _ = ShmChannel.Remove(name);
        }
    }

    [Fact]
    public void DisposeAfterReservationTokenIsAcquiredCleansUp()
    {
        string name = TestEnvironment.NewChannelName("cs-reserved");
        try
        {
            using var channel = ShmChannel.Connect(name, new ShmOptions(4, 8, ShmPeers.SameUid));
            Assert.True(channel.TrySend([10]).IsPublished);
            Assert.True(channel.TrySend([11]).IsPublished);
            using var session = channel.CreateReservationSession();
            Exception? failure = RunWithDisposeHook(
                "reservation-acquired",
                () => session.TryReserve(),
                session.Dispose);
            Assert.IsType<ObjectDisposedException>(failure);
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
                Assert.Equal(2, available);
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
        finally
        {
            _ = ShmChannel.Remove(name);
        }
    }

    [Fact]
    public void DisposeBeforeReservationHeldPublicationCancelsOnce()
    {
        string name = TestEnvironment.NewChannelName("cs-before-held");
        try
        {
            using var channel = ShmChannel.Connect(name, new ShmOptions(4, 8, ShmPeers.SameUid));
            Assert.True(channel.TrySend([10]).IsPublished);
            Assert.True(channel.TrySend([11]).IsPublished);
            using var session = channel.CreateReservationSession();
            Exception? failure = RunWithDisposeHook(
                "before-reservation-held",
                () => session.TryReserve(),
                session.Dispose);
            Assert.IsType<ObjectDisposedException>(failure);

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
                Assert.Equal(2, available);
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
        finally
        {
            _ = ShmChannel.Remove(name);
        }
    }

    [Fact]
    public void DisposeBeforeReceiveHeldPublicationReleasesOnce()
    {
        string name = TestEnvironment.NewChannelName("cs-before-receive-held");
        try
        {
            using var channel = ShmChannel.Connect(name, new ShmOptions(4, 8, ShmPeers.SameUid));
            Assert.True(channel.TrySend([1]).IsPublished);
            Assert.True(channel.TrySend([6]).IsPublished);
            using var session = channel.CreateReceiveSession();
            Exception? failure = RunWithDisposeHook(
                "before-receive-held",
                () => session.TryReceive(),
                session.Dispose);
            Assert.IsType<ObjectDisposedException>(failure);

            int sent = 0;
            while (channel.TrySend([2]).IsPublished)
            {
                sent++;
            }
            Assert.Equal(3, sent);
            byte[] destination = new byte[channel.SlotSize];
            var received = channel.TryReceive(destination, out int length);
            Assert.True(received.IsDelivered);
            Assert.Equal(1, length);
            Assert.Equal(6, destination[0]);
        }
        finally
        {
            _ = ShmChannel.Remove(name);
        }
    }

    [Fact]
    public void ChannelDisposeBeforeReservationHeldRecyclesUnderTheAcquisitionLease()
    {
        string name = TestEnvironment.NewChannelName("cs-channel-before-held");
        try
        {
            using var owner = ShmChannel.Connect(name, new ShmOptions(2, 8, ShmPeers.SameUid));
            using var survivor = ShmChannel.Connect(name, new ShmOptions(2, 8, ShmPeers.SameUid));
            using var session = owner.CreateReservationSession();
            using var entered = new ManualResetEventSlim();
            using var release = new ManualResetEventSlim();
            Thread? worker = null;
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
            try
            {
                Exception? failure = null;
                worker = new Thread(() =>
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
                worker.Start();
                Assert.True(entered.Wait(TimeSpan.FromSeconds(5)));
                session.Dispose();
                owner.Dispose();
                release.Set();
                Assert.True(worker.Join(TimeSpan.FromSeconds(5)));
                Assert.IsType<ObjectDisposedException>(failure);
                Assert.Equal(0, Volatile.Read(ref hookTimedOut));

                using var first = survivor.CreateReservationSession();
                using var second = survivor.CreateReservationSession();
                Assert.Equal(ShmSendStatus.Ok, first.TryReserve());
                Assert.Equal(ShmSendStatus.Ok, second.TryReserve());
            }
            finally
            {
                release.Set();
                SessionTestHooks.Hit = null;
                _ = worker?.Join(TimeSpan.FromSeconds(5));
            }
        }
        finally
        {
            _ = ShmChannel.Remove(name);
        }
    }

    [Fact]
    public void ChannelDisposeBeforeReceiveHeldRecyclesUnderTheAcquisitionLease()
    {
        string name = TestEnvironment.NewChannelName("cs-channel-before-receive-held");
        try
        {
            using var owner = ShmChannel.Connect(name, new ShmOptions(2, 8, ShmPeers.SameUid));
            using var survivor = ShmChannel.Connect(name, new ShmOptions(2, 8, ShmPeers.SameUid));
            Assert.True(owner.TrySend([1]).IsPublished);
            using var session = owner.CreateReceiveSession();
            using var entered = new ManualResetEventSlim();
            using var release = new ManualResetEventSlim();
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
                Assert.IsType<ObjectDisposedException>(failure);
                Assert.Equal(0, Volatile.Read(ref hookTimedOut));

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
        finally
        {
            _ = ShmChannel.Remove(name);
        }
    }

    [Fact]
    public void DisposeAfterReceiveTokenIsAcquiredReturnsTheMessage()
    {
        string name = TestEnvironment.NewChannelName("cs-received");
        try
        {
            using var channel = ShmChannel.Connect(name, new ShmOptions(4, 8, ShmPeers.SameUid));
            Assert.True(channel.TrySend([7]).IsPublished);
            Assert.True(channel.TrySend([6]).IsPublished);
            using var session = channel.CreateReceiveSession();
            Exception? failure = RunWithDisposeHook(
                "receive-acquired",
                () => session.TryReceive(),
                session.Dispose);
            Assert.IsType<ObjectDisposedException>(failure);
            Assert.False(session.HasMessage);

            byte[] destination = new byte[channel.SlotSize];
            int sent = 0;
            while (channel.TrySend([8]).IsPublished)
            {
                sent++;
            }
            Assert.Equal(3, sent);
            Assert.True(channel.TryReceive(destination, out int length).IsDelivered);
            Assert.Equal(1, length);
            Assert.Equal(6, destination[0]);
        }
        finally
        {
            _ = ShmChannel.Remove(name);
        }
    }

    [Fact]
    public void DisposeDuringPublishCompletionKeepsPublishedMessage()
    {
        string name = TestEnvironment.NewChannelName("cs-publishing");
        try
        {
            using var channel = ShmChannel.Connect(name, new ShmOptions(4, 8, ShmPeers.SameUid));
            using var session = channel.CreateReservationSession();
            Assert.Equal(ShmSendStatus.Ok, session.TryReserve());
            session.WithBuffer(0, static (int _, Span<byte> slot) => slot[0] = 9);
            ShmSendResult result = default;
            Exception? failure = RunWithDisposeHook(
                "publish-complete",
                () => result = session.Publish(1),
                session.Dispose);
            Assert.Null(failure);
            Assert.True(result.IsPublished);
            Assert.False(session.IsReserved);

            byte[] destination = new byte[channel.SlotSize];
            var received = channel.TryReceive(destination, out int length);
            Assert.True(received.IsDelivered);
            Assert.Equal(1, length);
            Assert.Equal(9, destination[0]);
        }
        finally
        {
            _ = ShmChannel.Remove(name);
        }
    }

    [Fact]
    public void DisposeDuringCancelCompletionKeepsCancellationResult()
    {
        string name = TestEnvironment.NewChannelName("cs-cancelling");
        try
        {
            using var channel = ShmChannel.Connect(name, new ShmOptions(4, 8, ShmPeers.SameUid));
            using var session = channel.CreateReservationSession();
            Assert.Equal(ShmSendStatus.Ok, session.TryReserve());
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
            var received = channel.TryReceive(destination, out int length);
            Assert.True(received.IsDelivered);
            Assert.Equal(1, length);
            Assert.Equal(5, destination[0]);
        }
        finally
        {
            _ = ShmChannel.Remove(name);
        }
    }

    [Fact]
    public void DisposeDuringReleaseCompletionKeepsDeliveryResult()
    {
        string name = TestEnvironment.NewChannelName("cs-releasing");
        try
        {
            using var channel = ShmChannel.Connect(name, new ShmOptions(4, 8, ShmPeers.SameUid));
            Assert.True(channel.TrySend([3]).IsPublished);
            using var session = channel.CreateReceiveSession();
            Assert.Equal(ShmReceiveStatus.Ok, session.TryReceive());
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
        finally
        {
            _ = ShmChannel.Remove(name);
        }
    }

    [Fact]
    public void DisposeDuringCallbackExceptionCleanupPreservesException()
    {
        string name = TestEnvironment.NewChannelName("cs-callback-exception");
        try
        {
            using var channel = ShmChannel.Connect(name, new ShmOptions(4, 8, ShmPeers.SameUid));
            using var session = channel.CreateReservationSession();
            Assert.Equal(ShmSendStatus.Ok, session.TryReserve());
            Exception? failure = RunWithDisposeHook(
                "reservation-callback-exception",
                () => session.WithBuffer(0, static (int _, Span<byte> _) =>
                    throw new InvalidOperationException("writer failed")),
                session.Dispose);
            Assert.IsType<InvalidOperationException>(failure);
            Assert.Equal("writer failed", failure!.Message);
            Assert.False(session.IsReserved);

            using var next = channel.CreateReservationSession();
            Assert.Equal(ShmSendStatus.Ok, next.TryReserve());
            Assert.True(next.Cancel().IsCanceled);
        }
        finally
        {
            _ = ShmChannel.Remove(name);
        }
    }

    [Fact]
    public void AbandonedSessionAndChannelFinalizeWithoutUseAfterFree()
    {
        for (int round = 0; round < 3; round++)
        {
            string name = TestEnvironment.NewChannelName("cs-finalize");
            try
            {
                using var survivor = ShmChannel.Connect(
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
                var received = survivor.TryReceive(destination, out int length);
                Assert.True(received.IsDelivered);
                Assert.Equal(1, length);
                Assert.Equal(42, destination[0]);
            }
            finally
            {
                _ = ShmChannel.Remove(name);
            }
        }
    }

    [Fact]
    public void QueueDisposeRacesEntrantsSafely()
    {
        using var queue = new MpmcQueue(64);
        using var start = new ManualResetEventSlim();
        Thread[] threads = Enumerable.Range(0, 16).Select(unused => new Thread(() =>
        {
            start.Wait();
            while (true)
            {
                try
                {
                    _ = queue.TryPush(1);
                    _ = queue.TryPop(out ulong _);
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
        queue.Dispose();
        foreach (Thread thread in threads)
        {
            Assert.True(thread.Join(TimeSpan.FromSeconds(20)));
        }
        Assert.Throws<ObjectDisposedException>(() => queue.TryPush(1));
    }

    [Fact]
    public void ChannelDisposeRacesEntrantsSafely()
    {
        string name = TestEnvironment.NewChannelName("cs-dispose-race");
        try
        {
            var channel = ShmChannel.Connect(name, Options());
            using var start = new ManualResetEventSlim();
            byte[] payload = [1];
            byte[] destination = new byte[channel.SlotSize];
            Thread[] threads = Enumerable.Range(0, 8).Select(unused => new Thread(() =>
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
            })).ToArray();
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
            Assert.Throws<ObjectDisposedException>(() => channel.TrySend(payload));
            Assert.Throws<ObjectDisposedException>(() => channel.TryReceive(destination, out _));
        }
        finally
        {
            _ = ShmChannel.Remove(name);
        }
    }

    [Fact]
    public void SessionRejectsUseAfterChannelDisposal()
    {
        string name = TestEnvironment.NewChannelName();
        try
        {
            var channel = ShmChannel.Connect(name, Options());
            using var reservation = channel.CreateReservationSession();
            channel.Dispose();
            Assert.Throws<ObjectDisposedException>(() => reservation.TryReserve());
            using var receiver = channel.CreateReceiveSession();
            Assert.Throws<ObjectDisposedException>(() => receiver.TryReceive());
        }
        finally
        {
            _ = ShmChannel.Remove(name);
        }
    }

    [Fact]
    public void ZeroCopyWriterCanCancelOrRejectLength()
    {
        string name = TestEnvironment.NewChannelName();
        try
        {
            using var channel = ShmChannel.Connect(name, Options(slotSize: 8));
            var canceled = channel.TrySendWith(
                0,
                static (int _, Span<byte> _) => ShmWriteDecision.Cancel);
            Assert.Equal(ShmSendDisposition.Canceled, canceled.Disposition);
            Assert.False(channel.TryReceive(new byte[8], out _).IsDelivered);

            var tooLarge = channel.TrySendWith(
                0,
                static (int _, Span<byte> _) => ShmWriteDecision.Publish(9));
            Assert.Equal(ShmSendDisposition.Failed, tooLarge.Disposition);
            Assert.Equal(ShmSendStatus.TooLarge, tooLarge.Status);
            Assert.False(channel.TryReceive(new byte[8], out _).IsDelivered);
        }
        finally
        {
            _ = ShmChannel.Remove(name);
        }
    }

    [Fact]
    public void CopyPathsAlsoAvoidAllocations()
    {
#if DEBUG
        // Allocation assertions are meaningful only for optimized builds.
        return;
#endif
        string name = TestEnvironment.NewChannelName();
        try
        {
            using var channel = ShmChannel.Connect(name, Options(slotSize: 32));
            byte[] destination = new byte[channel.SlotSize];
            byte[] one = [1];
            for (int i = 0; i < 50; i++)
            {
                _ = channel.TrySend(one);
                _ = channel.TryReceive(destination, out _);
            }

            long before = GC.GetAllocatedBytesForCurrentThread();
            for (int i = 0; i < 1000; i++)
            {
                Assert.True(channel.TrySend(one).IsPublished);
                Assert.True(channel.TryReceive(destination, out _).IsDelivered);
            }
            long after = GC.GetAllocatedBytesForCurrentThread();
            Assert.Equal(0, after - before);
        }
        finally
        {
            _ = ShmChannel.Remove(name);
        }
    }

    [Fact]
    public void StatusTextCoversEveryNativeStatus()
    {
        foreach (ShmStatus status in Enum.GetValues<ShmStatus>())
        {
            string text = ShmNative.StatusText(status);
            Assert.False(string.IsNullOrWhiteSpace(text));
        }
    }

    [Fact]
    public void CopyOutRequiresSlotSizedDestination()
    {
        string name = TestEnvironment.NewChannelName();
        try
        {
            using var channel = ShmChannel.Connect(name, Options());
            Assert.Throws<ArgumentException>(() => channel.TryReceive(new byte[1], out _));
            Assert.Equal(ShmStatus.NotFound, ShmChannel.Remove(TestEnvironment.NewChannelName()));
            Assert.Equal(ShmStatus.NotFound, ShmChannel.Recover(TestEnvironment.NewChannelName()));
        }
        finally
        {
            _ = ShmChannel.Remove(name);
        }
    }

    [Fact]
    public void CallbackCanDisposeChannel()
    {
        string name = TestEnvironment.NewChannelName();
        try
        {
            var channel = ShmChannel.Connect(name, Options());
            Assert.True(channel.TrySend([1]).IsPublished);
            var result = channel.TryReceive(
                channel,
                static (ShmChannel c, ReadOnlySpan<byte> _) =>
                {
                    c.Dispose();
                    // The outer receive still holds a lease, so physical
                    // release is deferred; logical admission must still
                    // reject this new operation.
                    Assert.Throws<ObjectDisposedException>(() => c.TrySend([9]));
                });
            Assert.True(result.IsDelivered);
            Assert.Throws<ObjectDisposedException>(() => channel.TrySend([2]));
            channel.Dispose();
        }
        finally
        {
            _ = ShmChannel.Remove(name);
        }
    }

    [Fact]
    public async Task DisposalWhileCallbackBlockedKeepsPayloadMapped()
    {
        string name = TestEnvironment.NewChannelName();
        using var release = new ManualResetEventSlim();
        try
        {
            using var channel = ShmChannel.Connect(name, Options());
            Assert.True(channel.TrySend([5, 6, 7]).IsPublished);
            using var entered = new ManualResetEventSlim();
            int observed = 0;
            var task = Task.Run(() =>
            {
                var result = channel.TryReceive(
                    0,
                    (int _, ReadOnlySpan<byte> bytes) =>
                    {
                        entered.Set();
                        release.Wait();
                        observed = bytes.Length == 3
                            ? bytes[0] + bytes[1] + bytes[2]
                            : -1;
                    });
                Assert.True(result.IsDelivered);
            });

            await Task.Run(() => Assert.True(entered.Wait(TimeSpan.FromSeconds(5))));
            channel.Dispose();
            release.Set();
            await task.WaitAsync(TimeSpan.FromSeconds(5));
            Assert.Equal(5 + 6 + 7, observed);
            Assert.Throws<ObjectDisposedException>(() => channel.TrySend([8]));
        }
        finally
        {
            release.Set();
            _ = ShmChannel.Remove(name);
        }
    }

    [Fact]
    public void SessionPathsAlsoAvoidAllocations()
    {
#if DEBUG
        return;
#endif
        string name = TestEnvironment.NewChannelName();
        try
        {
            using var channel = ShmChannel.Connect(name, Options(slotSize: 32));
            using var reservation = channel.CreateReservationSession();
            using var receiver = channel.CreateReceiveSession();
            ShmBufferWriter<int> writer = static (_, slot) => slot[0] = 1;
            ShmMessageReader<int> reader = static (_, _) => { };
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
            Assert.Equal(0, after - before);
        }
        finally
        {
            _ = ShmChannel.Remove(name);
        }
    }

    [Fact]
    public void HotPathsDoNotAllocate()
    {
#if DEBUG
        return;
#endif
        string name = TestEnvironment.NewChannelName();
        try
        {
            using var channel = ShmChannel.Connect(name, Options());
            static ShmReceiveResult Receive(ShmChannel ch) =>
                ch.TryReceive(
                    0,
                    static (int _, ReadOnlySpan<byte> _) => { });
            static ShmSendResult SendWith(ShmChannel ch) =>
                ch.TrySendWith(
                    0,
                    static (int _, Span<byte> slot) =>
                    {
                        slot[0] = 1;
                        return ShmWriteDecision.Publish(1);
                    });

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
            Assert.Equal(0, after - before);
        }
        finally
        {
            _ = ShmChannel.Remove(name);
        }
    }

    [System.Runtime.CompilerServices.MethodImpl(System.Runtime.CompilerServices.MethodImplOptions.NoInlining)]
    private static WeakReference AbandonSessionAndChannel(string name)
    {
        var channel = ShmChannel.Connect(name, new ShmOptions(4, 8, ShmPeers.SameUid));
        var session = channel.CreateReservationSession();
        Assert.Equal(ShmSendStatus.Ok, session.TryReserve());
        return new WeakReference(session);
    }

    private static Exception? RunWithDisposeHook(
        string phase,
        Action operation,
        Action dispose)
    {
        using var entered = new ManualResetEventSlim();
        using var release = new ManualResetEventSlim();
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
            });
            thread.IsBackground = true;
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
