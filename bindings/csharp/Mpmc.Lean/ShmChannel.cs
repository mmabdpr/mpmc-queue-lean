// Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
// SPDX-License-Identifier: CPAL-1.0
// The contents of this file are subject to the Common Public Attribution
// License Version 1.0 (the "License"); you may not use this file except in
// compliance with the License. You may obtain a copy of the License at
// https://opensource.org/license/cpal-1-0.
// The Original Code is mpmc-lean. The Initial Developer is Mohammad Mahdi
// Abdollahpour. See LICENSE and NOTICE.

using System.Diagnostics.CodeAnalysis;
using System.Text;
using Mpmc.Lean.Interop;

namespace Mpmc.Lean;

/// <summary>
/// A named, same-machine multi-process channel with fixed-size slots and
/// zero-copy payload callbacks.
/// </summary>
public sealed class ShmChannel : IDisposable
{
    private const int MaxNameBytes = 200;
    private static readonly UTF8Encoding StrictUtf8 = new(false, true);
    private readonly ShmHandle _handle;
    private int _disposed;
    private long _recycleFailures;

    private ShmChannel(string name, ShmHandle handle, int capacity, int slotSize, ShmGeneration generation)
    {
        Name = name;
        _handle = handle;
        Capacity = capacity;
        SlotSize = slotSize;
        Generation = generation;
    }

    /// <summary>Public channel name.</summary>
    public string Name { get; }

    /// <summary>Failed native recycles observed by this handle.</summary>
    public long RecycleFailures => Interlocked.Read(ref _recycleFailures);

    internal void NoteRecycleFailure()
    {
        _ = Interlocked.Increment(ref _recycleFailures);
    }

    /// <summary>Fixed slot count.</summary>
    public int Capacity { get; }

    /// <summary>Maximum payload size in bytes.</summary>
    public int SlotSize { get; }

    /// <summary>Generation nonce captured at connect time.</summary>
    public ShmGeneration Generation { get; }

    /// <summary>
    /// The compiled 16-byte atomic backend selected for this process after the
    /// native runtime CPU gate. This is an observation of the instruction
    /// sequence in use, not a proof of lock-freedom, wait-freedom, or liveness.
    /// </summary>
    public static ShmAtomicBackend AtomicBackend
    {
        get
        {
            ShmNative.EnsureDispositionCompatible();
            return NativeMethods.ShmAtomicBackendClass() switch
            {
                (int)ShmAtomicBackend.Unavailable => ShmAtomicBackend.Unavailable,
                (int)ShmAtomicBackend.X86_64Cmpxchg16B => ShmAtomicBackend.X86_64Cmpxchg16B,
                (int)ShmAtomicBackend.Arm64Lse => ShmAtomicBackend.Arm64Lse,
                (int)ShmAtomicBackend.Arm64LlscExperimental => ShmAtomicBackend.Arm64LlscExperimental,
                int value => throw new PlatformNotSupportedException(
                    $"native shared-memory atomic backend is {value}"),
            };
        }
    }

    internal nint Raw => _handle.Raw;

#if MPMC_CSHARP_TESTING
    internal Action? TestAfterAddRef;


    internal void TestExhaustDataQueue()
    {
        NativeMethods.ShmTestExhaustDataQueue(_handle.Raw);
    }

    internal void TestRestoreLimits()
    {
        NativeMethods.ShmTestRestoreLimits(_handle.Raw);
    }

    internal static ulong TestReleaseAttempts()
    {
        return NativeMethods.ShmTestReleaseAttempts();
    }

    internal static void TestResetReleaseAttempts()
    {
        NativeMethods.ShmTestResetReleaseAttempts();
    }
#endif

    internal void AcquireLease()
    {
        ThrowIfDisposed();
        _handle.AddRef();
#if MPMC_CSHARP_TESTING
        TestAfterAddRef?.Invoke();
#endif
        bool disposed = Volatile.Read(ref _disposed) != 0;
        if (disposed)
        {
            _handle.ReleaseRef();
            ThrowIfDisposed();
        }
    }

    private void ThrowIfDisposed()
    {
        if (Volatile.Read(ref _disposed) != 0)
        {
            ThrowDisposed();
        }
    }

