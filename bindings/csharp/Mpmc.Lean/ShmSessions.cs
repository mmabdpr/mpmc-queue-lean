// Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
// SPDX-License-Identifier: CPAL-1.0
// The contents of this file are subject to the Common Public Attribution
// License Version 1.0 (the "License"); you may not use this file except in
// compliance with the License. You may obtain a copy of the License at
// https://opensource.org/license/cpal-1-0.
// The Original Code is mpmc-lean. The Initial Developer is Mohammad Mahdi
// Abdollahpour. See LICENSE and NOTICE.

using System.Diagnostics.CodeAnalysis;
using Mpmc.Lean.Interop;

namespace Mpmc.Lean;

internal static class SessionWord
{
    internal const int Idle = 0;
    internal const int Reserving = 1;
    internal const int Receiving = 2;
    internal const int Held = 3;
    internal const int InCallback = 4;
    internal const int Publishing = 5;
    internal const int Cancelling = 6;
    internal const int Releasing = 7;
    internal const int Disposing = 8;
    internal const int Disposed = 9;
    internal const int Request = 0x100;
    internal const int Mask = 0xFF;

#if MPMC_CSHARP_TESTING
    // Test-only deterministic state seam. Not compiled into production.
    internal static Action<int>? TestStateChanged;
#endif

    internal static int State(int word) => word & Mask;

    internal static bool Requested(int word) => (word & Request) != 0;

    internal static bool TryTransition(ref int word, int expected, int next)
    {
        while (true)
        {
            int current = Volatile.Read(ref word);
            if (State(current) != expected)
            {
                return false;
            }
            int desired = next | (current & Request);
            if (Interlocked.CompareExchange(ref word, desired, current) == current)
            {
#if MPMC_CSHARP_TESTING
                TestStateChanged?.Invoke(desired);
#endif
                return true;
            }
        }
    }

    internal static void Finish(ref int word, int expected)
    {
        while (true)
        {
            int current = Volatile.Read(ref word);
            if (State(current) != expected)
            {
                return;
            }
            int next = Requested(current) ? Disposed : Idle;
            int desired = next | (current & Request);
            if (Interlocked.CompareExchange(ref word, desired, current) == current)
            {
                return;
            }
        }
    }

    internal static bool TryPublishHeld(ref int word, int expected)
    {
        while (true)
        {
            int current = Volatile.Read(ref word);
            if (State(current) != expected || Requested(current))
            {
                return false;
            }
            if (Interlocked.CompareExchange(ref word, Held, current) == current)
            {
#if MPMC_CSHARP_TESTING
                TestStateChanged?.Invoke(Held);
#endif
                return true;
            }
        }
    }

    internal static void RequestDispose(ref int word)
    {
        Interlocked.Or(ref word, Request);
    }
}

#if MPMC_CSHARP_TESTING
internal static class SessionTestHooks
{
    // Test-only deterministic phase seam. Not compiled into production.
    internal static Action<string>? Hit;

    internal static void Reached(string phase) => Hit?.Invoke(phase);
}
#endif

/// <summary>
/// A reusable explicit reservation. Payload access is callback-scoped; the
/// native token is never public. Sessions intentionally have no finalizer:
/// abandoning one may leak its token, but it never closes a mapping that an
/// admitted operation can still reach.
/// </summary>
public sealed class ReservationSession : IDisposable
{
    private readonly ShmChannel _channel;
    private int _word;
    private ShmTicket _ticket;
    private nint _buffer;
    private int _capacity;
    private bool _hasToken;

    internal ReservationSession(ShmChannel channel)
    {
        _channel = channel;
    }

    /// <summary>True while this session owns a reservation (including during payload/cleanup work).</summary>
    public bool IsReserved
    {
        get
        {
            int state = SessionWord.State(Volatile.Read(ref _word));
            return state is SessionWord.Held or SessionWord.InCallback
                or SessionWord.Publishing or SessionWord.Cancelling
                or SessionWord.Disposing;
        }
    }

