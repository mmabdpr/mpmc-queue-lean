// Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
// SPDX-License-Identifier: CPAL-1.0
// The contents of this file are subject to the Common Public Attribution
// License Version 1.0 (the "License"); you may not use this file except in
// compliance with the License. You may obtain a copy of the License at
// https://opensource.org/license/cpal-1-0.
// The Original Code is mpmc-lean. The Initial Developer is Mohammad Mahdi
// Abdollahpour. See LICENSE and NOTICE.

using System.Buffers.Binary;
using System.Diagnostics;
using System.Diagnostics.CodeAnalysis;
using System.Runtime.CompilerServices;

namespace Mpmc.Lean;

/// <summary>Action result. Continue processes the next message; Stop ends the run.</summary>
public enum ShmFlow
{
    /// <summary>Continue the terminal.</summary>
    Continue,

    /// <summary>Stop after the current message is released.</summary>
    Stop,
}

/// <summary>Native disposition chosen by a zero-copy action.</summary>
public enum ShmDisposition
{
    /// <summary>Release the slot and continue.</summary>
    Ack = 0,

    /// <summary>Release the slot and stop with <see cref="ShmDrainStatus.Stopped"/>.</summary>
    AckAndStop = 1,

    /// <summary>
    /// Requeue the same token and stop with <see cref="ShmDrainStatus.Requeued"/>.
    /// The payload is not copied and is appended as a new tail publication.
    /// </summary>
    Requeue = 2,
}

/// <summary>Normal end of one fluent drain. Faults throw <see cref="ShmException"/>.</summary>
public enum ShmDrainStatus
{
    /// <summary>A take limit was satisfied.</summary>
    Completed,

    /// <summary>The action returned <see cref="ShmFlow.Stop"/>.</summary>
    Stopped,

    /// <summary>The attempt budget was exhausted.</summary>
    AttemptBudget,

    /// <summary>The queue was empty; this is an observation, not end-of-stream.</summary>
    Empty,

    /// <summary>The channel was retired; this is an observation.</summary>
    Removed,

    /// <summary>The caller's cancellation token was signalled between attempts.</summary>
    Canceled,

    /// <summary>The action requeued the current message; this is an observation.</summary>
    Requeued,

    /// <summary>The cooperative timeout elapsed between attempts.</summary>
    TimedOut,
}

/// <summary>Counters for one fluent drain.</summary>
public readonly record struct ShmDrainResult(
    ShmDrainStatus Status,
    long Attempts,
    long Receives,
    long Matches,
    long Releases,
    bool TakeSatisfied)
{
    /// <summary>
    /// Successful zero-copy requeues in this drain. This is an init-only
    /// property so the existing positional construction and deconstruction
    /// shape is unchanged.
    /// </summary>
    public long Requeues { get; init; }

    /// <summary>True for every normal terminal observation.</summary>
    public bool IsOk => Status is ShmDrainStatus.Completed
        or ShmDrainStatus.Stopped
        or ShmDrainStatus.AttemptBudget
        or ShmDrainStatus.Empty
        or ShmDrainStatus.Removed
        or ShmDrainStatus.Canceled
        or ShmDrainStatus.Requeued
        or ShmDrainStatus.TimedOut;
}