    [DoesNotReturn]
    private static void ThrowDisposed()
    {
        // The public API contract requires ObjectName to be the short type
        // name; ObjectDisposedException.ThrowIf reports the full type name.
        throw new ObjectDisposedException(nameof(ShmChannel));
    }

    internal void ReleaseRef()
    {
        _handle.ReleaseRef();
    }

    /// <summary>
    /// Creates or attaches a channel. The same-UID peer contract must be
    /// declared explicitly with <see cref="ShmPeers.SameUid"/>.
    /// </summary>
    /// <exception cref="ShmException">The native connect failed.</exception>
    public static ShmChannel Connect(string name, in ShmOptions options)
    {
        return !TryConnect(name, options, out ShmChannel? channel, out ShmStatus status) ? throw new ShmException(status) : channel;
    }

    /// <summary>Attempts to create or attach a channel without throwing for native failures.</summary>
    public static bool TryConnect(
        string name,
        in ShmOptions options,
        [NotNullWhen(true)] out ShmChannel? channel,
        out ShmStatus status)
    {
        ArgumentNullException.ThrowIfNull(name);
        channel = null;
        status = ValidateOptions(options);
        if (status != ShmStatus.Ok)
        {
            return false;
        }

        ShmNative.EnsureCompatible();
        Span<byte> encoded = stackalloc byte[MaxNameBytes + 2];
        if (!TryEncodeName(name, encoded, out int nameBytes))
        {
            status = ShmStatus.InvalidName;
            return false;
        }

        nint pointer;
        int nativeStatus;
        unsafe
        {
            ShmConfig config = new()
            {
                Size = (uint)sizeof(ShmConfig),
                Peers = (uint)options.Peers,
                Slots = (ulong)options.Capacity,
                SlotSize = (ulong)options.SlotSize,
            };
            fixed (byte* namePointer = encoded)
            {
                pointer = NativeMethods.ShmConnect(namePointer, ref config, out nativeStatus);
            }
        }

        if (pointer == 0)
        {
            status = nativeStatus == 0 ? ShmStatus.Invalid : (ShmStatus)nativeStatus;
            return false;
        }

        ShmHandle handle = new(pointer);
        ulong capacity = NativeMethods.ShmCapacity(pointer);
        ulong slotSize = NativeMethods.ShmSlotSize(pointer);
        if (capacity > int.MaxValue || slotSize > int.MaxValue || slotSize < 1)
        {
            handle.Dispose();
            status = ShmStatus.Corrupt;
            return false;
        }

        ShmNonce nonce = NativeMethods.ShmGeneration(pointer);
        channel = new ShmChannel(
            name,
            handle,
            (int)capacity,
            (int)slotSize,
            new ShmGeneration(((UInt128)nonce.Hi << 64) | nonce.Lo));
        status = ShmStatus.Ok;
        return true;
    }

    /// <summary>Marks a channel for retirement; a missing object returns <see cref="ShmStatus.NotFound"/>.</summary>
    public static ShmStatus Remove(string name)
    {
        ArgumentNullException.ThrowIfNull(name);
        return RemoveOrRecover(name, recover: false);
    }

    /// <summary>Explicitly recovers a pre-prefix creator death; missing is <see cref="ShmStatus.NotFound"/>.</summary>
    public static ShmStatus Recover(string name)
    {
        ArgumentNullException.ThrowIfNull(name);
        return RemoveOrRecover(name, recover: true);
    }

    /// <summary>
    /// Marks or unlinks only the generation named by <paramref name="expected"/>.
    /// A different generation returns <see cref="ShmStatus.Mismatch"/> and is
    /// left untouched; a missing name is <see cref="ShmStatus.NotFound"/>.
    /// </summary>
    public static ShmStatus RemoveIfGeneration(string name, ShmGeneration expected)
    {
        ArgumentNullException.ThrowIfNull(name);
        Span<byte> encoded = stackalloc byte[MaxNameBytes + 2];
        if (!TryEncodeName(name, encoded, out _))
        {
            return ShmStatus.InvalidName;
        }

        ShmNative.EnsureDispositionCompatible();
        ShmNonce nonce = new()
        {
            Lo = (ulong)expected.Value,
            Hi = (ulong)(expected.Value >> 64),
        };
        int status;
        unsafe
        {
            fixed (byte* pointer = encoded)
            {
                status = NativeMethods.ShmRemoveIfGeneration(pointer, nonce, out _);
            }
        }
        return (ShmStatus)status;
    }