    /// <summary>Attempts to reserve a slot.</summary>
    public ShmSendStatus TryReserve()
    {
        try
        {
            if (!SessionWord.TryTransition(ref _word, SessionWord.Idle, SessionWord.Reserving))
            {
                ThrowForState();
            }
            if (SessionWord.Requested(Volatile.Read(ref _word)))
            {
                FinishWithoutToken();
                throw new ObjectDisposedException(nameof(ReservationSession));
            }

            // Keep the acquisition lease through the Held decision.  If a
            // concurrent session Dispose (or channel Dispose) wins after the
            // native reservation, cleanup must use this lease rather than a
            // new admission that logical disposal may reject.
            AcquireLease();
            try
            {
                int status = NativeMethods.ShmTryReserve(
                    _channel.Raw, out _buffer, out ulong capacity, out _ticket);
                if (status != (int)ShmStatus.Ok)
                {
                    FinishWithoutToken();
                    return MapReserveStatus(status);
                }

                _capacity = checked((int)capacity);
                _hasToken = true;
#if MPMC_CSHARP_TESTING
                SessionTestHooks.Reached("reservation-acquired");
#endif
                if (SessionWord.Requested(Volatile.Read(ref _word)))
                {
                    CancelTokenLeased();
                    FinishDisposed();
                    throw new ObjectDisposedException(nameof(ReservationSession));
                }
#if MPMC_CSHARP_TESTING
                SessionTestHooks.Reached("before-reservation-held");
#endif
                if (!SessionWord.TryPublishHeld(ref _word, SessionWord.Reserving))
                {
                    // A concurrent Dispose won the state transition, or the
                    // request bit was set before Held was published. From
                    // this point on, a successful Held publication owns the
                    // token; this path has not handed it out yet, so recycle
                    // it under the acquisition lease.
                    CancelTokenLeased();
                    SessionWord.Finish(ref _word, SessionWord.Reserving);
                    throw new ObjectDisposedException(nameof(ReservationSession));
                }
                return ShmSendStatus.Ok;
            }
            finally
            {
                _channel.ReleaseRef();
            }
        }
        finally
        {
            GC.KeepAlive(this);
            GC.KeepAlive(_channel);
        }
    }

    /// <summary>Writes into the real slot; the span cannot escape the callback without unsafe code.</summary>
    public void WithBuffer<TState>(TState state, ShmBufferWriter<TState> writer)
    {
        ArgumentNullException.ThrowIfNull(writer);
        try
        {
            if (!SessionWord.TryTransition(ref _word, SessionWord.Held, SessionWord.InCallback))
            {
                ThrowForState();
            }
            if (SessionWord.Requested(Volatile.Read(ref _word)))
            {
                CancelToken();
                FinishDisposed();
                throw new ObjectDisposedException(nameof(ReservationSession));
            }

            AcquireLease();
            try
            {
                try
                {
                    unsafe
                    {
                        writer(state, new Span<byte>((void*)_buffer, _capacity));
                    }
                }
                catch
                {
                    CancelTokenLeased();
#if MPMC_CSHARP_TESTING
                    SessionTestHooks.Reached("reservation-callback-exception");
#endif
                    FinishCallback(exception: true);
                    throw;
                }

                FinishCallback(exception: false);
            }
            finally
            {
                _channel.ReleaseRef();
            }
        }
        finally
        {
            GC.KeepAlive(this);
            GC.KeepAlive(_channel);
        }
    }

    /// <summary>Publishes a prefix of the reservation. The token is consumed exactly once.</summary>
    public ShmSendResult Publish(int length)
    {
        ArgumentOutOfRangeException.ThrowIfNegative(length);
        if (length > _channel.SlotSize)
        {
            throw new ArgumentOutOfRangeException(nameof(length), "length exceeds SlotSize");
        }

        try
        {
            if (!SessionWord.TryTransition(ref _word, SessionWord.Held, SessionWord.Publishing))
            {
                ThrowForState();
            }
            if (SessionWord.Requested(Volatile.Read(ref _word)))
            {
                CancelToken();
                FinishDisposed();
                throw new ObjectDisposedException(nameof(ReservationSession));
            }

            AcquireLease();
            int status;
            try
            {
                status = NativeMethods.ShmPublish(_channel.Raw, ref _ticket, (ulong)length);
            }
            finally
            {
                _channel.ReleaseRef();
            }
            _hasToken = false;
#if MPMC_CSHARP_TESTING
            SessionTestHooks.Reached("publish-complete");
#endif
            if (status == (int)ShmStatus.Ok)
            {
                FinishDisposition(SessionWord.Publishing);
                return new ShmSendResult(
                    ShmSendDisposition.Published,
                    ShmSendStatus.Ok,
                    ShmCleanupOutcome.NotAttempted,
                    ShmStatus.Ok);
            }

            if (status == (int)ShmStatus.Invalid || status == (int)ShmStatus.Forked)
            {
                FinishDisposed();
                throw new InvalidOperationException(
                    $"unexpected native publish status {((ShmStatus)status)}");
            }

            FinishDisposition(SessionWord.Publishing);
            return new ShmSendResult(
                ShmSendDisposition.Failed,
                ShmChannel.MapSendStatus(status),
                ShmCleanupOutcome.Unknown,
                ShmStatus.Ok);
        }
        finally
        {
            GC.KeepAlive(this);
            GC.KeepAlive(_channel);
        }
    }

