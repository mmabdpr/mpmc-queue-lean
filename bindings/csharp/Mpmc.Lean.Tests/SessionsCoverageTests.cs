// Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
// SPDX-License-Identifier: CPAL-1.0

// IDE0350 suggests removing explicit lambda parameter types, but a lambda
// containing ref or out parameters must use explicit types for every
// parameter (CS0748). The diagnostic is a false positive for these hooks.
#pragma warning disable IDE0350

using System.Diagnostics.CodeAnalysis;
using System.Reflection;
using NUnit.Framework;

namespace Mpmc.Lean.Tests;

/// <summary>Exercises session state transitions, cleanup failures, and defensive guards.</summary>
/// <remarks>
/// State-transition tests inject a state-change hook for the duration of the
/// exercised operation. The hook setup and the operation form the Act phase;
/// every observation is checked in the Assert phase.
/// </remarks>
[SuppressMessage("Design", "CA1515:Consider making public types internal",
    Justification = "NUnit discovers public test fixtures; the test assembly is not a shipped API.")]
public sealed class SessionsCoverageTests
{
    private static ShmOptions Options()
    {
        return new ShmOptions(8, 64, ShmPeers.SameUid);
    }

    /// <summary>Verifies the session word helpers handle stale and requested states.</summary>
    [Test]
    public void SessionWordHelpersHandleStaleAndRequestedStates()
    {
        // Act
        int staleWord = SessionWord.Held;
        SessionWord.Finish(ref staleWord, SessionWord.Reserving);
        int requestedFinishWord = SessionWord.Reserving | SessionWord.Request;
        SessionWord.Finish(ref requestedFinishWord, SessionWord.Reserving);
        int idleWord = SessionWord.Reserving;
        SessionWord.Finish(ref idleWord, SessionWord.Reserving);
        int rejectedPublishWord = SessionWord.Reserving | SessionWord.Request;
        bool publishRejected = SessionWord.TryPublishHeld(
            ref rejectedPublishWord,
            SessionWord.Reserving);

        int changes = 0;
        SessionWord.TestStateChanged = _ => changes++;
        try
        {
            int publishWord = SessionWord.Reserving;
            bool published = SessionWord.TryPublishHeld(ref publishWord, SessionWord.Reserving);
            int publishedWord = publishWord;
            int changeCount = changes;

            // Assert
            Assert.That(staleWord, Is.EqualTo(SessionWord.Held));
            Assert.That(requestedFinishWord, Is.EqualTo(SessionWord.Disposed | SessionWord.Request));
            Assert.That(idleWord, Is.EqualTo(SessionWord.Idle));
            Assert.That(publishRejected, Is.False);
            Assert.That(
                rejectedPublishWord,
                Is.EqualTo(SessionWord.Reserving | SessionWord.Request));
            Assert.That(published, Is.True);
            Assert.That(publishedWord, Is.EqualTo(SessionWord.Held));
            Assert.That(changeCount, Is.EqualTo(1));
        }
        finally
        {
            SessionWord.TestStateChanged = null;
        }
    }

    /// <summary>Verifies a reservation rejects operations before it owns a slot.</summary>
    [Test]
    public void ReservationRejectsOperationsInIdleState()
    {
        // Arrange
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options());
        using ReservationSession session = channel.CreateReservationSession();

        // Act
        Exception? negativePublish = TestEnvironment.CaptureException(() => session.Publish(-1));
        Exception? oversizedPublish = TestEnvironment.CaptureException(
            () => session.Publish(channel.SlotSize + 1));
        Exception? idleBuffer = TestEnvironment.CaptureException(
            () => session.WithBuffer(0, static (_, _) => { }));
        Exception? idlePublish = TestEnvironment.CaptureException(() => session.Publish(0));
        Exception? idleCancel = TestEnvironment.CaptureException(() => session.Cancel());
        session.Dispose();
        Exception? disposedReserve = TestEnvironment.CaptureException(() => session.TryReserve());
        Exception? disposedPublish = TestEnvironment.CaptureException(() => session.Publish(0));