    /// <summary>
    /// Copies one payload into a free slot. Empty is valid. Returns
    /// <see cref="ShmSendStatus.NoBuffer"/> when full,
    /// <see cref="ShmSendStatus.TooLarge"/> when oversized, or
    /// <see cref="ShmSendStatus.Removed"/> after retirement.
    /// </summary>
    public ShmSendResult TrySend(ReadOnlySpan<byte> payload)
    {
        AcquireLease();
        try
        {
            int status;
            unsafe
            {
                fixed (byte* pointer = payload)
                {
                    status = NativeMethods.ShmSend(_handle.Raw, (nint)pointer, (ulong)payload.Length);
                }
            }
            ShmCleanupOutcome cleanup =
                status is ((int)ShmStatus.Exhausted) or ((int)ShmStatus.Corrupt)
                    ? ShmCleanupOutcome.Unknown
                    : ShmCleanupOutcome.NotAttempted;
            return SendResult(status, ShmSendDisposition.Failed, cleanup);
        }
        finally
        {
            _handle.ReleaseRef();
            GC.KeepAlive(_handle);
        }
    }

    /// <summary>
    /// Reserves a slot, invokes <paramref name="writer"/> on the actual slot
    /// memory, then publishes or cancels according to the returned decision.
    /// </summary>
    /// <remarks>
    /// The span is valid only during the callback; do not retain it.
    /// <see cref="ShmWriteDecision.Cancel"/> is the default. A null writer
    /// throws <see cref="ArgumentNullException"/> before native access; a
    /// negative length throws <see cref="ArgumentOutOfRangeException"/> and
    /// cleanup cancels; an oversized length cancels and returns
    /// <c>Failed</c>/<c>TooLarge</c>.
    /// </remarks>
    public ShmSendResult TrySendWith<TState>(TState state, ShmSpanWriter<TState> writer)
    {
        ArgumentNullException.ThrowIfNull(writer);
        AcquireLease();
        try
        {
            int reserveStatus = NativeMethods.ShmTryReserve(
                _handle.Raw, out nint buffer, out ulong capacity, out ShmTicket ticket);
            if (reserveStatus != (int)ShmStatus.Ok)
            {
                return SendResult(reserveStatus, ShmSendDisposition.Failed, ShmCleanupOutcome.NotAttempted);
            }

            if (buffer == 0 || capacity > int.MaxValue)
            {
                if (NativeMethods.ShmCancel(_handle.Raw, ref ticket) != (int)ShmStatus.Ok)
                {
                    _ = Interlocked.Increment(ref _recycleFailures);
                }
                throw new InvalidOperationException("native reservation returned an invalid buffer");
            }

            ShmWriteDecision decision;
            try
            {
                unsafe
                {
                    decision = writer(state, new Span<byte>((void*)buffer, (int)capacity));
                }
            }
            catch
            {
                if (NativeMethods.ShmCancel(_handle.Raw, ref ticket) != (int)ShmStatus.Ok)
                {
                    _ = Interlocked.Increment(ref _recycleFailures);
                }
                throw;
            }

            if (!decision.ShouldPublish)
            {
                int cancelStatus = NativeMethods.ShmCancel(_handle.Raw, ref ticket);
                if (cancelStatus != (int)ShmStatus.Ok)
                {
                    _ = Interlocked.Increment(ref _recycleFailures);
                }
                return cancelStatus is ((int)ShmStatus.Invalid) or
                    ((int)ShmStatus.Forked)
                    ? throw new InvalidOperationException(
                        $"unexpected native cancel status {(ShmStatus)cancelStatus}")
                    : CanceledResult(cancelStatus);
            }

            if (decision.Length > (int)capacity)
            {
                int cancelStatus = NativeMethods.ShmCancel(_handle.Raw, ref ticket);
                if (cancelStatus != (int)ShmStatus.Ok)
                {
                    _ = Interlocked.Increment(ref _recycleFailures);
                }
                return cancelStatus is ((int)ShmStatus.Invalid) or
                    ((int)ShmStatus.Forked)
                    ? throw new InvalidOperationException(
                        $"unexpected native cancel status {(ShmStatus)cancelStatus}")
                    : new ShmSendResult(
                    ShmSendDisposition.Failed,
                    ShmSendStatus.TooLarge,
                    CleanupOutcome(cancelStatus),
                    (ShmStatus)cancelStatus);
            }

            int publishStatus = NativeMethods.ShmPublish(_handle.Raw, ref ticket, (ulong)decision.Length);
            return publishStatus == (int)ShmStatus.Ok
                ? new ShmSendResult(
                    ShmSendDisposition.Published,
                    ShmSendStatus.Ok,
                    ShmCleanupOutcome.NotAttempted,
                    ShmStatus.Ok)
                : publishStatus is ((int)ShmStatus.Invalid) or
                ((int)ShmStatus.Forked)
                ? throw new InvalidOperationException(
                    $"native publish returned {(ShmStatus)publishStatus}")
                : new ShmSendResult(
                ShmSendDisposition.Failed,
                MapSendStatus(publishStatus),
                ShmCleanupOutcome.Unknown,
                ShmStatus.Ok);
        }
        finally
        {
            _handle.ReleaseRef();
            GC.KeepAlive(_handle);
        }
    }