    /// <summary>Cancels the reservation and returns its slot if possible.</summary>
    public ShmSendResult Cancel()
    {
        try
        {
            if (!SessionWord.TryTransition(ref _word, SessionWord.Held, SessionWord.Cancelling))
            {
                ThrowForState();
            }
            if (SessionWord.Requested(Volatile.Read(ref _word)))
            {
                CancelToken();
                FinishDisposed();
                throw new ObjectDisposedException(nameof(ReservationSession));
            }

            AcquireLease();
            int status;
            try
            {
                status = NativeMethods.ShmCancel(_channel.Raw, ref _ticket);
            }
            finally
            {
                _channel.ReleaseRef();
            }
            _hasToken = false;
            if (status != (int)ShmStatus.Ok)
            {
                _channel.NoteRecycleFailure();
            }
#if MPMC_CSHARP_TESTING
            SessionTestHooks.Reached("cancel-complete");
#endif
            if (status == (int)ShmStatus.Invalid || status == (int)ShmStatus.Forked)
            {
                FinishDisposed();
                throw new InvalidOperationException(
                    $"unexpected native cancel status {((ShmStatus)status)}");
            }
            FinishDisposition(SessionWord.Cancelling);
            return new ShmSendResult(
                ShmSendDisposition.Canceled,
                ShmSendStatus.Ok,
                ShmChannel.CleanupOutcome(status),
                (ShmStatus)status);
        }
        finally
        {
            GC.KeepAlive(this);
            GC.KeepAlive(_channel);
        }
    }

    /// <summary>
    /// Requests cancellation of any outstanding reservation, then permanently
    /// disposes this session. An operation/callback that observes the request
    /// while holding a lease performs the cleanup under it. If the session is
    /// already Held and the parent channel is disposed, Dispose may be unable
    /// to acquire a lease; the reservation is then abandoned and leaks its
    /// slot.
    /// </summary>
    public void Dispose()
    {
        SessionWord.RequestDispose(ref _word);
        DrainDispose();
        GC.KeepAlive(this);
    }

    private void DrainDispose()
    {
        while (true)
        {
            int current = Volatile.Read(ref _word);
            int state = SessionWord.State(current);
            if (state == SessionWord.Disposed)
            {
                return;
            }
            if (state == SessionWord.Idle)
            {
                if (Interlocked.CompareExchange(
                        ref _word,
                        SessionWord.Disposed | SessionWord.Request,
                        current) != current)
                {
                    continue;
                }
                return;
            }
            if (state == SessionWord.Held)
            {
                if (Interlocked.CompareExchange(
                        ref _word,
                        SessionWord.Disposing | SessionWord.Request,
                        current) != current)
                {
                    continue;
                }
                CancelToken();
                FinishDisposed();
                return;
            }
            // A busy state owns its own cleanup and will observe the request bit.
            return;
        }
    }

    private void FinishCallback(bool exception)
    {
        while (true)
        {
            int current = Volatile.Read(ref _word);
            if (SessionWord.State(current) != SessionWord.InCallback)
            {
                return;
            }
            if (SessionWord.Requested(current))
            {
                if (Interlocked.CompareExchange(
                        ref _word,
                        SessionWord.Disposing | SessionWord.Request,
                        current) == current)
                {
                    CancelTokenLeased();
                    FinishDisposed();
                    return;
                }
                continue;
            }
            int next = exception ? SessionWord.Idle : SessionWord.Held;
            if (Interlocked.CompareExchange(ref _word, next, current) == current)
            {
                return;
            }
        }
    }

    private void AcquireLease()
    {
        try
        {
            _channel.AcquireLease();
        }
        catch (ObjectDisposedException)
        {
            // The channel is logically closed. Drop the token rather than
            // dereferencing a mapping that may no longer exist.
            FinishDisposed();
            throw;
        }
    }

