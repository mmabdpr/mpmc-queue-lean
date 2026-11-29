// Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
// SPDX-License-Identifier: CPAL-1.0
// The contents of this file are subject to the Common Public Attribution
// License Version 1.0 (the "License"); you may not use this file except in
// compliance with the License. You may obtain a copy of the License at
// https://opensource.org/license/cpal-1-0.
// The Original Code is mpmc-lean. The Initial Developer is Mohammad Mahdi
// Abdollahpour. See LICENSE and NOTICE.

namespace Mpmc.Lean.Interop;

/// <summary>
/// Cheap per-thread admission accounting with a single deferred close.  A
/// caller receives a stripe index from <see cref="Enter"/> and must pass the
/// same index to <see cref="Exit"/>.
/// </summary>
internal sealed class AdmissionGate
{
    private const int Stride = 16; // 128 bytes on a 64-bit runtime
    private readonly long[] _inflight;
    private readonly int _mask;
    private readonly Action _close;
    private readonly object _closeLock = new();
    private int _closing;
    private int _closed;

    // Test-only deterministic interleaving seam. Null in production.
    internal static Action? TestAfterIncrement;

    internal AdmissionGate(Action close)
    {
        _close = close;
        int count = 1;
        int target = Math.Min(64, Environment.ProcessorCount);
        while (count < target)
        {
            count <<= 1;
        }
        _mask = count - 1;
        _inflight = new long[count * Stride];
    }

    internal int Enter()
    {
        int stripe = Stripe() & _mask;
        Interlocked.Increment(ref _inflight[stripe * Stride]);
        TestAfterIncrement?.Invoke();
        if (Volatile.Read(ref _closing) != 0)
        {
            Exit(stripe);
            throw new ObjectDisposedException("mpmc handle");
        }
        return stripe;
    }

    internal void Exit(int stripe)
    {
        Interlocked.Decrement(ref _inflight[stripe * Stride]);
        if (Volatile.Read(ref _closing) != 0)
        {
            CloseIfDrained();
        }
    }

    internal long Inflight
    {
        get
        {
            long total = 0;
            for (int i = 0; i < _inflight.Length; i += Stride)
            {
                total += Interlocked.Read(ref _inflight[i]);
            }
            return total;
        }
    }

    internal void Close()
    {
        Interlocked.Exchange(ref _closing, 1);
        CloseIfDrained();
    }

    private void CloseIfDrained()
    {
        Action? close = null;
        lock (_closeLock)
        {
            if (_closed != 0)
            {
                return;
            }

            for (int i = 0; i < _inflight.Length; i += Stride)
            {
                if (Interlocked.Read(ref _inflight[i]) != 0)
                {
                    return;
                }
            }

            if (Interlocked.CompareExchange(ref _closed, 1, 0) == 0)
            {
                close = _close;
            }
        }

        try
        {
            close?.Invoke();
        }
        catch
        {
            // Close runs at the end of a possibly-throwing finally path; it
            // must not mask the caller's exception. The SafeHandle finalizer
            // remains the backstop for a failed release.
        }
    }

    private static int Stripe()
    {
        int processor = Thread.GetCurrentProcessorId();
        return processor >= 0 ? processor : Environment.CurrentManagedThreadId;
    }
}