        // Assert
        Assert.That(negativePublish, Is.TypeOf<ArgumentOutOfRangeException>());
        Assert.That(oversizedPublish, Is.TypeOf<ArgumentOutOfRangeException>());
        Assert.That(idleBuffer, Is.TypeOf<InvalidOperationException>());
        Assert.That(idlePublish, Is.TypeOf<InvalidOperationException>());
        Assert.That(idleCancel, Is.TypeOf<InvalidOperationException>());
        Assert.That(disposedReserve, Is.TypeOf<ObjectDisposedException>());
        Assert.That(disposedPublish, Is.TypeOf<ObjectDisposedException>());
    }

    /// <summary>Verifies a dispose request observed inside each transition cleans the token.</summary>
    [Test]
    public void ReservationDisposeRequestedInsideTransitionsCleansTheToken()
    {
        // Arrange
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options());

        // Act
        using ReservationSession buffer = channel.CreateReservationSession();
        ShmSendStatus bufferReserve = buffer.TryReserve();
        bool bufferDisposed = false;
        SessionWord.TestStateChanged = state =>
        {
            if (!bufferDisposed && state == SessionWord.InCallback)
            {
                bufferDisposed = true;
                buffer.Dispose();
            }
        };
        Exception? bufferFailure;
        try
        {
            bufferFailure = TestEnvironment.CaptureException(
                () => buffer.WithBuffer(0, static (_, _) => { }));
        }
        finally
        {
            SessionWord.TestStateChanged = null;
        }
        bool bufferReserved = buffer.IsReserved;

        using ReservationSession publisher = channel.CreateReservationSession();
        ShmSendStatus publisherReserve = publisher.TryReserve();
        bool publisherDisposed = false;
        SessionWord.TestStateChanged = state =>
        {
            if (!publisherDisposed && state == SessionWord.Publishing)
            {
                publisherDisposed = true;
                publisher.Dispose();
            }
        };
        Exception? publishFailure;
        try
        {
            publishFailure = TestEnvironment.CaptureException(() => publisher.Publish(1));
        }
        finally
        {
            SessionWord.TestStateChanged = null;
        }
        bool publisherReserved = publisher.IsReserved;

        using ReservationSession canceller = channel.CreateReservationSession();
        ShmSendStatus cancellerReserve = canceller.TryReserve();
        bool cancellerDisposed = false;
        SessionWord.TestStateChanged = state =>
        {
            if (!cancellerDisposed && state == SessionWord.Cancelling)
            {
                cancellerDisposed = true;
                canceller.Dispose();
            }
        };
        Exception? cancelFailure;
        try
        {
            cancelFailure = TestEnvironment.CaptureException(() => canceller.Cancel());
        }
        finally
        {
            SessionWord.TestStateChanged = null;
        }
        bool cancellerReserved = canceller.IsReserved;

        // Assert
        Assert.That(bufferReserve, Is.EqualTo(ShmSendStatus.Ok));
        Assert.That(bufferFailure, Is.TypeOf<ObjectDisposedException>());
        Assert.That(bufferReserved, Is.False);
        Assert.That(publisherReserve, Is.EqualTo(ShmSendStatus.Ok));
        Assert.That(publishFailure, Is.TypeOf<ObjectDisposedException>());
        Assert.That(publisherReserved, Is.False);
        Assert.That(cancellerReserve, Is.EqualTo(ShmSendStatus.Ok));
        Assert.That(cancelFailure, Is.TypeOf<ObjectDisposedException>());
        Assert.That(cancellerReserved, Is.False);
    }

    /// <summary>Verifies publish maps every native outcome and rejects fatal statuses.</summary>
    [Test]
    public void ReservationPublishMapsNativeStatuses()
    {
        // Arrange
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options());
        using NativeHookScope hooks = new();

        // Act
        using ReservationSession failed = channel.CreateReservationSession();
        ShmSendStatus failedReserve = failed.TryReserve();
        Interop.NativeMethods.TestHooks.ShmPublish =
            (nint _, ref Interop.ShmTicket _, ulong _) => (int)ShmStatus.NoBuffer;
        ShmSendResult result = failed.Publish(1);
        bool failedReserved = failed.IsReserved;

        Interop.NativeMethods.TestHooks.ShmPublish = null;

        List<(ShmStatus Status, ShmSendStatus Reserve, Exception? Failure, bool Reserved)> fatal = [];
        foreach (ShmStatus status in new[] { ShmStatus.Invalid, ShmStatus.Forked })
        {
            using ReservationSession fatalSession = channel.CreateReservationSession();
            ShmSendStatus fatalReserve = fatalSession.TryReserve();
            Interop.NativeMethods.TestHooks.ShmPublish =
                (nint _, ref Interop.ShmTicket _, ulong _) => (int)status;
            Exception? failure = TestEnvironment.CaptureException(() => fatalSession.Publish(1));
            fatal.Add((status, fatalReserve, failure, fatalSession.IsReserved));
            Interop.NativeMethods.TestHooks.ShmPublish = null;
        }

        // Assert
        Assert.That(failedReserve, Is.EqualTo(ShmSendStatus.Ok));
        Assert.That(result.Disposition, Is.EqualTo(ShmSendDisposition.Failed));
        Assert.That(result.Status, Is.EqualTo(ShmSendStatus.NoBuffer));
        Assert.That(result.Cleanup, Is.EqualTo(ShmCleanupOutcome.Unknown));
        Assert.That(result.CleanupStatus, Is.EqualTo(ShmStatus.Ok));
        Assert.That(failedReserved, Is.False);
        foreach ((ShmStatus _, ShmSendStatus reserve, Exception? failure, bool reserved) in fatal)
        {
            Assert.That(reserve, Is.EqualTo(ShmSendStatus.Ok));
            Assert.That(failure, Is.TypeOf<InvalidOperationException>());
            Assert.That(reserved, Is.False);
        }
    }

    /// <summary>Verifies cancel maps cleanup failures and rejects fatal statuses.</summary>
    [Test]
    public void ReservationCancelMapsNativeStatuses()
    {
        // Arrange
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options());
        using NativeHookScope hooks = new();

        // Act
        using ReservationSession failed = channel.CreateReservationSession();
        ShmSendStatus failedReserve = failed.TryReserve();
        Interop.NativeMethods.TestHooks.ShmCancel =
            (nint _, ref Interop.ShmTicket _) => (int)ShmStatus.NoBuffer;
        ShmSendResult result = failed.Cancel();
        long recycleFailures = channel.RecycleFailures;
        bool failedReserved = failed.IsReserved;

        Interop.NativeMethods.TestHooks.ShmCancel = null;

        List<(ShmSendStatus Reserve, Exception? Failure, bool Reserved)> fatal = [];
        foreach (ShmStatus status in new[] { ShmStatus.Invalid, ShmStatus.Forked })
        {
            using ReservationSession fatalSession = channel.CreateReservationSession();
            ShmSendStatus fatalReserve = fatalSession.TryReserve();
            Interop.NativeMethods.TestHooks.ShmCancel =
                (nint _, ref Interop.ShmTicket _) => (int)status;
            Exception? failure = TestEnvironment.CaptureException(() => fatalSession.Cancel());
            fatal.Add((fatalReserve, failure, fatalSession.IsReserved));
            Interop.NativeMethods.TestHooks.ShmCancel = null;
        }

        // Assert
        Assert.That(failedReserve, Is.EqualTo(ShmSendStatus.Ok));
        Assert.That(result.IsCanceled, Is.True);
        Assert.That(result.Cleanup, Is.EqualTo(ShmCleanupOutcome.Failed));
        Assert.That(result.CleanupStatus, Is.EqualTo(ShmStatus.NoBuffer));
        Assert.That(recycleFailures, Is.EqualTo(1));
        Assert.That(failedReserved, Is.False);
        foreach ((ShmSendStatus reserve, Exception? failure, bool reserved) in fatal)
        {
            Assert.That(reserve, Is.EqualTo(ShmSendStatus.Ok));
            Assert.That(failure, Is.TypeOf<InvalidOperationException>());
            Assert.That(reserved, Is.False);
        }
    }

    /// <summary>Verifies reserve failures map recoverable statuses and reject fatal ones.</summary>
    [Test]
    public void ReservationReserveMapsNativeStatuses()
    {
        // Arrange
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options());
        using NativeHookScope hooks = new();
        using ReservationSession session = channel.CreateReservationSession();

        // Act
        Interop.NativeMethods.TestHooks.ShmTryReserve = ReserveStatus(ShmStatus.NoBuffer);
        ShmSendStatus noBuffer = session.TryReserve();
        Interop.NativeMethods.TestHooks.ShmTryReserve = ReserveStatus(ShmStatus.Invalid);
        Exception? invalid = TestEnvironment.CaptureException(() => session.TryReserve());
        bool invalidReserved = session.IsReserved;
        Interop.NativeMethods.TestHooks.ShmTryReserve = ReserveStatus(ShmStatus.Forked);
        Exception? forked = TestEnvironment.CaptureException(() => session.TryReserve());
        bool forkedReserved = session.IsReserved;

        // Assert
        Assert.That(noBuffer, Is.EqualTo(ShmSendStatus.NoBuffer));
        Assert.That(invalid, Is.TypeOf<InvalidOperationException>());
        Assert.That(invalidReserved, Is.False);
        Assert.That(forked, Is.TypeOf<InvalidOperationException>());
        Assert.That(forkedReserved, Is.False);
    }

    /// <summary>Verifies held cleanup falls back to abandonment after channel disposal.</summary>
    [Test]
    public void ReservationCleanupAfterChannelDisposalAbandonsTheToken()
    {
        // Arrange
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options());
        using ReservationSession session = channel.CreateReservationSession();

        // Act
        ShmSendStatus reserve = session.TryReserve();
        channel.Dispose();
        session.Dispose();
        bool reserved = session.IsReserved;

        // Assert
        Assert.That(reserve, Is.EqualTo(ShmSendStatus.Ok));
        Assert.That(reserved, Is.False);
    }

    /// <summary>Verifies dispose and callback cleanup recycle failures are counted.</summary>
    [Test]
    public void ReservationCleanupFailuresAreCounted()
    {
        // Arrange
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options());
        using NativeHookScope hooks = new();

        // Act
        using ReservationSession disposed = channel.CreateReservationSession();
        ShmSendStatus disposedReserve = disposed.TryReserve();
        Interop.NativeMethods.TestHooks.ShmCancel =
            (nint _, ref Interop.ShmTicket _) => (int)ShmStatus.NoBuffer;
        disposed.Dispose();
        bool disposedReserved = disposed.IsReserved;
        long afterDispose = channel.RecycleFailures;

        Interop.NativeMethods.TestHooks.ShmCancel = null;

        using ReservationSession callback = channel.CreateReservationSession();
        ShmSendStatus callbackReserve = callback.TryReserve();
        Interop.NativeMethods.TestHooks.ShmCancel =
            (nint _, ref Interop.ShmTicket _) => (int)ShmStatus.NoBuffer;
        Exception? callbackFailure = TestEnvironment.CaptureException(
            () => callback.WithBuffer(0, static (_, _) =>
                throw new InvalidOperationException("writer failed")));
        bool callbackReserved = callback.IsReserved;
        long afterCallback = channel.RecycleFailures;

        // Assert
        Assert.That(disposedReserve, Is.EqualTo(ShmSendStatus.Ok));
        Assert.That(disposedReserved, Is.False);
        Assert.That(afterDispose, Is.EqualTo(1));
        Assert.That(callbackReserve, Is.EqualTo(ShmSendStatus.Ok));
        Assert.That(callbackFailure, Is.TypeOf<InvalidOperationException>());
        Assert.That(callbackReserved, Is.False);
        Assert.That(afterCallback, Is.EqualTo(2));
    }

    /// <summary>Verifies defensive no-token guards return without touching the channel.</summary>
    [Test]
    public void ReservationNoTokenGuardsReturn()
    {
        // Arrange
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options());
        using ReservationSession session = channel.CreateReservationSession();

        // Act
        InvokePrivate(session, "CancelToken");
        InvokePrivate(session, "CancelTokenLeased");
        InvokePrivate(session, "FinishCallback", true);
        bool reserved = session.IsReserved;

        // Assert
        Assert.That(reserved, Is.False);
    }

    /// <summary>Verifies a held reservation releases its slot when disposed.</summary>
    [Test]
    public void ReservationDisposeReleasesHeldSlot()
    {
        // Arrange
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options());
        using ReservationSession session = channel.CreateReservationSession();

        // Act
        ShmSendStatus reserve = session.TryReserve();
        session.Dispose();
        bool reserved = session.IsReserved;
        bool sent = channel.TrySend([1]).IsPublished;

        // Assert
        Assert.That(reserve, Is.EqualTo(ShmSendStatus.Ok));
        Assert.That(reserved, Is.False);
        Assert.That(sent, Is.True);
    }

    /// <summary>Verifies a receive session rejects operations before it owns a message.</summary>
    [Test]
    public void ReceiveRejectsOperationsInIdleState()
    {
        // Arrange
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options());
        using ReceiveSession session = channel.CreateReceiveSession();

        // Act
        int payloadLength = session.PayloadLength;
        Exception? idlePayload = TestEnvironment.CaptureException(
            () => session.WithPayload(0, static (_, _) => { }));
        Exception? idleRelease = TestEnvironment.CaptureException(() => session.Release());
        session.Dispose();
        Exception? disposedReceive = TestEnvironment.CaptureException(() => session.TryReceive());

        // Assert
        Assert.That(payloadLength, Is.EqualTo(0));
        Assert.That(idlePayload, Is.TypeOf<InvalidOperationException>());
        Assert.That(idleRelease, Is.TypeOf<InvalidOperationException>());
        Assert.That(disposedReceive, Is.TypeOf<ObjectDisposedException>());
    }

    /// <summary>Verifies corrupt native messages are released and counted on failure.</summary>
    [Test]
    public void ReceiveCorruptMessagesAreReleasedAndCounted()
    {
        // Arrange
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options());
        using ReceiveSession session = channel.CreateReceiveSession();
        using NativeHookScope hooks = new();

        // Act
        Interop.NativeMethods.TestHooks.ShmTryRecv = ReceiveMessage(0, 0);
        Interop.NativeMethods.TestHooks.ShmRelease =
            (nint _, ref Interop.ShmMessage _) => (int)ShmStatus.Ok;
        ShmReceiveStatus zeroData = session.TryReceive();

        Interop.NativeMethods.TestHooks.ShmTryRecv = ReceiveMessage(1, (ulong)channel.SlotSize + 1);
        ShmReceiveStatus oversized = session.TryReceive();

        Interop.NativeMethods.TestHooks.ShmTryRecv = ReceiveMessage(1, (ulong)int.MaxValue + 1);
        Interop.NativeMethods.TestHooks.ShmRelease =
            (nint _, ref Interop.ShmMessage _) => (int)ShmStatus.NoBuffer;
        ShmReceiveStatus failedRelease = session.TryReceive();
        long recycleFailures = channel.RecycleFailures;

        // Assert
        Assert.That(zeroData, Is.EqualTo(ShmReceiveStatus.Corrupt));
        Assert.That(oversized, Is.EqualTo(ShmReceiveStatus.Corrupt));
        Assert.That(failedRelease, Is.EqualTo(ShmReceiveStatus.Corrupt));
        Assert.That(recycleFailures, Is.EqualTo(1));
    }

    /// <summary>Verifies receive maps every unavailable status and rejects invalid.</summary>
    [Test]
    public void ReceiveMapsNativeStatuses()
    {
        // Arrange
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options());
        using ReceiveSession session = channel.CreateReceiveSession();
        using NativeHookScope hooks = new();

        // Act
        ShmReceiveStatus empty = ReceiveStatus(session, ShmStatus.Empty);
        ShmReceiveStatus removed = ReceiveStatus(session, ShmStatus.Removed);
        ShmReceiveStatus corrupt = ReceiveStatus(session, ShmStatus.Corrupt);
        ShmReceiveStatus forked = ReceiveStatus(session, ShmStatus.Forked);
        ShmReceiveStatus exhausted = ReceiveStatus(session, ShmStatus.Exhausted);
        Interop.NativeMethods.TestHooks.ShmTryRecv = ReceiveStatusHook(ShmStatus.Invalid);
        Exception? invalid = TestEnvironment.CaptureException(() => session.TryReceive());
        bool hasMessage = session.HasMessage;

        // Assert
        Assert.That(empty, Is.EqualTo(ShmReceiveStatus.Empty));
        Assert.That(removed, Is.EqualTo(ShmReceiveStatus.Removed));
        Assert.That(corrupt, Is.EqualTo(ShmReceiveStatus.Corrupt));
        Assert.That(forked, Is.EqualTo(ShmReceiveStatus.Forked));
        Assert.That(exhausted, Is.EqualTo(ShmReceiveStatus.Exhausted));
        Assert.That(invalid, Is.TypeOf<InvalidOperationException>());
        Assert.That(hasMessage, Is.False);
    }

    /// <summary>Verifies dispose requests observed inside receive transitions clean the token.</summary>
    [Test]
    public void ReceiveDisposeRequestedInsideTransitionsCleansTheToken()
    {
        // Arrange
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options());

        // Act
        using ReceiveSession payload = channel.CreateReceiveSession();
        bool payloadSent = channel.TrySend([1]).IsPublished;
        ShmReceiveStatus payloadReceive = payload.TryReceive();
        bool payloadDisposed = false;
        SessionWord.TestStateChanged = state =>
        {
            if (!payloadDisposed && state == SessionWord.InCallback)
            {
                payloadDisposed = true;
                payload.Dispose();
            }
        };
        Exception? payloadFailure;
        try
        {
            payloadFailure = TestEnvironment.CaptureException(
                () => payload.WithPayload(0, static (_, _) => { }));
        }
        finally
        {
            SessionWord.TestStateChanged = null;
        }
        bool payloadHasMessage = payload.HasMessage;

        using ReceiveSession release = channel.CreateReceiveSession();
        bool releaseSent = channel.TrySend([2]).IsPublished;
        ShmReceiveStatus releaseReceive = release.TryReceive();
        bool releaseDisposed = false;
        SessionWord.TestStateChanged = state =>
        {
            if (!releaseDisposed && state == SessionWord.Releasing)
            {
                releaseDisposed = true;
                release.Dispose();
            }
        };
        Exception? releaseFailure;
        try
        {
            releaseFailure = TestEnvironment.CaptureException(() => release.Release());
        }
        finally
        {
            SessionWord.TestStateChanged = null;
        }
        bool releaseHasMessage = release.HasMessage;

        // Assert
        Assert.That(payloadSent, Is.True);
        Assert.That(payloadReceive, Is.EqualTo(ShmReceiveStatus.Ok));
        Assert.That(payloadFailure, Is.TypeOf<ObjectDisposedException>());
        Assert.That(payloadHasMessage, Is.False);
        Assert.That(releaseSent, Is.True);
        Assert.That(releaseReceive, Is.EqualTo(ShmReceiveStatus.Ok));
        Assert.That(releaseFailure, Is.TypeOf<ObjectDisposedException>());
        Assert.That(releaseHasMessage, Is.False);
    }

    /// <summary>Verifies release maps cleanup failures and rejects fatal statuses.</summary>
    [Test]
    public void ReceiveReleaseMapsNativeStatuses()
    {
        // Arrange
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options());
        using NativeHookScope hooks = new();

        // Act
        using ReceiveSession failed = channel.CreateReceiveSession();
        bool failedSent = channel.TrySend([1]).IsPublished;
        ShmReceiveStatus failedReceive = failed.TryReceive();
        Interop.NativeMethods.TestHooks.ShmRelease =
            (nint _, ref Interop.ShmMessage _) => (int)ShmStatus.NoBuffer;
        ShmReceiveResult result = failed.Release();
        long recycleFailures = channel.RecycleFailures;
        bool failedHasMessage = failed.HasMessage;

        Interop.NativeMethods.TestHooks.ShmRelease = null;

        List<(bool Sent, ShmReceiveStatus Receive, Exception? Failure, bool HasMessage)> fatal = [];
        foreach (ShmStatus status in new[] { ShmStatus.Invalid, ShmStatus.Forked })
        {
            using ReceiveSession fatalSession = channel.CreateReceiveSession();
            bool sent = channel.TrySend([2]).IsPublished;
            ShmReceiveStatus receive = fatalSession.TryReceive();
            Interop.NativeMethods.TestHooks.ShmRelease =
                (nint _, ref Interop.ShmMessage _) => (int)status;
            Exception? failure = TestEnvironment.CaptureException(() => fatalSession.Release());
            fatal.Add((sent, receive, failure, fatalSession.HasMessage));
            Interop.NativeMethods.TestHooks.ShmRelease = null;
        }

        // Assert
        Assert.That(failedSent, Is.True);
        Assert.That(failedReceive, Is.EqualTo(ShmReceiveStatus.Ok));
        Assert.That(result.IsDelivered, Is.True);
        Assert.That(result.Cleanup, Is.EqualTo(ShmCleanupOutcome.Failed));
        Assert.That(result.CleanupStatus, Is.EqualTo(ShmStatus.NoBuffer));
        Assert.That(recycleFailures, Is.EqualTo(1));
        Assert.That(failedHasMessage, Is.False);
        foreach ((bool sent, ShmReceiveStatus receive, Exception? failure, bool hasMessage) in fatal)
        {
            Assert.That(sent, Is.True);
            Assert.That(receive, Is.EqualTo(ShmReceiveStatus.Ok));
            Assert.That(failure, Is.TypeOf<InvalidOperationException>());
            Assert.That(hasMessage, Is.False);
        }
    }

    /// <summary>Verifies held disposal releases or abandons the message as appropriate.</summary>
    [Test]
    public void ReceiveDisposeReleasesOrAbandonsHeldMessage()
    {
        // Arrange
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options());

        // Act
        using ReceiveSession released = channel.CreateReceiveSession();
        bool releasedSent = channel.TrySend([1]).IsPublished;
        ShmReceiveStatus releasedReceive = released.TryReceive();
        released.Dispose();
        bool releasedHasMessage = released.HasMessage;

        using ReceiveSession counted = channel.CreateReceiveSession();
        bool countedSent = channel.TrySend([2]).IsPublished;
        ShmReceiveStatus countedReceive = counted.TryReceive();
        using NativeHookScope hooks = new();
        Interop.NativeMethods.TestHooks.ShmRelease =
            (nint _, ref Interop.ShmMessage _) => (int)ShmStatus.NoBuffer;
        counted.Dispose();
        bool countedHasMessage = counted.HasMessage;
        long recycleFailures = channel.RecycleFailures;

        ReceiveSession abandoned = channel.CreateReceiveSession();
        bool abandonedSent = channel.TrySend([3]).IsPublished;
        ShmReceiveStatus abandonedReceive = abandoned.TryReceive();
        channel.Dispose();
        abandoned.Dispose();
        bool abandonedHasMessage = abandoned.HasMessage;

        // Assert
        Assert.That(releasedSent, Is.True);
        Assert.That(releasedReceive, Is.EqualTo(ShmReceiveStatus.Ok));
        Assert.That(releasedHasMessage, Is.False);
        Assert.That(countedSent, Is.True);
        Assert.That(countedReceive, Is.EqualTo(ShmReceiveStatus.Ok));
        Assert.That(countedHasMessage, Is.False);
        Assert.That(recycleFailures, Is.EqualTo(1));
        Assert.That(abandonedSent, Is.True);
        Assert.That(abandonedReceive, Is.EqualTo(ShmReceiveStatus.Ok));
        Assert.That(abandonedHasMessage, Is.False);
    }

    /// <summary>Verifies no-token receive cleanup guards return without native calls.</summary>
    [Test]
    public void ReceiveNoTokenGuardsReturn()
    {
        // Arrange
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options());
        using ReceiveSession session = channel.CreateReceiveSession();

        // Act
        InvokePrivate(session, "ReleaseToken");
        InvokePrivate(session, "ReleaseTokenLeased");
        InvokePrivate(session, "FinishCallback", true);
        bool hasMessage = session.HasMessage;

        // Assert
        Assert.That(hasMessage, Is.False);
    }

    /// <summary>Verifies a held receive token with no token flag is abandoned on dispose.</summary>
    [Test]
    public void ReceiveHeldMessageWithoutTokenIsAbandoned()
    {
        // Arrange
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options());
        using ReceiveSession session = channel.CreateReceiveSession();

        // Act
        bool sent = channel.TrySend([1]).IsPublished;
        ShmReceiveStatus receive = session.TryReceive();
        SetField(session, "_hasToken", false);
        int payloadLength = session.PayloadLength;
        session.Dispose();
        bool hasMessage = session.HasMessage;

        // Assert
        Assert.That(sent, Is.True);
        Assert.That(receive, Is.EqualTo(ShmReceiveStatus.Ok));
        Assert.That(payloadLength, Is.EqualTo(0));
        Assert.That(hasMessage, Is.False);
    }

    /// <summary>Verifies callback release cleanup counts a failed recycle.</summary>
    [Test]
    public void ReceiveCallbackReleaseFailureIsCounted()
    {
        // Arrange
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options());
        using ReceiveSession session = channel.CreateReceiveSession();
        using NativeHookScope hooks = new();

        // Act
        bool sent = channel.TrySend([1]).IsPublished;
        ShmReceiveStatus receive = session.TryReceive();
        Interop.NativeMethods.TestHooks.ShmRelease =
            (nint _, ref Interop.ShmMessage _) => (int)ShmStatus.NoBuffer;
        int callbackLength = 0;
        Exception? failure = TestEnvironment.CaptureException(
            () => session.WithPayload(0, (_, _) =>
            {
                callbackLength = session.PayloadLength;
                throw new InvalidOperationException("reader failed");
            }));
        bool hasMessage = session.HasMessage;
        long recycleFailures = channel.RecycleFailures;

        // Assert
        Assert.That(sent, Is.True);
        Assert.That(receive, Is.EqualTo(ShmReceiveStatus.Ok));
        Assert.That(failure, Is.TypeOf<InvalidOperationException>());
        Assert.That(callbackLength, Is.EqualTo(1));
        Assert.That(hasMessage, Is.False);
        Assert.That(recycleFailures, Is.EqualTo(1));
    }

    private static Interop.NativeMethods.ShmTryReserveHook ReserveStatus(ShmStatus status)
    {
        return (nint _, out nint buffer, out ulong capacity, out Interop.ShmTicket ticket) =>
        {
            buffer = 0;
            capacity = 0;
            ticket = default;
            return (int)status;
        };
    }

    private static Interop.NativeMethods.ShmTryRecvHook ReceiveMessage(nint data, ulong length)
    {
        return (nint _, out Interop.ShmMessage message) =>
        {
            message = new Interop.ShmMessage { Data = data, Len = length };
            return (int)ShmStatus.Ok;
        };
    }

    private static Interop.NativeMethods.ShmTryRecvHook ReceiveStatusHook(ShmStatus status)
    {
        return (nint _, out Interop.ShmMessage message) =>
        {
            message = default;
            return (int)status;
        };
    }

    private static ShmReceiveStatus ReceiveStatus(ReceiveSession session, ShmStatus status)
    {
        Interop.NativeMethods.TestHooks.ShmTryRecv = ReceiveStatusHook(status);
        return session.TryReceive();
    }

    private static void InvokePrivate(object target, string method, params object?[] arguments)
    {
        MethodInfo info = target.GetType().GetMethod(
            method,
            BindingFlags.Instance | BindingFlags.NonPublic)!;
        _ = info.Invoke(target, arguments);
    }

    private static void SetField(object target, string field, object value)
    {
        FieldInfo info = target.GetType().GetField(
            field,
            BindingFlags.Instance | BindingFlags.NonPublic)!;
        info.SetValue(target, value);
    }
}