    private bool TryAcquireCleanupLease()
    {
        try
        {
            _channel.AcquireLease();
            return true;
        }
        catch (ObjectDisposedException)
        {
            // Cleanup itself may not touch the closed channel; the token and
            // its slot are abandoned and the session becomes terminal.
            FinishDisposed();
            return false;
        }
    }

    private void CancelToken()
    {
        if (!_hasToken)
        {
            return;
        }
        _hasToken = false;
        if (!TryAcquireCleanupLease())
        {
            return;
        }
        try
        {
            if (NativeMethods.ShmCancel(_channel.Raw, ref _ticket) != (int)ShmStatus.Ok)
            {
                _channel.NoteRecycleFailure();
            }
        }
        finally
        {
            _channel.ReleaseRef();
        }
    }

    /* The callback path already holds the operation lease.  Re-entering
     * AcquireLease there would fail after a logical channel close even though
     * the mapping is pinned, so cleanup uses the existing lease. */
    private void CancelTokenLeased()
    {
        if (!_hasToken)
        {
            return;
        }
        _hasToken = false;
        if (NativeMethods.ShmCancel(_channel.Raw, ref _ticket) != (int)ShmStatus.Ok)
        {
            _channel.NoteRecycleFailure();
        }
    }

    private void FinishDisposition(int expected)
    {
        SessionWord.Finish(ref _word, expected);
    }

    private void FinishWithoutToken()
    {
        SessionWord.Finish(ref _word, SessionWord.Reserving);
    }

    private void FinishDisposed()
    {
        Interlocked.Exchange(ref _word, SessionWord.Disposed | SessionWord.Request);
    }

    [SuppressMessage(
        "Design",
        "CA1513:Use ObjectDisposedException throw helper",
        Justification = "The public API contract requires ObjectName to be the short type name; ThrowIf(condition, this) reports the full type name.")]
    private void ThrowForState()
    {
        int state = SessionWord.State(Volatile.Read(ref _word));
        if (state == SessionWord.Disposed)
        {
            throw new ObjectDisposedException(nameof(ReservationSession));
        }
        throw new InvalidOperationException($"reservation session is in state {state}");
    }

    private static ShmSendStatus MapReserveStatus(int status)
    {
        if (status == (int)ShmStatus.Ok)
        {
            return ShmSendStatus.Ok;
        }
        if (status == (int)ShmStatus.Invalid || status == (int)ShmStatus.Forked)
        {
            throw new InvalidOperationException($"unexpected native reserve status {((ShmStatus)status)}");
        }
        return ShmChannel.MapSendStatus(status);
    }
}

/// <summary>
/// A reusable explicit received-message session; payload access is
/// callback-scoped. It has no finalizer for the same reason as
/// <see cref="ReservationSession"/>: an abandoned message token may leak but
/// is never released against a mapping that is already gone.
/// </summary>
public sealed class ReceiveSession : IDisposable
{
    private readonly ShmChannel _channel;
    private int _word;
    private ShmMessage _message;
    private bool _hasToken;

    internal ReceiveSession(ShmChannel channel)
    {
        _channel = channel;
    }

    /// <summary>True while this session owns a received message.</summary>
    public bool HasMessage
    {
        get
        {
            int state = SessionWord.State(Volatile.Read(ref _word));
            return state is SessionWord.Held or SessionWord.InCallback
                or SessionWord.Releasing or SessionWord.Disposing;
        }
    }

    /// <summary>Payload length of the held message, or zero.</summary>
    public int PayloadLength
    {
        get
        {
            int state = SessionWord.State(Volatile.Read(ref _word));
            return (state is SessionWord.Held or SessionWord.InCallback) && _hasToken
                ? checked((int)_message.Len)
                : 0;
        }
    }