/// <summary>
/// A pointer-free, callback-scoped view of one published message.
/// </summary>
/// <remarks>
/// The private span is never exposed. The type is a <c>ref struct</c>, cannot
/// be boxed, stored in a class field, captured by a lambda, or cross an
/// <c>await</c>. The constructor is internal. <c>Unsafe</c>,
/// <c>MemoryMarshal</c>, reflection, and <c>InternalsVisibleTo</c> remain
/// low-level escape hatches outside safe C#.
/// </remarks>
public readonly ref struct ShmBorrow
{
    private static readonly uint[] CrcTable = BuildCrcTable();
    private readonly ReadOnlySpan<byte> _payload;

    internal ShmBorrow(ReadOnlySpan<byte> payload)
    {
        _payload = payload;
    }

    /// <summary>Payload length in bytes.</summary>
    public int Size => _payload.Length;

    /// <summary>True for a zero-length payload or a default view.</summary>
    public bool IsEmpty => _payload.IsEmpty;

    /// <summary>Returns a byte by value; throws when the index is out of range.</summary>
    public byte At(int index)
    {
        return (uint)index >= (uint)_payload.Length ? throw new ArgumentOutOfRangeException(nameof(index)) : _payload[index];
    }

    /// <summary>FNV-1a 64-bit hash; the empty payload hashes to the offset basis.</summary>
    public ulong Hash()
    {
        ulong hash = 14695981039346656037UL;
        foreach (byte value in _payload)
        {
            hash ^= value;
            hash *= 1099511628211UL;
        }
        return hash;
    }

    /// <summary>Lexicographic byte comparison.</summary>
    public int Compare(in ShmBorrow other)
    {
        return _payload.SequenceCompareTo(other._payload);
    }

    /// <summary>Index of the first matching byte, or -1.</summary>
    public int Find(byte value)
    {
        return _payload.IndexOf(value);
    }

    /// <summary>True when the payload starts with a caller-owned prefix.</summary>
    public bool StartsWith(ReadOnlySpan<byte> prefix)
    {
        return _payload.StartsWith(prefix);
    }

    /// <summary>IEEE CRC-32 (reflected polynomial 0xEDB88320); empty is 0.</summary>
    public uint Crc32()
    {
        uint crc = 0xffffffffu;
        foreach (byte value in _payload)
        {
            crc = (crc >> 8) ^ CrcTable[(crc ^ value) & 0xffu];
        }
        return ~crc;
    }

    /// <summary>Reads a little- or big-endian unsigned 16-bit value.</summary>
    public ushort LoadUInt16(int offset, bool littleEndian = true)
    {
        ReadOnlySpan<byte> slice = Slice(offset, sizeof(ushort));
        return littleEndian
            ? BinaryPrimitives.ReadUInt16LittleEndian(slice)
            : BinaryPrimitives.ReadUInt16BigEndian(slice);
    }

    /// <summary>Reads a little- or big-endian unsigned 32-bit value.</summary>
    public uint LoadUInt32(int offset, bool littleEndian = true)
    {
        ReadOnlySpan<byte> slice = Slice(offset, sizeof(uint));
        return littleEndian
            ? BinaryPrimitives.ReadUInt32LittleEndian(slice)
            : BinaryPrimitives.ReadUInt32BigEndian(slice);
    }

    /// <summary>Reads a little- or big-endian unsigned 64-bit value.</summary>
    public ulong LoadUInt64(int offset, bool littleEndian = true)
    {
        ReadOnlySpan<byte> slice = Slice(offset, sizeof(ulong));
        return littleEndian
            ? BinaryPrimitives.ReadUInt64LittleEndian(slice)
            : BinaryPrimitives.ReadUInt64BigEndian(slice);
    }

    private ReadOnlySpan<byte> Slice(int offset, int width)
    {
        return offset < 0 || offset > _payload.Length || width > _payload.Length - offset
            ? throw new ArgumentOutOfRangeException(nameof(offset))
            : _payload.Slice(offset, width);
    }

    internal static void WarmUp()
    {
        RuntimeHelpers.RunClassConstructor(typeof(ShmBorrow).TypeHandle);
    }

    private static uint[] BuildCrcTable()
    {
        uint[] table = new uint[256];
        for (uint index = 0; index < 256; index++)
        {
            uint value = index;
            for (int bit = 0; bit < 8; bit++)
            {
                uint mask = 0u - (value & 1u);
                value = (value >> 1) ^ (0xedb88320u & mask);
            }
            table[index] = value;
        }
        return table;
    }
}

/// <summary>A destructive filter over a callback-scoped payload.</summary>
public delegate bool ShmBorrowPredicate(scoped ShmBorrow payload);

/// <summary>A terminal action over a callback-scoped payload.</summary>
public delegate ShmFlow ShmBorrowAction(scoped ShmBorrow payload);

/// <summary>
/// A terminal action that also chooses the message's native disposition.
/// </summary>
public delegate ShmDisposition ShmDispositionReader<TState>(
    TState state,
    scoped ShmBorrow payload);

/// <summary>A terminal action that chooses a native disposition without state.</summary>
public delegate ShmDisposition ShmDispositionAction(scoped ShmBorrow payload);