    /// <summary>
    /// Invokes <paramref name="reader"/> on the published bytes in place and
    /// releases the slot after the callback returns or throws.
    /// </summary>
    /// <remarks>
    /// The span is valid only during the callback; do not retain it. A null
    /// reader throws <see cref="ArgumentNullException"/> before native access.
    /// A reader exception releases the slot and rethrows. Check
    /// <see cref="ShmReceiveResult.Cleanup"/> for a release failure; delivery
    /// status is still <c>Ok</c>, so never process the message twice.
    /// </remarks>
    public ShmReceiveResult TryReceive<TState>(TState state, ShmMessageReader<TState> reader)
    {
        ArgumentNullException.ThrowIfNull(reader);
        AcquireLease();
        try
        {
            int receiveStatus = NativeMethods.ShmTryRecv(_handle.Raw, out ShmMessage message);
            if (receiveStatus != (int)ShmStatus.Ok)
            {
                return ReceiveResult(receiveStatus);
            }

            if (!MessageValid(message))
            {
                int cleanupStatus = NativeMethods.ShmRelease(_handle.Raw, ref message);
                if (cleanupStatus != (int)ShmStatus.Ok)
                {
                    _ = Interlocked.Increment(ref _recycleFailures);
                }
                return new ShmReceiveResult(
                    ShmReceiveStatus.Corrupt,
                    CleanupOutcome(cleanupStatus),
                    (ShmStatus)cleanupStatus);
            }

            try
            {
                unsafe
                {
                    reader(state, new ReadOnlySpan<byte>((void*)message.Data, (int)message.Len));
                }
            }
            catch
            {
                int cleanupStatus = NativeMethods.ShmRelease(_handle.Raw, ref message);
                if (cleanupStatus != (int)ShmStatus.Ok)
                {
                    _ = Interlocked.Increment(ref _recycleFailures);
                }
                throw;
            }

            int releaseStatus = NativeMethods.ShmRelease(_handle.Raw, ref message);
            if (releaseStatus != (int)ShmStatus.Ok)
            {
                _ = Interlocked.Increment(ref _recycleFailures);
            }
            return new ShmReceiveResult(
                ShmReceiveStatus.Ok,
                CleanupOutcome(releaseStatus),
                (ShmStatus)releaseStatus);
        }
        finally
        {
            _handle.ReleaseRef();
            GC.KeepAlive(_handle);
        }
    }