    /// <summary>Receives the next message into this session.</summary>
    public ShmReceiveStatus TryReceive()
    {
        try
        {
            if (!SessionWord.TryTransition(ref _word, SessionWord.Idle, SessionWord.Receiving))
            {
                ThrowForState();
            }
            if (SessionWord.Requested(Volatile.Read(ref _word)))
            {
                FinishWithoutToken();
                throw new ObjectDisposedException(nameof(ReceiveSession));
            }

            // Keep the acquisition lease through the Held decision; the
            // same reasoning as ReservationSession.TryReserve applies.
            AcquireLease();
            try
            {
                int status = NativeMethods.ShmTryRecv(_channel.Raw, out _message);
                if (status != (int)ShmStatus.Ok)
                {
                    FinishWithoutToken();
                    return MapReceive(status);
                }

                if (_message.Data == 0 || _message.Len > (ulong)_channel.SlotSize ||
                    _message.Len > int.MaxValue)
                {
                    if (NativeMethods.ShmRelease(_channel.Raw, ref _message) != (int)ShmStatus.Ok)
                    {
                        _channel.NoteRecycleFailure();
                    }
                    FinishWithoutToken();
                    return ShmReceiveStatus.Corrupt;
                }

                _hasToken = true;
#if MPMC_CSHARP_TESTING
                SessionTestHooks.Reached("receive-acquired");
                SessionTestHooks.Reached("before-receive-held");
#endif
                if (!SessionWord.TryPublishHeld(ref _word, SessionWord.Receiving))
                {
                    ReleaseTokenLeased();
                    SessionWord.Finish(ref _word, SessionWord.Receiving);
                    throw new ObjectDisposedException(nameof(ReceiveSession));
                }
                return ShmReceiveStatus.Ok;
            }
            finally
            {
                _channel.ReleaseRef();
            }
        }
        finally
        {
            GC.KeepAlive(this);
            GC.KeepAlive(_channel);
        }
    }

    /// <summary>Reads the held payload in place.</summary>
    public void WithPayload<TState>(TState state, ShmMessageReader<TState> reader)
    {
        ArgumentNullException.ThrowIfNull(reader);
        try
        {
            if (!SessionWord.TryTransition(ref _word, SessionWord.Held, SessionWord.InCallback))
            {
                ThrowForState();
            }
            if (SessionWord.Requested(Volatile.Read(ref _word)))
            {
                ReleaseToken();
                FinishDisposed();
                throw new ObjectDisposedException(nameof(ReceiveSession));
            }

            AcquireLease();
            try
            {
                try
                {
                    unsafe
                    {
                        reader(state, new ReadOnlySpan<byte>((void*)_message.Data, (int)_message.Len));
                    }
                }
                catch
                {
                    ReleaseTokenLeased();
#if MPMC_CSHARP_TESTING
                    SessionTestHooks.Reached("receive-callback-exception");
#endif
                    FinishCallback(exception: true);
                    throw;
                }
                FinishCallback(exception: false);
            }
            finally
            {
                _channel.ReleaseRef();
            }
        }
        finally
        {
            GC.KeepAlive(this);
            GC.KeepAlive(_channel);
        }
    }

    /// <summary>Releases the held message and returns its slot if possible.</summary>
    public ShmReceiveResult Release()
    {
        try
        {
            if (!SessionWord.TryTransition(ref _word, SessionWord.Held, SessionWord.Releasing))
            {
                ThrowForState();
            }
            if (SessionWord.Requested(Volatile.Read(ref _word)))
            {
                ReleaseToken();
                FinishDisposed();
                throw new ObjectDisposedException(nameof(ReceiveSession));
            }

            AcquireLease();
            int status;
            try
            {
                status = NativeMethods.ShmRelease(_channel.Raw, ref _message);
            }
            finally
            {
                _channel.ReleaseRef();
            }
            _hasToken = false;
            if (status != (int)ShmStatus.Ok)
            {
                _channel.NoteRecycleFailure();
            }
#if MPMC_CSHARP_TESTING
            SessionTestHooks.Reached("release-complete");
#endif
            if (status == (int)ShmStatus.Invalid || status == (int)ShmStatus.Forked)
            {
                FinishDisposed();
                throw new InvalidOperationException(
                    $"unexpected native release status {((ShmStatus)status)}");
            }
            FinishDisposition();
            return new ShmReceiveResult(
                ShmReceiveStatus.Ok,
                ShmChannel.CleanupOutcome(status),
                (ShmStatus)status);
        }
        finally
        {
            GC.KeepAlive(this);
            GC.KeepAlive(_channel);
        }
    }

    /// <summary>
    /// Requests release of any outstanding message, then permanently disposes
    /// this session. An operation/callback that observes the request while
    /// holding a lease performs the cleanup under it. If the session is
    /// already Held and the parent channel is disposed, Dispose may be unable
    /// to acquire a lease; the message is then abandoned and its slot leaks.
    /// </summary>
    public void Dispose()
    {
        SessionWord.RequestDispose(ref _word);
        DrainDispose();
        GC.KeepAlive(this);
    }

