// Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
// SPDX-License-Identifier: CPAL-1.0
// The contents of this file are subject to the Common Public Attribution
// License Version 1.0 (the "License"); you may not use this file except in
// compliance with the License. You may obtain a copy of the License at
// https://opensource.org/license/cpal-1-0.
// The Original Code is mpmc-lean. The Initial Developer is Mohammad Mahdi
// Abdollahpour. See LICENSE and NOTICE.

using System.Diagnostics.CodeAnalysis;
using Microsoft.Win32.SafeHandles;

namespace Mpmc.Lean.Interop;

internal sealed class QueueHandle : SafeHandleZeroOrMinusOneIsInvalid
{
    internal QueueHandle(nint pointer)
        : base(ownsHandle: true)
    {
        SetHandle(pointer);
    }

    internal nint Raw => handle;

    internal void AddRef()
    {
        // Throws ObjectDisposedException once Dispose has started; on success
        // the CLR defers ReleaseHandle until the matching ReleaseRef.
        bool success = false;
        DangerousAddRef(ref success);
        if (!success)
        {
            ThrowDisposed();
        }
    }

    [DoesNotReturn]
    private static void ThrowDisposed()
    {
        // The internal lease contract keeps the historical 'mpmc handle'
        // payload instead of the handle type name.
        throw new ObjectDisposedException("mpmc handle");
    }

    internal void ReleaseRef()
    {
        DangerousRelease();
    }

    protected override bool ReleaseHandle()
    {
        NativeMethods.Destroy(handle);
        return true;
    }
}

internal sealed class ShmHandle : SafeHandleZeroOrMinusOneIsInvalid
{
    internal ShmHandle(nint pointer)
        : base(ownsHandle: true)
    {
        SetHandle(pointer);
    }

    internal nint Raw => handle;

    internal void AddRef()
    {
        // Throws ObjectDisposedException once Dispose has started; on success
        // the CLR defers ReleaseHandle until the matching ReleaseRef.
        bool success = false;
        DangerousAddRef(ref success);
        if (!success)
        {
            ThrowDisposed();
        }
    }

    [DoesNotReturn]
    private static void ThrowDisposed()
    {
        // The internal lease contract keeps the historical 'mpmc handle'
        // payload instead of the handle type name.
        throw new ObjectDisposedException("mpmc handle");
    }

    internal void ReleaseRef()
    {
        DangerousRelease();
    }

    protected override bool ReleaseHandle()
    {
        NativeMethods.ShmClose(handle);
        return true;
    }
}