    /// <summary>
    /// Internal disposition path. One handle lease is held from the native
    /// receive through the callback and the single native release or requeue,
    /// so a callback that disposes the channel cannot close the mapping before
    /// the disposition finishes.
    /// </summary>
    internal ShmDispositionResult TryReceiveDisposition<TState>(
        TState state,
        ShmDispositionReader<TState> reader)
    {
        ArgumentNullException.ThrowIfNull(reader);
        ShmNative.EnsureDispositionCompatible();
        AcquireLease();
        try
        {
            int receiveStatus = NativeMethods.ShmTryRecv(_handle.Raw, out ShmMessage message);
            if (receiveStatus != (int)ShmStatus.Ok)
            {
                ShmReceiveResult receive = ReceiveResult(receiveStatus);
                return new ShmDispositionResult(
                    receive.Status,
                    ShmDisposition.Ack,
                    receive.Cleanup,
                    receive.CleanupStatus);
            }

            if (!MessageValid(message))
            {
                int cleanupStatus = NativeMethods.ShmRelease(_handle.Raw, ref message);
                if (cleanupStatus != (int)ShmStatus.Ok)
                {
                    _ = Interlocked.Increment(ref _recycleFailures);
                }
                return new ShmDispositionResult(
                    ShmReceiveStatus.Corrupt,
                    ShmDisposition.Ack,
                    CleanupOutcome(cleanupStatus),
                    (ShmStatus)cleanupStatus);
            }

            ShmDisposition disposition;
            try
            {
                unsafe
                {
                    disposition = reader(
                        state,
                        new ShmBorrow(new ReadOnlySpan<byte>((void*)message.Data, (int)message.Len)));
                }
            }
            catch
            {
                int cleanupStatus = NativeMethods.ShmRelease(_handle.Raw, ref message);
                if (cleanupStatus != (int)ShmStatus.Ok)
                {
                    _ = Interlocked.Increment(ref _recycleFailures);
                }
                throw;
            }

            // The callback has returned. The lease acquired before the pop is
            // still held, so the disposition must use it directly and must not
            // reacquire admission after a callback-triggered Dispose.
            int status;
            switch (disposition)
            {
                case ShmDisposition.Ack:
                case ShmDisposition.AckAndStop:
                    status = NativeMethods.ShmRelease(_handle.Raw, ref message);
                    break;

                case ShmDisposition.Requeue:
                    status = NativeMethods.ShmRequeue(_handle.Raw, ref message);
                    break;

                default:
                    status = NativeMethods.ShmRelease(_handle.Raw, ref message);
                    if (status != (int)ShmStatus.Ok)
                    {
                        _ = Interlocked.Increment(ref _recycleFailures);
                    }
                    throw new InvalidOperationException(
                        $"the disposition action returned an invalid value: {(int)disposition}");
            }

            if (status != (int)ShmStatus.Ok)
            {
                _ = Interlocked.Increment(ref _recycleFailures);
            }
            return new ShmDispositionResult(
                ShmReceiveStatus.Ok,
                disposition,
                CleanupOutcome(status),
                (ShmStatus)status);
        }
        finally
        {
            _handle.ReleaseRef();
            GC.KeepAlive(_handle);
        }
    }

    /// <summary>
    /// Copies the next message into <paramref name="destination"/> and releases
    /// it. <paramref name="destination"/> must hold at least <see cref="SlotSize"/>
    /// bytes so a valid message is never dropped.
    /// </summary>
    public ShmReceiveResult TryReceive(Span<byte> destination, out int length)
    {
        if (destination.Length < SlotSize)
        {
            throw new ArgumentException(
                "destination must have at least SlotSize bytes",
                nameof(destination));
        }

        length = 0;
        AcquireLease();
        try
        {
            int receiveStatus = NativeMethods.ShmTryRecv(_handle.Raw, out ShmMessage message);
            if (receiveStatus != (int)ShmStatus.Ok)
            {
                return ReceiveResult(receiveStatus);
            }

            if (!MessageValid(message))
            {
                int cleanupStatus = NativeMethods.ShmRelease(_handle.Raw, ref message);
                if (cleanupStatus != (int)ShmStatus.Ok)
                {
                    _ = Interlocked.Increment(ref _recycleFailures);
                }
                return new ShmReceiveResult(
                    ShmReceiveStatus.Corrupt,
                    CleanupOutcome(cleanupStatus),
                    (ShmStatus)cleanupStatus);
            }

            unsafe
            {
                new ReadOnlySpan<byte>((void*)message.Data, (int)message.Len).CopyTo(destination);
            }
            length = (int)message.Len;
            int releaseStatus = NativeMethods.ShmRelease(_handle.Raw, ref message);
            if (releaseStatus != (int)ShmStatus.Ok)
            {
                _ = Interlocked.Increment(ref _recycleFailures);
            }
            return new ShmReceiveResult(
                ShmReceiveStatus.Ok,
                CleanupOutcome(releaseStatus),
                (ShmStatus)releaseStatus);
        }
        finally
        {
            _handle.ReleaseRef();
            GC.KeepAlive(_handle);
        }
    }

