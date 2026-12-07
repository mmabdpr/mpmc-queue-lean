// Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
// SPDX-License-Identifier: CPAL-1.0
// The contents of this file are subject to the Common Public Attribution
// License Version 1.0 (the "License"); you may not use this file except in
// compliance with the License. You may obtain a copy of the License at
// https://opensource.org/license/cpal-1-0.
// The Original Code is mpmc-lean. The Initial Developer is Mohammad Mahdi
// Abdollahpour. See LICENSE and NOTICE.

using System.Diagnostics.CodeAnalysis;

namespace Mpmc.Lean;

/// <summary>Declares which other processes may attach to a channel.</summary>
[SuppressMessage(
    "Design",
    "CA1028:Enum Storage should be Int32",
    Justification = "The underlying type mirrors the native uint32_t peers field in the fixed C ABI; changing it would alter the public enum contract.")]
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
    /// <summary>The operation completed successfully.</summary>
    Ok = 0,

    /// <summary>No message was available to receive.</summary>
    Empty = 1,

    /// <summary>No free slot or buffer was available.</summary>
    NoBuffer = 2,

    /// <summary>The payload exceeds the configured slot size.</summary>
    TooLarge = 3,

    /// <summary>The queue publication or consumption horizon is exhausted.</summary>
    Exhausted = 4,

    /// <summary>The channel was removed.</summary>
    Removed = 5,

    /// <summary>An object or descriptor failed validation.</summary>
    Corrupt = 6,

    /// <summary>The handle was inherited across fork and is unusable in the child.</summary>
    Forked = 7,

    /// <summary>The handle or token was invalid.</summary>
    Invalid = 8,

    /// <summary>The channel name is invalid.</summary>
    InvalidName = 9,

    /// <summary>The channel configuration is invalid.</summary>
    InvalidConfig = 10,

    /// <summary>Peer trust was not declared as required.</summary>
    TrustNotDeclared = 11,

    /// <summary>A native operation timed out, such as a lock acquisition.</summary>
    Timeout = 12,

    /// <summary>The channel is busy.</summary>
    Busy = 13,

    /// <summary>The attached channel identity does not match.</summary>
    Mismatch = 14,

    /// <summary>The channel version or atomic ABI does not match.</summary>
    VersionMismatch = 15,

    /// <summary>Permission was denied.</summary>
    Permission = 16,

    /// <summary>An I/O error occurred.</summary>
    Io = 17,

    /// <summary>The platform or filesystem is unsupported.</summary>
    Unsupported = 18,

    /// <summary>Shared-memory space is exhausted.</summary>
    NoSpace = 19,

    /// <summary>The channel was not found.</summary>
    NotFound = 20,

    /// <summary>The channel name collided with a live or unrecoverable object.</summary>
    NameCollision = 21,
}

/// <summary>Outcome of a send/reservation disposition.</summary>
public enum ShmSendDisposition
{
    /// <summary>No disposition was attempted.</summary>
    None = 0,

    /// <summary>The reserved message was published.</summary>
    Published,

    /// <summary>The writer canceled the reservation.</summary>
    Canceled,

    /// <summary>The disposition attempt failed.</summary>
    Failed,
}

/// <summary>Primary status of a send or reservation operation.</summary>
public enum ShmSendStatus
{
    /// <summary>No send was attempted.</summary>
    None = 0,

    /// <summary>The message was accepted.</summary>
    Ok,

    /// <summary>No free slot or buffer was available.</summary>
    NoBuffer,

    /// <summary>The payload exceeds the configured slot size.</summary>
    TooLarge,

    /// <summary>The queue publication horizon is exhausted.</summary>
    Exhausted,

    /// <summary>The channel was removed.</summary>
    Removed,

    /// <summary>An object or descriptor failed validation.</summary>
    Corrupt,

    /// <summary>The handle was inherited across fork and is unusable in the child.</summary>
    Forked,
}

/// <summary>Primary status of a receive operation.</summary>
public enum ShmReceiveStatus
{
    /// <summary>No receive was attempted.</summary>
    None = 0,

    /// <summary>A message was delivered.</summary>
    Ok,

    /// <summary>No message was available.</summary>
    Empty,

    /// <summary>The queue consumption horizon is exhausted.</summary>
    Exhausted,

    /// <summary>The channel was removed.</summary>
    Removed,

    /// <summary>An object or descriptor failed validation.</summary>
    Corrupt,

    /// <summary>The handle was inherited across fork and is unusable in the child.</summary>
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
    [SuppressMessage(
        "Naming",
        "CA1707:Identifiers should not contain underscores",
        Justification = "x86_64 is the canonical architecture spelling used by the native ABI.")]
    X86_64Cmpxchg16B = 1,

    /// <summary>arm64 large-system-extension CASPAL.</summary>
    Arm64Lse = 2,

    /// <summary>arm64 baseline LL/SC; functional and experimental under contention.</summary>
    Arm64LlscExperimental = 3,
}

/// <summary>A shared-memory channel operation failed before it could proceed.</summary>
[SuppressMessage(
    "Design",
    "CA1032:Implement standard exception constructors",
    Justification = "ShmException requires a native ShmStatus; parameterless and message-only constructors would fabricate an Ok status, and the sealed type is never serialized.")]
public sealed class ShmException(ShmStatus status)
    : Exception(ShmNative.StatusText(status))
{
    /// <summary>Native status that caused the failure.</summary>
    public ShmStatus Status { get; } = status;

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
