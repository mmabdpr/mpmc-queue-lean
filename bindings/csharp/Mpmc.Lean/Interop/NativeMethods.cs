// Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
// SPDX-License-Identifier: CPAL-1.0
// The contents of this file are subject to the Common Public Attribution
// License Version 1.0 (the "License"); you may not use this file except in
// compliance with the License. You may obtain a copy of the License at
// https://opensource.org/license/cpal-1-0.
// The Original Code is mpmc-lean. The Initial Developer is Mohammad Mahdi
// Abdollahpour. See LICENSE and NOTICE.

using System.Runtime.InteropServices;

namespace Mpmc.Lean.Interop;

[StructLayout(LayoutKind.Sequential)]
internal struct ShmConfig
{
    public uint Size;
    public uint Peers;
    public ulong Slots;
    public ulong SlotSize;
}

[StructLayout(LayoutKind.Sequential)]
internal struct ShmTicket
{
    public nint Owner;
    public ulong Slot;
}

[StructLayout(LayoutKind.Sequential)]
internal struct ShmMessage
{
    public nint Owner;
    public ulong Slot;
    public ulong Len;
    public nint Data;
}

[StructLayout(LayoutKind.Sequential)]
internal struct ShmNonce
{
    public ulong Lo;
    public ulong Hi;
}

internal static partial class NativeMethods
{
    internal const string LibraryName = "mpmc";

    [LibraryImport(LibraryName, EntryPoint = "mpmc_create")]
    internal static partial nint Create(ulong capacity);

    [LibraryImport(LibraryName, EntryPoint = "mpmc_destroy")]
    internal static partial void Destroy(nint queue);

    [LibraryImport(LibraryName, EntryPoint = "mpmc_push")]
    internal static partial byte Push(nint queue, ulong value);

    [LibraryImport(LibraryName, EntryPoint = "mpmc_pop")]
    internal static partial byte Pop(nint queue, out ulong value);

    [LibraryImport(LibraryName, EntryPoint = "mpmc_shm_connect")]
    internal static unsafe partial nint ShmConnect(byte* name, ref ShmConfig config, out int error);

    [LibraryImport(LibraryName, EntryPoint = "mpmc_shm_close")]
    internal static partial void ShmClose(nint channel);

    [LibraryImport(LibraryName, EntryPoint = "mpmc_shm_remove")]
    internal static unsafe partial int ShmRemove(byte* name, out int error);

    [LibraryImport(LibraryName, EntryPoint = "mpmc_shm_remove_if_generation")]
    internal static unsafe partial int ShmRemoveIfGeneration(
        byte* name,
        ShmNonce expected,
        out int error);

    [LibraryImport(LibraryName, EntryPoint = "mpmc_shm_recover")]
    internal static unsafe partial int ShmRecover(byte* name, out int error);

    [LibraryImport(LibraryName, EntryPoint = "mpmc_shm_send")]
    internal static partial int ShmSend(nint channel, nint data, ulong length);

    [LibraryImport(LibraryName, EntryPoint = "mpmc_shm_try_reserve")]
    internal static partial int ShmTryReserve(nint channel, out nint buffer, out ulong capacity, out ShmTicket ticket);

    [LibraryImport(LibraryName, EntryPoint = "mpmc_shm_publish")]
    internal static partial int ShmPublish(nint channel, ref ShmTicket ticket, ulong length);

    [LibraryImport(LibraryName, EntryPoint = "mpmc_shm_cancel")]
    internal static partial int ShmCancel(nint channel, ref ShmTicket ticket);

    [LibraryImport(LibraryName, EntryPoint = "mpmc_shm_try_recv")]
    internal static partial int ShmTryRecv(nint channel, out ShmMessage message);

    [LibraryImport(LibraryName, EntryPoint = "mpmc_shm_release")]
    internal static partial int ShmRelease(nint channel, ref ShmMessage message);

    [LibraryImport(LibraryName, EntryPoint = "mpmc_shm_requeue")]
    internal static partial int ShmRequeue(nint channel, ref ShmMessage message);

    [LibraryImport(LibraryName, EntryPoint = "mpmc_shm_capacity")]
    internal static partial ulong ShmCapacity(nint channel);

    [LibraryImport(LibraryName, EntryPoint = "mpmc_shm_slot_size")]
    internal static partial ulong ShmSlotSize(nint channel);

    [LibraryImport(LibraryName, EntryPoint = "mpmc_shm_generation")]
    internal static partial ShmNonce ShmGeneration(nint channel);

    [LibraryImport(LibraryName, EntryPoint = "mpmc_shm_kernel_abi")]
    internal static partial uint ShmKernelAbi();

    [LibraryImport(LibraryName, EntryPoint = "mpmc_shm_kernel_abi64")]
    internal static partial ulong ShmKernelAbi64();

    [LibraryImport(LibraryName, EntryPoint = "mpmc_shm_atomic_abi")]
    internal static partial ulong ShmAtomicAbi();

    [LibraryImport(LibraryName, EntryPoint = "mpmc_shm_atomic_backend_class")]
    internal static partial int ShmAtomicBackendClass();

#if MPMC_CSHARP_TESTING
    [LibraryImport(LibraryName, EntryPoint = "mpmc_shm_test_exhaust_data_queue")]
    internal static partial void ShmTestExhaustDataQueue(nint channel);

    [LibraryImport(LibraryName, EntryPoint = "mpmc_shm_test_restore_limits")]
    internal static partial void ShmTestRestoreLimits(nint channel);

    [LibraryImport(LibraryName, EntryPoint = "mpmc_shm_test_release_attempts")]
    internal static partial ulong ShmTestReleaseAttempts();

    [LibraryImport(LibraryName, EntryPoint = "mpmc_shm_test_reset_release_attempts")]
    internal static partial void ShmTestResetReleaseAttempts();
#endif

    [LibraryImport(LibraryName, EntryPoint = "mpmc_shm_strerror")]
    internal static partial nint ShmStrError(int status);

    internal static readonly string[] QueueExports =
    [
        "mpmc_create",
        "mpmc_destroy",
        "mpmc_push",
        "mpmc_pop",
    ];

    internal static readonly string[] ShmExports =
    [
        "mpmc_shm_connect",
        "mpmc_shm_close",
        "mpmc_shm_remove",
        "mpmc_shm_recover",
        "mpmc_shm_send",
        "mpmc_shm_try_reserve",
        "mpmc_shm_publish",
        "mpmc_shm_cancel",
        "mpmc_shm_try_recv",
        "mpmc_shm_release",
        "mpmc_shm_capacity",
        "mpmc_shm_slot_size",
        "mpmc_shm_generation",
        "mpmc_shm_kernel_abi",
        "mpmc_shm_kernel_abi64",
        "mpmc_shm_atomic_abi",
        "mpmc_shm_strerror",
    ];

    /* Added in 0.3.0.  Kept separate so an older native library can still
     * serve the legacy operations; a new operation validates these exports
     * before it can pop a message or mutate the namespace. */
    internal static readonly string[] ShmDispositionExports =
    [
        "mpmc_shm_requeue",
        "mpmc_shm_remove_if_generation",
        "mpmc_shm_atomic_backend_class",
    ];
}
