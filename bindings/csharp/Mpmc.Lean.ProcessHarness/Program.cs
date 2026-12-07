// Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
// SPDX-License-Identifier: CPAL-1.0

using System.Runtime.InteropServices;
using Mpmc.Lean;

if (args.Length < 3)
{
    Console.Error.WriteLine(
        "usage: producer <name> <count> <id> | consumer <name> <count> | " +
        "crash-create <name> <point> | reserve-hold <name> <milliseconds>");
    return 2;
}

string role = args[0];
string name = args[1];
int count = int.Parse(args[2], System.Globalization.CultureInfo.InvariantCulture);
ShmOptions options = new(1024, 16, ShmPeers.SameUid);

if (role == "crash-create")
{
    NativeHooks.SetCrashPoint(count);
    using ShmChannel crashed = ShmChannel.Connect(name, options);
    Console.Error.WriteLine("crash hook did not fire");
    return 1;
}

using ShmChannel channel = ShmChannel.Connect(name, options);

if (role == "reserve-hold")
{
    using ReservationSession reservation = channel.CreateReservationSession();
    ShmSendStatus status = reservation.TryReserve();
    if (status != ShmSendStatus.Ok)
    {
        Console.Error.WriteLine($"reserve failed: {status}");
        return 1;
    }
    const string Reserved = "RESERVED";
    Console.Out.WriteLine(Reserved);
    Thread.Sleep(count);
    return 0;
}

if (role == "producer")
{
    int id = int.Parse(args[3], System.Globalization.CultureInfo.InvariantCulture);
    for (int sequence = 0; sequence < count; sequence++)
    {
        ShmSendResult result;
        do
        {
            int current = sequence;
            result = channel.TrySendWith(
                id,
                (producer, slot) =>
                {
                    _ = BitConverter.TryWriteBytes(slot, producer);
                    _ = BitConverter.TryWriteBytes(slot[4..], current);
                    return ShmWriteDecision.Publish(8);
                });
            if (result.Status == ShmSendStatus.NoBuffer)
            {
                Thread.SpinWait(8);
            }
        } while (result.Status == ShmSendStatus.NoBuffer);

        if (result.Disposition != ShmSendDisposition.Published)
        {
            Console.Error.WriteLine($"producer {id} failed: {result}");
            return 1;
        }
    }
    return 0;
}

if (role == "consumer")
{
    int received = 0;
    while (received < count)
    {
        int got = 0;
        ShmReceiveResult result = channel.TryReceive(
            0,
            (_, payload) =>
            {
                int producer = BitConverter.ToInt32(payload);
                int sequence = BitConverter.ToInt32(payload[4..]);
                Console.WriteLine($"{producer},{sequence}");
                got = 1;
            });
        if (result.Status == ShmReceiveStatus.Ok)
        {
            received += got;
            continue;
        }
        if (result.Status == ShmReceiveStatus.Empty)
        {
            Thread.SpinWait(8);
            continue;
        }
        Console.Error.WriteLine($"consumer stopped: {result}");
        return 1;
    }
    return 0;
}

Console.Error.WriteLine($"unknown role: {role}");
return 2;

internal static class NativeHooks
{
    [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
    private delegate void SetPoint(int point);

    private static readonly SetPoint? CrashPoint = Load();

    internal static void SetCrashPoint(int point)
    {
        (CrashPoint ?? throw new InvalidOperationException(
            "MPMC_LIBRARY_PATH must name the test native library"))(point);
    }

    private static SetPoint? Load()
    {
        string? path = Environment.GetEnvironmentVariable("MPMC_LIBRARY_PATH");
        if (string.IsNullOrEmpty(path) || !File.Exists(path))
        {
            return null;
        }
        nint library = NativeLibrary.Load(path);
        nint export = NativeLibrary.GetExport(library, "mpmc_shm_test_set_crash_point");
        return Marshal.GetDelegateForFunctionPointer<SetPoint>(export);
    }
}
