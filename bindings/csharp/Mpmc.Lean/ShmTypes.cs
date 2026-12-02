// Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
// SPDX-License-Identifier: CPAL-1.0
// The contents of this file are subject to the Common Public Attribution
// License Version 1.0 (the "License"); you may not use this file except in
// compliance with the License. You may obtain a copy of the License at
// https://opensource.org/license/cpal-1-0.
// The Original Code is mpmc-lean. The Initial Developer is Mohammad Mahdi
// Abdollahpour. See LICENSE and NOTICE.

namespace Mpmc.Lean;

/// <summary>Declares which other processes may attach to a channel.</summary>
public enum ShmPeers : uint
{
    /// <summary>No trust is declared; <c>Connect</c> fails closed.</summary>
    None = 0,

    /// <summary>
    /// Every process that can attach is protocol-conforming and runs as the
    /// same user. This is a precondition, not a sandbox.
    /// </summary>
    SameUid = 1,
}

/// <summary>Configuration for a named shared-memory channel.</summary>
/// <param name="Capacity">Number of fixed slots; a power of two in [2, 2^24].</param>
/// <param name="SlotSize">Maximum payload size in bytes, in [1, 2^30].</param>
/// <param name="Peers">
/// Must explicitly be <see cref="ShmPeers.SameUid"/> to create or attach.
/// </param>
public readonly record struct ShmOptions(
    int Capacity,
    int SlotSize,
    ShmPeers Peers = ShmPeers.None);

/// <summary>Native shared-memory status values.</summary>
public enum ShmStatus : int
{
    Ok = 0,
    Empty = 1,
    NoBuffer = 2,
    TooLarge = 3,
    Exhausted = 4,
    Removed = 5,
    Corrupt = 6,
    Forked = 7,
    Invalid = 8,
    InvalidName = 9,
    InvalidConfig = 10,
    TrustNotDeclared = 11,
    Timeout = 12,
    Busy = 13,
    Mismatch = 14,
    VersionMismatch = 15,
    Permission = 16,
    Io = 17,
    Unsupported = 18,
    NoSpace = 19,
    NotFound = 20,
    NameCollision = 21,
}

/// <summary>Outcome of a send/reservation disposition.</summary>
public enum ShmSendDisposition
{
    None = 0,
    Published,
    Canceled,
    Failed,
}

/// <summary>Primary status of a send or reservation operation.</summary>
public enum ShmSendStatus
{
    None = 0,
    Ok,
    NoBuffer,
    TooLarge,
    Exhausted,
    Removed,
    Corrupt,
    Forked,
}

/// <summary>Primary status of a receive operation.</summary>
public enum ShmReceiveStatus
{
    None = 0,
    Ok,
    Empty,
    Exhausted,
    Removed,
    Corrupt,
    Forked,
}

/// <summary>Observability of a separate token-recycling call.</summary>
public enum ShmCleanupOutcome
{
    /// <summary>No separate cleanup call was made.</summary>
    NotAttempted = 0,

    /// <summary>The wrapper's cleanup call succeeded.</summary>
    Succeeded,

    /// <summary>The wrapper's cleanup call failed.</summary>
    Failed,

    /// <summary>The native path may have tried to recycle internally; its result is not exposed.</summary>
    Unknown,
}

/// <summary>Nonallocating send outcome with delivery and cleanup information.</summary>
public readonly record struct ShmSendResult(
    ShmSendDisposition Disposition,
    ShmSendStatus Status,
    ShmCleanupOutcome Cleanup,
    ShmStatus CleanupStatus)
{
    /// <summary>True only when a message was published successfully.</summary>
    public bool IsPublished => Disposition == ShmSendDisposition.Published && Status == ShmSendStatus.Ok;

    /// <summary>True when the writer explicitly cancelled the reservation.</summary>
    public bool IsCanceled => Disposition == ShmSendDisposition.Canceled;
}

/// <summary>Nonallocating receive outcome with delivery and cleanup information.</summary>
/// <remarks>
/// <see cref="Status"/> is <see cref="ShmReceiveStatus.Ok"/> when a message was
/// delivered. A later release failure is reported only in
/// <see cref="Cleanup"/> and <see cref="CleanupStatus"/>.
/// </remarks>
public readonly record struct ShmReceiveResult(
    ShmReceiveStatus Status,
    ShmCleanupOutcome Cleanup,
    ShmStatus CleanupStatus)
{
    /// <summary>True when a message was delivered.</summary>
    public bool IsDelivered => Status == ShmReceiveStatus.Ok;
}

/// <summary>128-bit channel generation nonce.</summary>
public readonly record struct ShmGeneration(UInt128 Value);

/// <summary>
/// The compiled 16-byte atomic backend selected after the native runtime CPU
/// gate. This is an observation of the instruction sequence in use, not a
/// proof of lock-freedom, wait-freedom, or liveness.
/// </summary>
public enum ShmAtomicBackend
{
    /// <summary>No shared-memory atomic backend is available.</summary>
    Unavailable = 0,

    /// <summary>x86-64 CMPXCHG16B.</summary>
    X86_64Cmpxchg16B = 1,

    /// <summary>arm64 large-system-extension CASPAL.</summary>
    Arm64Lse = 2,

    /// <summary>arm64 baseline LL/SC; functional and experimental under contention.</summary>
    Arm64LlscExperimental = 3,
}

/// <summary>A shared-memory channel operation failed before it could proceed.</summary>
public sealed class ShmException : Exception
{
    /// <summary>Creates an exception with the native status text.</summary>
    public ShmException(ShmStatus status)
        : base(ShmNative.StatusText(status))
    {
        Status = status;
    }

    /// <summary>Native status that caused the failure.</summary>
    public ShmStatus Status { get; }

    /// <summary>The same status as its native integer value.</summary>
    public int NativeStatusCode => (int)Status;

    /// <summary>Receive attempts made before a fluent drain failed.</summary>
    public long Attempts { get; internal set; }

    /// <summary>Messages acquired before a fluent drain failed.</summary>
    public long Receives { get; internal set; }

    /// <summary>Post-filter matches reached before a fluent drain failed.</summary>
    public long Matches { get; internal set; }

    /// <summary>Message tokens released successfully before the failure.</summary>
    public long Releases { get; internal set; }

    /// <summary>The receive status that stopped the drain, when applicable.</summary>
    public ShmReceiveStatus? ReceiveStatus { get; internal set; }

    /// <summary>The cleanup outcome for the token associated with the failure.</summary>
    public ShmCleanupOutcome? Cleanup { get; internal set; }

    /// <summary>The native status of the failed cleanup call, when applicable.</summary>
    public ShmStatus? CleanupStatus { get; internal set; }

    /// <summary>True when the user action had already returned before the failure.</summary>
    public bool ActionInvoked { get; internal set; }

    /// <summary>
    /// The disposition attempted when a fluent disposition terminal failed
    /// after invoking its action, or <c>null</c> before that point.
    /// </summary>
    public ShmDisposition? Disposition { get; internal set; }

    /// <summary>Successful requeues completed before a fluent failure.</summary>
    public long Requeues { get; internal set; }
}