/// <summary>
/// Lazy destructive consumer recipe over one <see cref="ShmChannel"/>.
/// </summary>
/// <remarks>
/// <see cref="KeepIf"/> is destructive: a rejected message is released and is
/// unavailable to every consumer. The terminal calls
/// <see cref="ShmChannel.TryReceive{TState}"/> one message at a time; the
/// payload span is valid only during the predicate/action callback.
/// </remarks>
public ref struct ShmConsume
{
    private readonly ShmChannel _channel;
    private ShmBorrowPredicate? _predicate;
    private TimeSpan? _timeout;
    private int _attemptBudget;
    private CancellationToken _cancellation;

    internal ShmConsume(ShmChannel channel)
    {
        _channel = channel;
        _timeout = null;
        _attemptBudget = -1;
        _cancellation = CancellationToken.None;
    }

    /// <summary>Adds a destructive filter. Rejected messages are released.</summary>
    public readonly ShmConsume KeepIf(ShmBorrowPredicate predicate)
    {
        ArgumentNullException.ThrowIfNull(predicate);
        ShmConsume next = this;
        ShmBorrowPredicate? previous = _predicate;
        next._predicate = previous is null
            ? predicate
            : (scoped payload) => previous(payload) && predicate(payload);
        return next;
    }

    /// <summary>Bounds receive attempts, including rejected and empty scans.</summary>
    public readonly ShmConsume AttemptBudget(int attempts)
    {
        ArgumentOutOfRangeException.ThrowIfNegative(attempts);
        ShmConsume next = this;
        next._attemptBudget = attempts;
        return next;
    }

    /// <summary>Adds a cancellation token checked between receive attempts.</summary>
    public readonly ShmConsume WithCancellation(CancellationToken cancellation)
    {
        ShmConsume next = this;
        next._cancellation = cancellation;
        return next;
    }

    /// <summary>
    /// Adds a cooperative timeout measured from the start of the terminal,
    /// not from recipe construction. Negative values are rejected.
    /// </summary>
    public readonly ShmConsume WithTimeout(TimeSpan timeout)
    {
        if (timeout < TimeSpan.Zero)
        {
            ThrowTimeoutOutOfRange(nameof(timeout));
        }
        ShmConsume next = this;
        next._timeout = timeout;
        return next;
    }

    [DoesNotReturn]
    private static void ThrowTimeoutOutOfRange(string paramName)
    {
        // The public API contract requires ActualValue to stay null;
        // ThrowIfLessThan would populate it with the rejected timeout.
        throw new ArgumentOutOfRangeException(paramName);
    }

    /// <summary>Counts matches; <c>Take(0)</c> receives nothing.</summary>
    public readonly ShmBoundedConsume Take(int matches)
    {
        ArgumentOutOfRangeException.ThrowIfNegative(matches);
        return new ShmBoundedConsume(this, matches);
    }

    /// <summary>Non-blocking terminal.</summary>
    public readonly ShmDrainResult TryForEach(ShmBorrowAction action)
    {
        return Run(action, -1, blocking: false);
    }

    /// <summary>Blocking terminal with backoff on an empty queue.</summary>
    public readonly ShmDrainResult ForEach(ShmBorrowAction action)
    {
        return Run(action, -1, blocking: true);
    }

    /// <summary>Non-blocking terminal that chooses a native disposition per message.</summary>
    public readonly ShmDrainResult TryForEachDisposition(
        ShmDispositionAction action)
    {
        ArgumentNullException.ThrowIfNull(action);
        return RunDisposition(
            0,
            (_, scoped payload) => action(payload),
            -1,
            blocking: false);
    }

    /// <summary>Non-blocking terminal with caller-owned state.</summary>
    public readonly ShmDrainResult TryForEachDisposition<TState>(
        TState state,
        ShmDispositionReader<TState> action)
    {
        return RunDisposition(state, action, -1, blocking: false);
    }

    /// <summary>Blocking terminal that chooses a native disposition per message.</summary>
    public readonly ShmDrainResult ForEachDisposition(
        ShmDispositionAction action)
    {
        ArgumentNullException.ThrowIfNull(action);
        return RunDisposition(
            0,
            (_, scoped payload) => action(payload),
            -1,
            blocking: true);
    }

    /// <summary>Blocking terminal with caller-owned state.</summary>
    public readonly ShmDrainResult ForEachDisposition<TState>(
        TState state,
        ShmDispositionReader<TState> action)
    {
        return RunDisposition(state, action, -1, blocking: true);
    }

    internal readonly ShmDrainResult Run(ShmBorrowAction action, int take, bool blocking)
    {
        if (_channel is null)
        {
            throw new InvalidOperationException(
                "the consume recipe has no channel; use ShmChannel.Consume()");
        }
        ArgumentNullException.ThrowIfNull(action);
        long startTimestamp = Stopwatch.GetTimestamp();
        ShmBorrow.WarmUp();
        if (take == 0)
        {
            return new ShmDrainResult(
                ShmDrainStatus.Completed, 0, 0, 0, 0, TakeSatisfied: true);
        }

        MessageState state = new(_predicate, action);
        bool unlimited = _attemptBudget < 0 && blocking;
        long budget = _attemptBudget >= 0
            ? _attemptBudget
            : _channel.Capacity + 1L;
        long attempts = 0;
        long receives = 0;
        long matches = 0;
        long releases = 0;
        int spins = 0;
        int backoffMilliseconds = 1;

        while (true)
        {
            if (take >= 0 && matches >= take)
            {
                return new ShmDrainResult(
                    ShmDrainStatus.Completed, attempts, receives, matches, releases,
                    TakeSatisfied: true);
            }
            if (_cancellation.IsCancellationRequested)
            {
                return Finish(ShmDrainStatus.Canceled, attempts, receives, matches, releases, take);
            }
            if (HasTimedOut(_timeout, startTimestamp))
            {
                return Finish(ShmDrainStatus.TimedOut, attempts, receives, matches, releases, take);
            }
            if (!unlimited && attempts >= budget)
            {
                return Finish(ShmDrainStatus.AttemptBudget, attempts, receives, matches, releases, take);
            }

            attempts++;
            ShmReceiveResult received = _channel.TryReceive(state, MessageState.Reader);
            if (received.Status == ShmReceiveStatus.Empty)
            {
                if (!blocking)
                {
                    return Finish(ShmDrainStatus.Empty, attempts, receives, matches, releases, take);
                }
                if (_cancellation.IsCancellationRequested)
                {
                    return Finish(ShmDrainStatus.Canceled, attempts, receives, matches, releases, take);
                }
                if (HasTimedOut(_timeout, startTimestamp))
                {
                    return Finish(ShmDrainStatus.TimedOut, attempts, receives, matches, releases, take);
                }
                if (!unlimited && attempts >= budget)
                {
                    return Finish(ShmDrainStatus.AttemptBudget, attempts, receives, matches, releases, take);
                }
                WaitForNextAttempt(
                    _timeout,
                    startTimestamp,
                    ref spins,
                    ref backoffMilliseconds);
                continue;
            }

            if (received.Status != ShmReceiveStatus.Ok)
            {
                return received.Status == ShmReceiveStatus.Removed
                    ? Finish(ShmDrainStatus.Removed, attempts, receives, matches, releases, take)
                    : throw received.Status switch
                    {
                        ShmReceiveStatus.Corrupt => Fault(
                            new ShmException(ShmStatus.Corrupt),
                            received, attempts, receives, matches, releases),
                        ShmReceiveStatus.Forked => Fault(
                            new ShmException(ShmStatus.Forked),
                            received, attempts, receives, matches, releases),
                        ShmReceiveStatus.Exhausted => Fault(
                            new ShmException(ShmStatus.Exhausted),
                            received, attempts, receives, matches, releases),
                        ShmReceiveStatus.None
                            or ShmReceiveStatus.Ok
                            or ShmReceiveStatus.Empty
                            or ShmReceiveStatus.Removed => new InvalidOperationException(
                                $"unexpected receive status {received.Status}"),
                        _ => new InvalidOperationException(
                            $"unexpected receive status {received.Status}"),
                    };
            }

            receives++;
            if (!state.Filtered)
            {
                matches++;
            }
            if (received.Cleanup != ShmCleanupOutcome.Succeeded)
            {
                ShmException failure = Fault(
                    new ShmException(
                        received.CleanupStatus == ShmStatus.Ok
                            ? ShmStatus.Corrupt
                            : received.CleanupStatus),
                    received, attempts, receives, matches, releases);
                failure.ActionInvoked = !state.Filtered;
                throw failure;
            }
            releases++;
            if (state.Filtered)
            {
                spins = 0;
                backoffMilliseconds = 1;
                continue;
            }

            if (state.Flow == ShmFlow.Stop)
            {
                return Finish(ShmDrainStatus.Stopped, attempts, receives, matches, releases, take);
            }
            spins = 0;
            backoffMilliseconds = 1;
        }

    }

    internal readonly ShmDrainResult RunDisposition<TState>(
        TState state,
        ShmDispositionReader<TState> action,
        int take,
        bool blocking)
    {
        if (_channel is null)
        {
            throw new InvalidOperationException(
                "the consume recipe has no channel; use ShmChannel.Consume()");
        }
        ArgumentNullException.ThrowIfNull(action);
        long startTimestamp = Stopwatch.GetTimestamp();
        ShmBorrow.WarmUp();
        if (take == 0)
        {
            return new ShmDrainResult(
                ShmDrainStatus.Completed, 0, 0, 0, 0, TakeSatisfied: true);
        }

        DispositionState<TState> messageState = new(state, _predicate, action);
        bool unlimited = _attemptBudget < 0 && blocking;
        long budget = _attemptBudget >= 0
            ? _attemptBudget
            : _channel.Capacity + 1L;
        long attempts = 0;
        long receives = 0;
        long matches = 0;
        long releases = 0;
        long requeues = 0;
        int spins = 0;
        int backoffMilliseconds = 1;

        while (true)
        {
            if (take >= 0 && matches >= take)
            {
                return Finish(
                    ShmDrainStatus.Completed, attempts, receives, matches, releases, take, requeues);
            }
            if (_cancellation.IsCancellationRequested)
            {
                return Finish(
                    ShmDrainStatus.Canceled, attempts, receives, matches, releases, take, requeues);
            }
            if (HasTimedOut(_timeout, startTimestamp))
            {
                return Finish(
                    ShmDrainStatus.TimedOut, attempts, receives, matches, releases, take, requeues);
            }
            if (!unlimited && attempts >= budget)
            {
                return Finish(
                    ShmDrainStatus.AttemptBudget,
                    attempts, receives, matches, releases, take, requeues);
            }

            attempts++;
            ShmDispositionResult received = _channel.TryReceiveDisposition(
                messageState, DispositionState<TState>.Reader);
            if (received.Status == ShmReceiveStatus.Empty)
            {
                if (!blocking)
                {
                    return Finish(
                        ShmDrainStatus.Empty, attempts, receives, matches, releases, take, requeues);
                }
                if (_cancellation.IsCancellationRequested)
                {
                    return Finish(
                        ShmDrainStatus.Canceled,
                        attempts, receives, matches, releases, take, requeues);
                }
                if (HasTimedOut(_timeout, startTimestamp))
                {
                    return Finish(
                        ShmDrainStatus.TimedOut,
                        attempts, receives, matches, releases, take, requeues);
                }
                if (!unlimited && attempts >= budget)
                {
                    return Finish(
                        ShmDrainStatus.AttemptBudget,
                        attempts, receives, matches, releases, take, requeues);
                }
                WaitForNextAttempt(
                    _timeout,
                    startTimestamp,
                    ref spins,
                    ref backoffMilliseconds);
                continue;
            }

            if (received.Status != ShmReceiveStatus.Ok)
            {
                return received.Status == ShmReceiveStatus.Removed
                    ? Finish(
                        ShmDrainStatus.Removed,
                        attempts, receives, matches, releases, take, requeues)
                    : throw received.Status switch
                    {
                        ShmReceiveStatus.Corrupt => Fault(
                            new ShmException(ShmStatus.Corrupt),
                            AsReceiveResult(received), attempts, receives, matches, releases),
                        ShmReceiveStatus.Forked => Fault(
                            new ShmException(ShmStatus.Forked),
                            AsReceiveResult(received), attempts, receives, matches, releases),
                        ShmReceiveStatus.Exhausted => Fault(
                            new ShmException(ShmStatus.Exhausted),
                            AsReceiveResult(received), attempts, receives, matches, releases),
                        ShmReceiveStatus.None
                            or ShmReceiveStatus.Ok
                            or ShmReceiveStatus.Empty
                            or ShmReceiveStatus.Removed => new InvalidOperationException(
                                $"unexpected receive status {received.Status}"),
                        _ => new InvalidOperationException(
                            $"unexpected receive status {received.Status}"),
                    };
            }

            receives++;
            if (!messageState.Filtered)
            {
                matches++;
            }
            if (received.Cleanup != ShmCleanupOutcome.Succeeded)
            {
                ShmException failure = Fault(
                    new ShmException(
                        received.CleanupStatus == ShmStatus.Ok
                            ? ShmStatus.Corrupt
                            : received.CleanupStatus),
                    AsReceiveResult(received), attempts, receives, matches, releases,
                    requeues);
                failure.ActionInvoked = !messageState.Filtered;
                if (!messageState.Filtered)
                {
                    failure.Disposition = received.Disposition;
                }
                throw failure;
            }

            if (received.Disposition == ShmDisposition.Requeue)
            {
                requeues++;
                return Finish(
                    ShmDrainStatus.Requeued,
                    attempts, receives, matches, releases, take, requeues);
            }

            releases++;
            if (messageState.Filtered)
            {
                spins = 0;
                backoffMilliseconds = 1;
                continue;
            }
            if (received.Disposition == ShmDisposition.AckAndStop)
            {
                return Finish(
                    ShmDrainStatus.Stopped,
                    attempts, receives, matches, releases, take, requeues);
            }
            spins = 0;
            backoffMilliseconds = 1;
        }
    }

    private static ShmReceiveResult AsReceiveResult(ShmDispositionResult received)
    {
        return new(received.Status, received.Cleanup, received.CleanupStatus);
    }

    private static ShmException Fault(
        ShmException failure,
        ShmReceiveResult received,
        long attempts,
        long receives,
        long matches,
        long releases,
        long requeues = 0)
    {
        failure.Attempts = attempts;
        failure.Receives = receives;
        failure.Matches = matches;
        failure.Releases = releases;
        failure.Requeues = requeues;
        failure.ReceiveStatus = received.Status;
        failure.Cleanup = received.Cleanup;
        failure.CleanupStatus = received.CleanupStatus;
        return failure;
    }

    private static ShmDrainResult Finish(
        ShmDrainStatus status,
        long attempts,
        long receives,
        long matches,
        long releases,
        int take,
        long requeues = 0)
    {
        return new(status, attempts, receives, matches, releases,
            TakeSatisfied: take >= 0 && matches >= take)
        {
            Requeues = requeues,
        };
    }

    private static bool HasTimedOut(TimeSpan? timeout, long startTimestamp)
    {
        return timeout is TimeSpan limit && Stopwatch.GetElapsedTime(startTimestamp) >= limit;
    }

    private static void WaitForNextAttempt(
        TimeSpan? timeout,
        long startTimestamp,
        ref int spins,
        ref int backoffMilliseconds)
    {
        if (spins < 64)
        {
            spins++;
            _ = Thread.Yield();
            return;
        }

        TimeSpan delay = TimeSpan.FromMilliseconds(backoffMilliseconds);
        if (timeout is TimeSpan limit)
        {
            TimeSpan remaining = limit - Stopwatch.GetElapsedTime(startTimestamp);
            if (remaining <= TimeSpan.Zero)
            {
                return;
            }
            if (remaining < delay)
            {
                delay = remaining;
            }
        }
        if (delay > TimeSpan.Zero)
        {
            Thread.Sleep(delay);
            if (backoffMilliseconds < 2)
            {
                backoffMilliseconds *= 2;
            }
        }
    }

    private sealed class MessageState
    {
        internal static readonly ShmMessageReader<MessageState> Reader =
            static (state, scoped payload) =>
            {
                ShmBorrow borrow = new(payload);
                if (state.Predicate is not null && !state.Predicate(borrow))
                {
                    state.Filtered = true;
                    return;
                }
                state.Filtered = false;
                state.Flow = state.Action(borrow);
            };

        internal MessageState(ShmBorrowPredicate? predicate, ShmBorrowAction action)
        {
            Predicate = predicate;
            Action = action;
        }

        internal ShmBorrowPredicate? Predicate { get; }

        internal ShmBorrowAction Action { get; }

        internal bool Filtered { get; set; }

        internal ShmFlow Flow { get; set; }
    }

    private sealed class DispositionState<TState>
    {
        internal static readonly ShmDispositionReader<DispositionState<TState>> Reader =
            static (state, scoped payload) =>
            {
                if (state.Predicate is not null && !state.Predicate(payload))
                {
                    state.Filtered = true;
                    return ShmDisposition.Ack;
                }
                state.Filtered = false;
                return state.Action(state.State, payload);
            };

        internal DispositionState(
            TState state,
            ShmBorrowPredicate? predicate,
            ShmDispositionReader<TState> action)
        {
            State = state;
            Predicate = predicate;
            Action = action;
        }

        internal TState State { get; }

        internal ShmBorrowPredicate? Predicate { get; }

        internal ShmDispositionReader<TState> Action { get; }

        internal bool Filtered { get; set; }
    }
}