    private void DrainDispose()
    {
        while (true)
        {
            int current = Volatile.Read(ref _word);
            int state = SessionWord.State(current);
            if (state == SessionWord.Disposed)
            {
                return;
            }
            if (state == SessionWord.Idle)
            {
                if (Interlocked.CompareExchange(
                        ref _word,
                        SessionWord.Disposed | SessionWord.Request,
                        current) != current)
                {
                    continue;
                }
                return;
            }
            if (state == SessionWord.Held)
            {
                if (Interlocked.CompareExchange(
                        ref _word,
                        SessionWord.Disposing | SessionWord.Request,
                        current) != current)
                {
                    continue;
                }
                ReleaseToken();
                FinishDisposed();
                return;
            }
            return;
        }
    }

    private void FinishCallback(bool exception)
    {
        while (true)
        {
            int current = Volatile.Read(ref _word);
            if (SessionWord.State(current) != SessionWord.InCallback)
            {
                return;
            }
            if (SessionWord.Requested(current))
            {
                if (Interlocked.CompareExchange(
                        ref _word,
                        SessionWord.Disposing | SessionWord.Request,
                        current) == current)
                {
                    ReleaseTokenLeased();
                    FinishDisposed();
                    return;
                }
                continue;
            }
            int next = exception ? SessionWord.Idle : SessionWord.Held;
            if (Interlocked.CompareExchange(ref _word, next, current) == current)
            {
                return;
            }
        }
    }

    private void AcquireLease()
    {
        try
        {
            _channel.AcquireLease();
        }
        catch (ObjectDisposedException)
        {
            // The channel is logically closed. Drop the message rather than
            // dereferencing a mapping that may no longer exist.
            FinishDisposed();
            throw;
        }
    }

    private bool TryAcquireCleanupLease()
    {
        try
        {
            _channel.AcquireLease();
            return true;
        }
        catch (ObjectDisposedException)
        {
            // Cleanup itself may not touch the closed channel; the message and
            // its slot are abandoned and the session becomes terminal.
            FinishDisposed();
            return false;
        }
    }

    private void ReleaseToken()
    {
        if (!_hasToken)
        {
            return;
        }
        _hasToken = false;
        if (!TryAcquireCleanupLease())
        {
            return;
        }
        try
        {
            if (NativeMethods.ShmRelease(_channel.Raw, ref _message) != (int)ShmStatus.Ok)
            {
                _channel.NoteRecycleFailure();
            }
        }
        finally
        {
            _channel.ReleaseRef();
        }
    }

    /* Callback cleanup already holds the operation lease; see
     * ReservationSession.CancelTokenLeased. */
    private void ReleaseTokenLeased()
    {
        if (!_hasToken)
        {
            return;
        }
        _hasToken = false;
        if (NativeMethods.ShmRelease(_channel.Raw, ref _message) != (int)ShmStatus.Ok)
        {
            _channel.NoteRecycleFailure();
        }
    }

    private void FinishDisposition()
    {
        SessionWord.Finish(ref _word, SessionWord.Releasing);
    }

    private void FinishWithoutToken()
    {
        SessionWord.Finish(ref _word, SessionWord.Receiving);
    }

    private void FinishDisposed()
    {
        Interlocked.Exchange(ref _word, SessionWord.Disposed | SessionWord.Request);
    }

    [SuppressMessage(
        "Design",
        "CA1513:Use ObjectDisposedException throw helper",
        Justification = "The public API contract requires ObjectName to be the short type name; ThrowIf(condition, this) reports the full type name.")]
    private void ThrowForState()
    {
        int state = SessionWord.State(Volatile.Read(ref _word));
        if (state == SessionWord.Disposed)
        {
            throw new ObjectDisposedException(nameof(ReceiveSession));
        }
        throw new InvalidOperationException($"receive session is in state {state}");
    }

    private static ShmReceiveStatus MapReceive(int status)
    {
        if (status == (int)ShmStatus.Ok)
        {
            return ShmReceiveStatus.Ok;
        }
        if (status == (int)ShmStatus.Invalid)
        {
            throw new InvalidOperationException("unexpected native receive status Invalid");
        }
        return ShmChannel.MapReceiveStatus(status);
    }
}

/// <summary>Writes into a reservation session's slot.</summary>
public delegate void ShmBufferWriter<TState>(
    TState state,
    scoped Span<byte> destination);