    /// <summary>Creates a reusable explicit reservation session.</summary>
    public ReservationSession CreateReservationSession()
    {
        return new(this);
    }

    /// <summary>Creates a reusable explicit receive session.</summary>
    public ReceiveSession CreateReceiveSession()
    {
        return new(this);
    }

    /// <summary>
    /// Starts a lazy, destructive fluent consumer recipe. Payload access is
    /// callback-scoped; rejected messages are released and are not visible to
    /// another consumer.
    /// </summary>
    public ShmConsume Consume()
    {
        return new(this);
    }

    /// <summary>Logically closes this holder; native close is deferred until in-flight leases exit.</summary>
    public void Dispose()
    {
        _ = Interlocked.Exchange(ref _disposed, 1);
        _handle.Dispose();
        GC.KeepAlive(_handle);
    }

    private static ShmStatus RemoveOrRecover(string name, bool recover)
    {
        Span<byte> encoded = stackalloc byte[MaxNameBytes + 2];
        if (!TryEncodeName(name, encoded, out _))
        {
            return ShmStatus.InvalidName;
        }

        ShmNative.EnsureCompatible();
        int status;
        unsafe
        {
            fixed (byte* pointer = encoded)
            {
                status = recover
                    ? NativeMethods.ShmRecover(pointer, out _)
                    : NativeMethods.ShmRemove(pointer, out _);
            }
        }
        return (ShmStatus)status;
    }

    internal static bool TryEncodeName(string name, Span<byte> destination, out int length)
    {
        length = 0;
        if (name.Length == 0 || name == "." || name == ".." ||
            name.Contains('/', StringComparison.Ordinal) ||
            name.Contains('\0', StringComparison.Ordinal))
        {
            return false;
        }

        try
        {
            int bytes = StrictUtf8.GetBytes(name, destination);
            if (bytes is < 1 or > MaxNameBytes)
            {
                return false;
            }
            destination[bytes] = 0;
            length = bytes;
            return true;
        }
        catch (EncoderFallbackException)
        {
            return false;
        }
        catch (ArgumentException)
        {
            return false;
        }
    }

    private static ShmStatus ValidateOptions(in ShmOptions options)
    {
        return options.Capacity < 2 || options.Capacity > (1 << 24) ||
            (options.Capacity & (options.Capacity - 1)) != 0 ||
            options.SlotSize < 1 || options.SlotSize > (1 << 30)
            ? ShmStatus.InvalidConfig
            : ShmStatus.Ok;
    }

    private bool MessageValid(in ShmMessage message)
    {
        return message.Data != 0 &&
               message.Len <= (ulong)SlotSize &&
               message.Len <= int.MaxValue;
    }

    private static ShmSendResult SendResult(
        int nativeStatus,
        ShmSendDisposition disposition,
        ShmCleanupOutcome cleanup)
    {
        if (nativeStatus is ((int)ShmStatus.Invalid) or
            ((int)ShmStatus.Forked))
        {
            throw new InvalidOperationException(
                $"unexpected native send status {(ShmStatus)nativeStatus}");
        }

        ShmSendStatus status = nativeStatus == (int)ShmStatus.Ok
            ? ShmSendStatus.Ok
            : MapSendStatus(nativeStatus);
        return new ShmSendResult(
            nativeStatus == (int)ShmStatus.Ok ? ShmSendDisposition.Published : disposition,
            status,
            cleanup,
            ShmStatus.Ok);
    }

    private static ShmSendResult CanceledResult(int nativeStatus)
    {
        return new ShmSendResult(
            ShmSendDisposition.Canceled,
            ShmSendStatus.Ok,
            CleanupOutcome(nativeStatus),
            (ShmStatus)nativeStatus);
    }

    private static ShmReceiveResult ReceiveResult(int nativeStatus)
    {
        if (nativeStatus == (int)ShmStatus.Invalid)
        {
            throw new InvalidOperationException("unexpected native receive status Invalid");
        }
        ShmReceiveStatus status = nativeStatus == (int)ShmStatus.Ok
            ? ShmReceiveStatus.Ok
            : MapReceiveStatus(nativeStatus);
        return new ShmReceiveResult(status, ShmCleanupOutcome.NotAttempted, ShmStatus.Ok);
    }