/// <summary>A consume recipe with a fixed take count.</summary>
public readonly ref struct ShmBoundedConsume
{
    private readonly ShmConsume _consume;
    private readonly int _take;

    internal ShmBoundedConsume(ShmConsume consume, int take)
    {
        _consume = consume;
        _take = take;
    }

    /// <summary>Adds a destructive filter before the fixed take count.</summary>
    public ShmBoundedConsume KeepIf(ShmBorrowPredicate predicate)
    {
        return new(_consume.KeepIf(predicate), _take);
    }

    /// <summary>Adds an attempt budget before the fixed take count.</summary>
    public ShmBoundedConsume AttemptBudget(int attempts)
    {
        return new(_consume.AttemptBudget(attempts), _take);
    }

    /// <summary>Adds cancellation before the fixed take count.</summary>
    public ShmBoundedConsume WithCancellation(CancellationToken cancellation)
    {
        return new(_consume.WithCancellation(cancellation), _take);
    }

    /// <summary>Adds a cooperative timeout before the fixed take count.</summary>
    public ShmBoundedConsume WithTimeout(TimeSpan timeout)
    {
        return new(_consume.WithTimeout(timeout), _take);
    }

    /// <summary>Non-blocking bounded terminal.</summary>
    public ShmDrainResult TryForEach(ShmBorrowAction action)
    {
        return _consume.Run(action, _take, blocking: false);
    }

    /// <summary>Blocking bounded terminal.</summary>
    public ShmDrainResult ForEach(ShmBorrowAction action)
    {
        return _consume.Run(action, _take, blocking: true);
    }

    /// <summary>Non-blocking bounded terminal with a native disposition.</summary>
    public ShmDrainResult TryForEachDisposition(
        ShmDispositionAction action)
    {
        ArgumentNullException.ThrowIfNull(action);
        return _consume.RunDisposition(
            0,
            (_, scoped payload) => action(payload),
            _take,
            blocking: false);
    }

    /// <summary>Non-blocking bounded terminal with caller-owned state.</summary>
    public ShmDrainResult TryForEachDisposition<TState>(
        TState state,
        ShmDispositionReader<TState> action)
    {
        return _consume.RunDisposition(state, action, _take, blocking: false);
    }

    /// <summary>Blocking bounded terminal with a native disposition.</summary>
    public ShmDrainResult ForEachDisposition(
        ShmDispositionAction action)
    {
        ArgumentNullException.ThrowIfNull(action);
        return _consume.RunDisposition(
            0,
            (_, scoped payload) => action(payload),
            _take,
            blocking: true);
    }

    /// <summary>Blocking bounded terminal with caller-owned state.</summary>
    public ShmDrainResult ForEachDisposition<TState>(
        TState state,
        ShmDispositionReader<TState> action)
    {
        return _consume.RunDisposition(state, action, _take, blocking: true);
    }
}
