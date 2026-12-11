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
        int word = SessionWord.Held;
        SessionWord.Finish(ref word, SessionWord.Reserving);
        Assert.That(word, Is.EqualTo(SessionWord.Held));

        word = SessionWord.Reserving | SessionWord.Request;
        SessionWord.Finish(ref word, SessionWord.Reserving);
        Assert.That(word, Is.EqualTo(SessionWord.Disposed | SessionWord.Request));

        word = SessionWord.Reserving;
        SessionWord.Finish(ref word, SessionWord.Reserving);
        Assert.That(word, Is.EqualTo(SessionWord.Idle));

        word = SessionWord.Reserving | SessionWord.Request;
        Assert.That(
            SessionWord.TryPublishHeld(ref word, SessionWord.Reserving),
            Is.False);
        Assert.That(word, Is.EqualTo(SessionWord.Reserving | SessionWord.Request));

        int changes = 0;
        SessionWord.TestStateChanged = _ => changes++;
        try
        {
            word = SessionWord.Reserving;
            Assert.That(
                SessionWord.TryPublishHeld(ref word, SessionWord.Reserving),
                Is.True);
            Assert.That(word, Is.EqualTo(SessionWord.Held));
            Assert.That(changes, Is.EqualTo(1));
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
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options());
        using ReservationSession session = channel.CreateReservationSession();

        _ = Assert.Throws<ArgumentOutOfRangeException>(() => session.Publish(-1));
        _ = Assert.Throws<ArgumentOutOfRangeException>(
            () => session.Publish(channel.SlotSize + 1));
        _ = Assert.Throws<InvalidOperationException>(
            () => session.WithBuffer(0, static (_, _) => { }));
        _ = Assert.Throws<InvalidOperationException>(() => session.Publish(0));
        _ = Assert.Throws<InvalidOperationException>(() => session.Cancel());

        session.Dispose();
        _ = Assert.Throws<ObjectDisposedException>(() => session.TryReserve());
        _ = Assert.Throws<ObjectDisposedException>(() => session.Publish(0));
    }

    /// <summary>Verifies a dispose request observed inside each transition cleans the token.</summary>
    [Test]
    public void ReservationDisposeRequestedInsideTransitionsCleansTheToken()
    {
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options());

        using (ReservationSession buffer = channel.CreateReservationSession())
        {
            Assert.That(buffer.TryReserve(), Is.EqualTo(ShmSendStatus.Ok));
            bool disposed = false;
            SessionWord.TestStateChanged = state =>
            {
                if (!disposed && state == SessionWord.InCallback)
                {
                    disposed = true;
                    buffer.Dispose();
                }
            };
            try
            {
                _ = Assert.Throws<ObjectDisposedException>(
                    () => buffer.WithBuffer(0, static (_, _) => { }));
            }
            finally
            {
                SessionWord.TestStateChanged = null;
            }
            Assert.That(buffer.IsReserved, Is.False);
        }

        using (ReservationSession publisher = channel.CreateReservationSession())
        {
            Assert.That(publisher.TryReserve(), Is.EqualTo(ShmSendStatus.Ok));
            bool disposed = false;
            SessionWord.TestStateChanged = state =>
            {
                if (!disposed && state == SessionWord.Publishing)
                {
                    disposed = true;
                    publisher.Dispose();
                }
            };
            try
            {
                _ = Assert.Throws<ObjectDisposedException>(() => publisher.Publish(1));
            }
            finally
            {
                SessionWord.TestStateChanged = null;
            }
            Assert.That(publisher.IsReserved, Is.False);
        }

        using (ReservationSession canceller = channel.CreateReservationSession())
        {
            Assert.That(canceller.TryReserve(), Is.EqualTo(ShmSendStatus.Ok));
            bool disposed = false;
            SessionWord.TestStateChanged = state =>
            {
                if (!disposed && state == SessionWord.Cancelling)
                {
                    disposed = true;
                    canceller.Dispose();
                }
            };
            try
            {
                _ = Assert.Throws<ObjectDisposedException>(() => canceller.Cancel());
            }
            finally
            {
                SessionWord.TestStateChanged = null;
            }
            Assert.That(canceller.IsReserved, Is.False);
        }
    }

    /// <summary>Verifies publish maps every native outcome and rejects fatal statuses.</summary>
    [Test]
    public void ReservationPublishMapsNativeStatuses()
    {
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options());
        using NativeHookScope hooks = new();

        using (ReservationSession failed = channel.CreateReservationSession())
        {
            Assert.That(failed.TryReserve(), Is.EqualTo(ShmSendStatus.Ok));
            Interop.NativeMethods.TestHooks.ShmPublish =
                (nint _, ref Interop.ShmTicket _, ulong _) => (int)ShmStatus.NoBuffer;
            ShmSendResult result = failed.Publish(1);
            Assert.That(result.Disposition, Is.EqualTo(ShmSendDisposition.Failed));
            Assert.That(result.Status, Is.EqualTo(ShmSendStatus.NoBuffer));
            Assert.That(result.Cleanup, Is.EqualTo(ShmCleanupOutcome.Unknown));
            Assert.That(result.CleanupStatus, Is.EqualTo(ShmStatus.Ok));
            Assert.That(failed.IsReserved, Is.False);
        }

        Interop.NativeMethods.TestHooks.ShmPublish = null;

        foreach (ShmStatus status in new[] { ShmStatus.Invalid, ShmStatus.Forked })
        {
            using ReservationSession fatal = channel.CreateReservationSession();
            Assert.That(fatal.TryReserve(), Is.EqualTo(ShmSendStatus.Ok));
            Interop.NativeMethods.TestHooks.ShmPublish =
                (nint _, ref Interop.ShmTicket _, ulong _) => (int)status;
            _ = Assert.Throws<InvalidOperationException>(() => fatal.Publish(1));
            Assert.That(fatal.IsReserved, Is.False);
            Interop.NativeMethods.TestHooks.ShmPublish = null;
        }
    }

    /// <summary>Verifies cancel maps cleanup failures and rejects fatal statuses.</summary>
    [Test]
    public void ReservationCancelMapsNativeStatuses()
    {
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options());
        using NativeHookScope hooks = new();

        using (ReservationSession failed = channel.CreateReservationSession())
        {
            Assert.That(failed.TryReserve(), Is.EqualTo(ShmSendStatus.Ok));
            Interop.NativeMethods.TestHooks.ShmCancel =
                (nint _, ref Interop.ShmTicket _) => (int)ShmStatus.NoBuffer;
            ShmSendResult result = failed.Cancel();
            Assert.That(result.IsCanceled, Is.True);
            Assert.That(result.Cleanup, Is.EqualTo(ShmCleanupOutcome.Failed));
            Assert.That(result.CleanupStatus, Is.EqualTo(ShmStatus.NoBuffer));
            Assert.That(channel.RecycleFailures, Is.EqualTo(1));
            Assert.That(failed.IsReserved, Is.False);
        }

        Interop.NativeMethods.TestHooks.ShmCancel = null;

        foreach (ShmStatus status in new[] { ShmStatus.Invalid, ShmStatus.Forked })
        {
            using ReservationSession fatal = channel.CreateReservationSession();
            Assert.That(fatal.TryReserve(), Is.EqualTo(ShmSendStatus.Ok));
            Interop.NativeMethods.TestHooks.ShmCancel =
                (nint _, ref Interop.ShmTicket _) => (int)status;
            _ = Assert.Throws<InvalidOperationException>(() => fatal.Cancel());
            Assert.That(fatal.IsReserved, Is.False);
            Interop.NativeMethods.TestHooks.ShmCancel = null;
        }
    }

    /// <summary>Verifies reserve failures map recoverable statuses and reject fatal ones.</summary>
    [Test]
    public void ReservationReserveMapsNativeStatuses()
    {
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options());
        using NativeHookScope hooks = new();

        using ReservationSession session = channel.CreateReservationSession();
        Interop.NativeMethods.TestHooks.ShmTryReserve = ReserveStatus(ShmStatus.NoBuffer);
        Assert.That(session.TryReserve(), Is.EqualTo(ShmSendStatus.NoBuffer));

        Interop.NativeMethods.TestHooks.ShmTryReserve = ReserveStatus(ShmStatus.Invalid);
        _ = Assert.Throws<InvalidOperationException>(() => session.TryReserve());
        Assert.That(session.IsReserved, Is.False);

        Interop.NativeMethods.TestHooks.ShmTryReserve = ReserveStatus(ShmStatus.Forked);
        _ = Assert.Throws<InvalidOperationException>(() => session.TryReserve());
        Assert.That(session.IsReserved, Is.False);
    }

    /// <summary>Verifies held cleanup falls back to abandonment after channel disposal.</summary>
    [Test]
    public void ReservationCleanupAfterChannelDisposalAbandonsTheToken()
    {
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options());
        using ReservationSession session = channel.CreateReservationSession();
        Assert.That(session.TryReserve(), Is.EqualTo(ShmSendStatus.Ok));

        channel.Dispose();
        session.Dispose();

        Assert.That(session.IsReserved, Is.False);
    }

    /// <summary>Verifies dispose and callback cleanup recycle failures are counted.</summary>
    [Test]
    public void ReservationCleanupFailuresAreCounted()
    {
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options());
        using NativeHookScope hooks = new();

        using (ReservationSession disposed = channel.CreateReservationSession())
        {
            Assert.That(disposed.TryReserve(), Is.EqualTo(ShmSendStatus.Ok));
            Interop.NativeMethods.TestHooks.ShmCancel =
                (nint _, ref Interop.ShmTicket _) => (int)ShmStatus.NoBuffer;
            disposed.Dispose();
            Assert.That(disposed.IsReserved, Is.False);
            Assert.That(channel.RecycleFailures, Is.EqualTo(1));
        }

        Interop.NativeMethods.TestHooks.ShmCancel = null;

        using ReservationSession callback = channel.CreateReservationSession();
        Assert.That(callback.TryReserve(), Is.EqualTo(ShmSendStatus.Ok));
        Interop.NativeMethods.TestHooks.ShmCancel =
            (nint _, ref Interop.ShmTicket _) => (int)ShmStatus.NoBuffer;
        _ = Assert.Throws<InvalidOperationException>(
            () => callback.WithBuffer(0, static (_, _) =>
                throw new InvalidOperationException("writer failed")));
        Assert.That(callback.IsReserved, Is.False);
        Assert.That(channel.RecycleFailures, Is.EqualTo(2));
    }

    /// <summary>Verifies defensive no-token guards return without touching the channel.</summary>
    [Test]
    public void ReservationNoTokenGuardsReturn()
    {
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options());
        using ReservationSession session = channel.CreateReservationSession();

        InvokePrivate(session, "CancelToken");
        InvokePrivate(session, "CancelTokenLeased");
        InvokePrivate(session, "FinishCallback", true);

        Assert.That(session.IsReserved, Is.False);
    }

    /// <summary>Verifies a held reservation releases its slot when disposed.</summary>
    [Test]
    public void ReservationDisposeReleasesHeldSlot()
    {
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options());
        using ReservationSession session = channel.CreateReservationSession();
        Assert.That(session.TryReserve(), Is.EqualTo(ShmSendStatus.Ok));

        session.Dispose();

        Assert.That(session.IsReserved, Is.False);
        Assert.That(channel.TrySend([1]).IsPublished, Is.True);
    }

    /// <summary>Verifies a receive session rejects operations before it owns a message.</summary>
    [Test]
    public void ReceiveRejectsOperationsInIdleState()
    {
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options());
        using ReceiveSession session = channel.CreateReceiveSession();

        Assert.That(session.PayloadLength, Is.EqualTo(0));
        _ = Assert.Throws<InvalidOperationException>(
            () => session.WithPayload(0, static (_, _) => { }));
        _ = Assert.Throws<InvalidOperationException>(() => session.Release());

        session.Dispose();
        _ = Assert.Throws<ObjectDisposedException>(() => session.TryReceive());
    }

    /// <summary>Verifies corrupt native messages are released and counted on failure.</summary>
    [Test]
    public void ReceiveCorruptMessagesAreReleasedAndCounted()
    {
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options());
        using ReceiveSession session = channel.CreateReceiveSession();
        using NativeHookScope hooks = new();

        Interop.NativeMethods.TestHooks.ShmTryRecv = ReceiveMessage(0, 0);
        Interop.NativeMethods.TestHooks.ShmRelease =
            (nint _, ref Interop.ShmMessage _) => (int)ShmStatus.Ok;
        Assert.That(session.TryReceive(), Is.EqualTo(ShmReceiveStatus.Corrupt));

        Interop.NativeMethods.TestHooks.ShmTryRecv = ReceiveMessage(1, (ulong)channel.SlotSize + 1);
        Assert.That(session.TryReceive(), Is.EqualTo(ShmReceiveStatus.Corrupt));

        Interop.NativeMethods.TestHooks.ShmTryRecv = ReceiveMessage(1, (ulong)int.MaxValue + 1);
        Interop.NativeMethods.TestHooks.ShmRelease =
            (nint _, ref Interop.ShmMessage _) => (int)ShmStatus.NoBuffer;
        Assert.That(session.TryReceive(), Is.EqualTo(ShmReceiveStatus.Corrupt));
        Assert.That(channel.RecycleFailures, Is.EqualTo(1));
    }

    /// <summary>Verifies receive maps every unavailable status and rejects invalid.</summary>
    [Test]
    public void ReceiveMapsNativeStatuses()
    {
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options());
        using ReceiveSession session = channel.CreateReceiveSession();
        using NativeHookScope hooks = new();

        Assert.That(
            ReceiveStatus(session, ShmStatus.Empty),
            Is.EqualTo(ShmReceiveStatus.Empty));
        Assert.That(
            ReceiveStatus(session, ShmStatus.Removed),
            Is.EqualTo(ShmReceiveStatus.Removed));
        Assert.That(
            ReceiveStatus(session, ShmStatus.Corrupt),
            Is.EqualTo(ShmReceiveStatus.Corrupt));
        Assert.That(
            ReceiveStatus(session, ShmStatus.Forked),
            Is.EqualTo(ShmReceiveStatus.Forked));
        Assert.That(
            ReceiveStatus(session, ShmStatus.Exhausted),
            Is.EqualTo(ShmReceiveStatus.Exhausted));

        Interop.NativeMethods.TestHooks.ShmTryRecv = ReceiveStatusHook(ShmStatus.Invalid);
        _ = Assert.Throws<InvalidOperationException>(() => session.TryReceive());
        Assert.That(session.HasMessage, Is.False);
    }

    /// <summary>Verifies dispose requests observed inside receive transitions clean the token.</summary>
    [Test]
    public void ReceiveDisposeRequestedInsideTransitionsCleansTheToken()
    {
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options());

        using (ReceiveSession payload = channel.CreateReceiveSession())
        {
            Assert.That(channel.TrySend([1]).IsPublished, Is.True);
            Assert.That(payload.TryReceive(), Is.EqualTo(ShmReceiveStatus.Ok));
            bool disposed = false;
            SessionWord.TestStateChanged = state =>
            {
                if (!disposed && state == SessionWord.InCallback)
                {
                    disposed = true;
                    payload.Dispose();
                }
            };
            try
            {
                _ = Assert.Throws<ObjectDisposedException>(
                    () => payload.WithPayload(0, static (_, _) => { }));
            }
            finally
            {
                SessionWord.TestStateChanged = null;
            }
            Assert.That(payload.HasMessage, Is.False);
        }

        using (ReceiveSession release = channel.CreateReceiveSession())
        {
            Assert.That(channel.TrySend([2]).IsPublished, Is.True);
            Assert.That(release.TryReceive(), Is.EqualTo(ShmReceiveStatus.Ok));
            bool disposed = false;
            SessionWord.TestStateChanged = state =>
            {
                if (!disposed && state == SessionWord.Releasing)
                {
                    disposed = true;
                    release.Dispose();
                }
            };
            try
            {
                _ = Assert.Throws<ObjectDisposedException>(() => release.Release());
            }
            finally
            {
                SessionWord.TestStateChanged = null;
            }
            Assert.That(release.HasMessage, Is.False);
        }
    }

    /// <summary>Verifies release maps cleanup failures and rejects fatal statuses.</summary>
    [Test]
    public void ReceiveReleaseMapsNativeStatuses()
    {
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options());
        using NativeHookScope hooks = new();

        using (ReceiveSession failed = channel.CreateReceiveSession())
        {
            Assert.That(channel.TrySend([1]).IsPublished, Is.True);
            Assert.That(failed.TryReceive(), Is.EqualTo(ShmReceiveStatus.Ok));
            Interop.NativeMethods.TestHooks.ShmRelease =
                (nint _, ref Interop.ShmMessage _) => (int)ShmStatus.NoBuffer;
            ShmReceiveResult result = failed.Release();
            Assert.That(result.IsDelivered, Is.True);
            Assert.That(result.Cleanup, Is.EqualTo(ShmCleanupOutcome.Failed));
            Assert.That(result.CleanupStatus, Is.EqualTo(ShmStatus.NoBuffer));
            Assert.That(channel.RecycleFailures, Is.EqualTo(1));
            Assert.That(failed.HasMessage, Is.False);
        }

        Interop.NativeMethods.TestHooks.ShmRelease = null;

        foreach (ShmStatus status in new[] { ShmStatus.Invalid, ShmStatus.Forked })
        {
            using ReceiveSession fatal = channel.CreateReceiveSession();
            Assert.That(channel.TrySend([2]).IsPublished, Is.True);
            Assert.That(fatal.TryReceive(), Is.EqualTo(ShmReceiveStatus.Ok));
            Interop.NativeMethods.TestHooks.ShmRelease =
                (nint _, ref Interop.ShmMessage _) => (int)status;
            _ = Assert.Throws<InvalidOperationException>(() => fatal.Release());
            Assert.That(fatal.HasMessage, Is.False);
            Interop.NativeMethods.TestHooks.ShmRelease = null;
        }
    }

    /// <summary>Verifies held disposal releases or abandons the message as appropriate.</summary>
    [Test]
    public void ReceiveDisposeReleasesOrAbandonsHeldMessage()
    {
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options());

        using (ReceiveSession released = channel.CreateReceiveSession())
        {
            Assert.That(channel.TrySend([1]).IsPublished, Is.True);
            Assert.That(released.TryReceive(), Is.EqualTo(ShmReceiveStatus.Ok));
            released.Dispose();
            Assert.That(released.HasMessage, Is.False);
        }

        using (ReceiveSession counted = channel.CreateReceiveSession())
        {
            Assert.That(channel.TrySend([2]).IsPublished, Is.True);
            Assert.That(counted.TryReceive(), Is.EqualTo(ShmReceiveStatus.Ok));
            using NativeHookScope hooks = new();
            Interop.NativeMethods.TestHooks.ShmRelease =
                (nint _, ref Interop.ShmMessage _) => (int)ShmStatus.NoBuffer;
            counted.Dispose();
            Assert.That(counted.HasMessage, Is.False);
            Assert.That(channel.RecycleFailures, Is.EqualTo(1));
        }

        using ReceiveSession abandoned = channel.CreateReceiveSession();
        Assert.That(channel.TrySend([3]).IsPublished, Is.True);
        Assert.That(abandoned.TryReceive(), Is.EqualTo(ShmReceiveStatus.Ok));
        channel.Dispose();
        abandoned.Dispose();
        Assert.That(abandoned.HasMessage, Is.False);
    }

    /// <summary>Verifies no-token receive cleanup guards return without native calls.</summary>
    [Test]
    public void ReceiveNoTokenGuardsReturn()
    {
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options());
        using ReceiveSession session = channel.CreateReceiveSession();

        InvokePrivate(session, "ReleaseToken");
        InvokePrivate(session, "ReleaseTokenLeased");
        InvokePrivate(session, "FinishCallback", true);

        Assert.That(session.HasMessage, Is.False);
    }

    /// <summary>Verifies a held receive token with no token flag is abandoned on dispose.</summary>
    [Test]
    public void ReceiveHeldMessageWithoutTokenIsAbandoned()
    {
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options());
        using ReceiveSession session = channel.CreateReceiveSession();
        Assert.That(channel.TrySend([1]).IsPublished, Is.True);
        Assert.That(session.TryReceive(), Is.EqualTo(ShmReceiveStatus.Ok));

        SetField(session, "_hasToken", false);
        Assert.That(session.PayloadLength, Is.EqualTo(0));
        session.Dispose();

        Assert.That(session.HasMessage, Is.False);
    }

    /// <summary>Verifies callback release cleanup counts a failed recycle.</summary>
    [Test]
    public void ReceiveCallbackReleaseFailureIsCounted()
    {
        using TestEnvironment.ChannelScope scope = TestEnvironment.NewChannelScope(out string name);
        using ShmChannel channel = ShmChannel.Connect(name, Options());
        using ReceiveSession session = channel.CreateReceiveSession();
        using NativeHookScope hooks = new();
        Assert.That(channel.TrySend([1]).IsPublished, Is.True);
        Assert.That(session.TryReceive(), Is.EqualTo(ShmReceiveStatus.Ok));
        Interop.NativeMethods.TestHooks.ShmRelease =
            (nint _, ref Interop.ShmMessage _) => (int)ShmStatus.NoBuffer;

        _ = Assert.Throws<InvalidOperationException>(
            () => session.WithPayload(0, (_, _) =>
            {
                Assert.That(session.PayloadLength, Is.EqualTo(1));
                throw new InvalidOperationException("reader failed");
            }));

        Assert.That(session.HasMessage, Is.False);
        Assert.That(channel.RecycleFailures, Is.EqualTo(1));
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