    internal static ShmCleanupOutcome CleanupOutcome(int status)
    {
        return status == (int)ShmStatus.Ok
            ? ShmCleanupOutcome.Succeeded
            : ShmCleanupOutcome.Failed;
    }

    internal static ShmSendStatus MapSendStatus(int status)
    {
        return status switch
        {
            (int)ShmStatus.NoBuffer => ShmSendStatus.NoBuffer,
            (int)ShmStatus.TooLarge => ShmSendStatus.TooLarge,
            (int)ShmStatus.Exhausted => ShmSendStatus.Exhausted,
            (int)ShmStatus.Removed => ShmSendStatus.Removed,
            (int)ShmStatus.Corrupt => ShmSendStatus.Corrupt,
            (int)ShmStatus.Forked => ShmSendStatus.Forked,
            _ => throw new InvalidOperationException($"unexpected native send status {(ShmStatus)status}"),
        };
    }

    internal static ShmReceiveStatus MapReceiveStatus(int status)
    {
        return status switch
        {
            (int)ShmStatus.Empty => ShmReceiveStatus.Empty,
            (int)ShmStatus.Exhausted => ShmReceiveStatus.Exhausted,
            (int)ShmStatus.Removed => ShmReceiveStatus.Removed,
            (int)ShmStatus.Corrupt => ShmReceiveStatus.Corrupt,
            (int)ShmStatus.Forked => ShmReceiveStatus.Forked,
            _ => throw new InvalidOperationException($"unexpected native receive status {(ShmStatus)status}"),
        };
    }
}

/// <summary>Internal receive outcome carrying the chosen native disposition.</summary>
internal readonly record struct ShmDispositionResult(
    ShmReceiveStatus Status,
    ShmDisposition Disposition,
    ShmCleanupOutcome Cleanup,
    ShmStatus CleanupStatus);

/// <summary>Writes a reservation and chooses whether to publish or cancel it.</summary>
public delegate ShmWriteDecision ShmSpanWriter<TState>(
    TState state,
    scoped Span<byte> destination);

/// <summary>Reads a published message in place.</summary>
public delegate void ShmMessageReader<TState>(
    TState state,
    scoped ReadOnlySpan<byte> payload);

/// <summary>A writer's publish/cancel decision.</summary>
public readonly struct ShmWriteDecision : IEquatable<ShmWriteDecision>
{
    private ShmWriteDecision(bool shouldPublish, int length)
    {
        ShouldPublish = shouldPublish;
        Length = length;
    }

    /// <summary>True to publish <see cref="Length"/> bytes; false to cancel.</summary>
    public bool ShouldPublish { get; }

    /// <summary>Number of bytes to publish.</summary>
    public int Length { get; }

    /// <summary>Cancel the reservation. This is also the default value.</summary>
    public static ShmWriteDecision Cancel => default;

    /// <summary>Publish exactly <paramref name="length"/> bytes (zero is valid).</summary>
    public static ShmWriteDecision Publish(int length)
    {
        ArgumentOutOfRangeException.ThrowIfNegative(length);
        return new ShmWriteDecision(true, length);
    }

    /// <summary>Compares the publish flag and the published length.</summary>
    public bool Equals(ShmWriteDecision other)
    {
        return ShouldPublish == other.ShouldPublish && Length == other.Length;
    }

    /// <inheritdoc/>
    public override bool Equals(object? obj)
    {
        return obj is ShmWriteDecision other && Equals(other);
    }

    /// <inheritdoc/>
    public override int GetHashCode()
    {
        return HashCode.Combine(ShouldPublish, Length);
    }

    /// <summary>Equality operator; see <see cref="Equals(ShmWriteDecision)"/>.</summary>
    public static bool operator ==(ShmWriteDecision left, ShmWriteDecision right)
    {
        return left.Equals(right);
    }

    /// <summary>Inequality operator; see <see cref="Equals(ShmWriteDecision)"/>.</summary>
    public static bool operator !=(ShmWriteDecision left, ShmWriteDecision right)
    {
        return !left.Equals(right);
    }
}
