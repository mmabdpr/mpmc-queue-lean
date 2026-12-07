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

/// <summary>A safe, bounded multi-producer/multi-consumer queue of <see cref="ulong"/> values.</summary>
/// <remarks>
/// The type is thread-safe. <see cref="Dispose"/> is idempotent and may run
/// concurrently with producers and consumers; native destruction is deferred
/// until the last in-flight lease exits. Operations after disposal throw
/// <see cref="ObjectDisposedException"/>.
/// </remarks>
[SuppressMessage(
    "Naming",
    "CA1711:Identifiers should not have incorrect suffix",
    Justification = "The type is a bounded MPMC queue, so the suffix is accurate; renaming it would break the shipped public API.")]
public sealed class MpmcQueue : IDisposable
{
    /// <summary>Smallest supported capacity.</summary>
    public const int MinCapacity = 2;

    /// <summary>Largest supported capacity (2^24 slots).</summary>
    public const int MaxCapacity = 1 << 24;

    private readonly QueueHandle _handle;
    private int _disposed;

    /// <summary>Creates a queue with a power-of-two capacity in [2, 2^24].</summary>
    /// <exception cref="ArgumentOutOfRangeException">The capacity is invalid.</exception>
    /// <exception cref="InvalidOperationException">
    /// The native constructor failed because of allocation or unavailable
    /// 16-byte atomics (including an unsupported LSE CPU in an LSE build).
    /// </exception>
    public MpmcQueue(int capacity)
    {
        if (capacity < MinCapacity || capacity > MaxCapacity ||
            (capacity & (capacity - 1)) != 0)
        {
            throw new ArgumentOutOfRangeException(
                nameof(capacity),
                capacity,
                "capacity must be a power of two in [2, 2^24]");
        }

        NativeLibraryLoader.ValidateExports(NativeMethods.QueueExports);
        nint pointer = NativeMethods.Create((ulong)capacity);
        if (pointer == 0)
        {
            throw new InvalidOperationException(
                "native queue creation failed: allocation failed or the CPU/compiler " +
                "does not provide lock-free 16-byte atomics");
        }

        _handle = new QueueHandle(pointer);
        Capacity = capacity;
    }

    /// <summary>The fixed number of slots.</summary>
    public int Capacity { get; }

    /// <summary>Attempts to append a value without blocking.</summary>
    /// <returns>
    /// <c>false</c> when the queue is full or its publication horizon is
    /// exhausted. The native ABI does not distinguish those cases.
    /// </returns>
    /// <exception cref="ObjectDisposedException">The queue has been disposed.</exception>
    public bool TryPush(ulong value)
    {
        AcquireLease();
        try
        {
            return NativeMethods.Push(_handle.Raw, value) != 0;
        }
        finally
        {
            _handle.ReleaseRef();
            GC.KeepAlive(_handle);
        }
    }

    /// <summary>Attempts to remove the oldest value without blocking.</summary>
    /// <returns>
    /// <c>false</c> when the queue is empty or its consumption horizon is
    /// exhausted. <paramref name="value"/> is then zero.
    /// </returns>
    /// <exception cref="ObjectDisposedException">The queue has been disposed.</exception>
    public bool TryPop(out ulong value)
    {
        value = 0;
        AcquireLease();
        try
        {
            return NativeMethods.Pop(_handle.Raw, out value) != 0;
        }
        finally
        {
            _handle.ReleaseRef();
            GC.KeepAlive(_handle);
        }
    }

    /// <summary>Logically closes the queue and defers native destruction until in-flight leases exit.</summary>
    public void Dispose()
    {
        _ = Interlocked.Exchange(ref _disposed, 1);
        _handle.Dispose();
        GC.KeepAlive(_handle);
    }

    private void AcquireLease()
    {
        ThrowIfDisposed();
        _handle.AddRef();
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
        // The public contract requires ObjectName to be the short type name.
        // ObjectDisposedException.ThrowIf only reports the full type name, so
        // an unconditional helper preserves the contract without CA1513.
        throw new ObjectDisposedException(nameof(MpmcQueue));
    }
}
