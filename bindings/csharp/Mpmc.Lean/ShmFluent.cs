// Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
// SPDX-License-Identifier: CPAL-1.0
// The contents of this file are subject to the Common Public Attribution
// License Version 1.0 (the "License"); you may not use this file except in
// compliance with the License. You may obtain a copy of the License at
// https://opensource.org/license/cpal-1-0.
// The Original Code is mpmc-lean. The Initial Developer is Mohammad Mahdi
// Abdollahpour. See LICENSE and NOTICE.

using System.Buffers.Binary;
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
    /// <summary>True for every normal terminal observation.</summary>
    public bool IsOk => Status is ShmDrainStatus.Completed
        or ShmDrainStatus.Stopped
        or ShmDrainStatus.AttemptBudget
        or ShmDrainStatus.Empty
        or ShmDrainStatus.Removed
        or ShmDrainStatus.Canceled;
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

    internal ShmBorrow(ReadOnlySpan<byte> payload) => _payload = payload;

    /// <summary>Payload length in bytes.</summary>
    public int Size => _payload.Length;

    /// <summary>True for a zero-length payload or a default view.</summary>
    public bool IsEmpty => _payload.IsEmpty;

    /// <summary>Returns a byte by value; throws when the index is out of range.</summary>
    public byte At(int index)
    {
        if ((uint)index >= (uint)_payload.Length)
        {
            throw new ArgumentOutOfRangeException(nameof(index));
        }
        return _payload[index];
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
    public int Compare(in ShmBorrow other) => _payload.SequenceCompareTo(other._payload);

    /// <summary>Index of the first matching byte, or -1.</summary>
    public int Find(byte value) => _payload.IndexOf(value);

    /// <summary>True when the payload starts with a caller-owned prefix.</summary>
    public bool StartsWith(ReadOnlySpan<byte> prefix) => _payload.StartsWith(prefix);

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
        if (offset < 0 || offset > _payload.Length || width > _payload.Length - offset)
        {
            throw new ArgumentOutOfRangeException(nameof(offset));
        }
        return _payload.Slice(offset, width);
    }

    internal static void WarmUp() =>
        RuntimeHelpers.RunClassConstructor(typeof(ShmBorrow).TypeHandle);

    private static uint[] BuildCrcTable()
    {
        var table = new uint[256];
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
    private int _attemptBudget;
    private CancellationToken _cancellation;

    internal ShmConsume(ShmChannel channel)
    {
        _channel = channel;
        _attemptBudget = -1;
        _cancellation = CancellationToken.None;
    }

    /// <summary>Adds a destructive filter. Rejected messages are released.</summary>
    public ShmConsume KeepIf(ShmBorrowPredicate predicate)
    {
        ArgumentNullException.ThrowIfNull(predicate);
        var next = this;
        ShmBorrowPredicate? previous = _predicate;
        next._predicate = previous is null
            ? predicate
            : (scoped ShmBorrow payload) => previous(payload) && predicate(payload);
        return next;
    }

    /// <summary>Bounds receive attempts, including rejected and empty scans.</summary>
    public ShmConsume AttemptBudget(int attempts)
    {
        ArgumentOutOfRangeException.ThrowIfNegative(attempts);
        var next = this;
        next._attemptBudget = attempts;
        return next;
    }

    /// <summary>Adds a cancellation token checked between receive attempts.</summary>
    public ShmConsume WithCancellation(CancellationToken cancellation)
    {
        var next = this;
        next._cancellation = cancellation;
        return next;
    }

    /// <summary>Counts matches; <c>Take(0)</c> receives nothing.</summary>
    public ShmBoundedConsume Take(int matches)
    {
        ArgumentOutOfRangeException.ThrowIfNegative(matches);
        return new ShmBoundedConsume(this, matches);
    }

    /// <summary>Non-blocking terminal.</summary>
    public ShmDrainResult TryForEach(ShmBorrowAction action) => Run(action, -1, blocking: false);

    /// <summary>Blocking terminal with backoff on an empty queue.</summary>
    public ShmDrainResult ForEach(ShmBorrowAction action) => Run(action, -1, blocking: true);

    internal ShmDrainResult Run(ShmBorrowAction action, int take, bool blocking)
    {
        if (_channel is null)
        {
            throw new InvalidOperationException(
                "the consume recipe has no channel; use ShmChannel.Consume()");
        }
        ArgumentNullException.ThrowIfNull(action);
        ShmBorrow.WarmUp();
        if (take == 0)
        {
            return new ShmDrainResult(
                ShmDrainStatus.Completed, 0, 0, 0, 0, TakeSatisfied: true);
        }

        var state = new MessageState(_predicate, action);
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
        const int maxBackoffMilliseconds = 2;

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
                if (!unlimited && attempts >= budget)
                {
                    return Finish(ShmDrainStatus.AttemptBudget, attempts, receives, matches, releases, take);
                }
                if (spins < 64)
                {
                    spins++;
                    Thread.Yield();
                }
                else
                {
                    Thread.Sleep(backoffMilliseconds);
                    if (backoffMilliseconds < maxBackoffMilliseconds)
                    {
                        backoffMilliseconds *= 2;
                    }
                }
                continue;
            }

            if (received.Status != ShmReceiveStatus.Ok)
            {
                if (received.Status == ShmReceiveStatus.Removed)
                {
                    return Finish(ShmDrainStatus.Removed, attempts, receives, matches, releases, take);
                }
                throw received.Status switch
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

    private static ShmException Fault(
        ShmException failure,
        ShmReceiveResult received,
        long attempts,
        long receives,
        long matches,
        long releases)
    {
        failure.Attempts = attempts;
        failure.Receives = receives;
        failure.Matches = matches;
        failure.Releases = releases;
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
        int take) =>
        new(status, attempts, receives, matches, releases,
            TakeSatisfied: take >= 0 && matches >= take);

    private sealed class MessageState
    {
        internal static readonly ShmMessageReader<MessageState> Reader =
            static (MessageState state, scoped ReadOnlySpan<byte> payload) =>
            {
                var borrow = new ShmBorrow(payload);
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
    public ShmBoundedConsume KeepIf(ShmBorrowPredicate predicate) =>
        new(_consume.KeepIf(predicate), _take);

    /// <summary>Adds an attempt budget before the fixed take count.</summary>
    public ShmBoundedConsume AttemptBudget(int attempts) =>
        new(_consume.AttemptBudget(attempts), _take);

    /// <summary>Adds cancellation before the fixed take count.</summary>
    public ShmBoundedConsume WithCancellation(CancellationToken cancellation) =>
        new(_consume.WithCancellation(cancellation), _take);

    /// <summary>Non-blocking bounded terminal.</summary>
    public ShmDrainResult TryForEach(ShmBorrowAction action) =>
        _consume.Run(action, _take, blocking: false);

    /// <summary>Blocking bounded terminal.</summary>
    public ShmDrainResult ForEach(ShmBorrowAction action) =>
        _consume.Run(action, _take, blocking: true);
}
