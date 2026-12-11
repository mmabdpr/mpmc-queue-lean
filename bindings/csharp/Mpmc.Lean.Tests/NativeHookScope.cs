// Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
// SPDX-License-Identifier: CPAL-1.0

using Mpmc.Lean.Interop;

namespace Mpmc.Lean.Tests;

/// <summary>Clears every deterministic native-boundary fake after a test.</summary>
internal sealed class NativeHookScope : IDisposable
{
    internal NativeHookScope()
    {
        Reset();
    }

    public void Dispose()
    {
        Reset();
    }

    private static void Reset()
    {
        NativeMethods.TestHooks.Create = null;
        NativeMethods.TestHooks.ShmConnect = null;
        NativeMethods.TestHooks.ShmSend = null;
        NativeMethods.TestHooks.ShmTryReserve = null;
        NativeMethods.TestHooks.ShmPublish = null;
        NativeMethods.TestHooks.ShmCancel = null;
        NativeMethods.TestHooks.ShmTryRecv = null;
        NativeMethods.TestHooks.ShmRelease = null;
        NativeMethods.TestHooks.ShmRequeue = null;
        NativeMethods.TestHooks.ShmCapacity = null;
        NativeMethods.TestHooks.ShmSlotSize = null;
        NativeMethods.TestHooks.ShmKernelAbi = null;
        NativeMethods.TestHooks.ShmAtomicAbi = null;
        NativeMethods.TestHooks.ShmAtomicBackendClass = null;
        NativeMethods.TestHooks.ShmStrError = null;
    }
}
