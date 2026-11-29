// Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
// SPDX-License-Identifier: CPAL-1.0

using System.Diagnostics;
using Mpmc.Lean.Interop;

const int capacity = 4096;
const int seconds = 3;
const int warmupSeconds = 1;
int[] threadCounts = [1, 4];
var results = new List<(string Mode, int Threads, double Ops)>();
foreach (int threads in threadCounts)
{
    for (int repetition = 0; repetition < 3; repetition++)
    {
        // Counterbalance mode order across repetitions.
        bool gateFirst = (repetition & 1) == 0;
        _ = Measure(gate: true, threads, warmupSeconds, out _);
        _ = Measure(gate: false, threads, warmupSeconds, out _);
        double gate;
        double addref;
        if (gateFirst)
        {
            gate = Measure(gate: true, threads, seconds, out _);
            addref = Measure(gate: false, threads, seconds, out _);
        }
        else
        {
            addref = Measure(gate: false, threads, seconds, out _);
            gate = Measure(gate: true, threads, seconds, out _);
        }
        results.Add(("gate", threads, gate));
        results.Add(("addref", threads, addref));
    }
}

Console.WriteLine("mode,threads,median_pairs_per_second,min,max,samples");
foreach (IGrouping<(string Mode, int Threads), (string Mode, int Threads, double Ops)> group in
         results.GroupBy(static item => (item.Mode, item.Threads)))
{
    double[] values = group.Select(static item => item.Ops).OrderBy(static value => value).ToArray();
    double median = values[values.Length / 2];
    Console.WriteLine(
        $"{group.Key.Mode},{group.Key.Threads},{median:F0},{values[0]:F0},{values[^1]:F0},{values.Length}");
}

static double Measure(bool gate, int threads, int seconds, out long failedOperations)
{
    nint pointer = NativeMethods.Create(capacity);
    if (pointer == 0)
    {
        throw new InvalidOperationException("native queue creation failed");
    }
    using var handle = new QueueHandle(pointer);
    using var start = new Barrier(threads + 1);
    long operations = 0;
    long failures = 0;
    Task[] workers = Enumerable.Range(0, threads).Select(_ => Task.Run(() =>
    {
        long local = 0;
        long localFailures = 0;
        start.SignalAndWait();
        var watch = Stopwatch.StartNew();
        while (watch.Elapsed < TimeSpan.FromSeconds(seconds))
        {
            // One lifetime reference per native call, matching the public API.
            if (gate)
            {
                if (!ProtectedPush(handle))
                {
                    localFailures++;
                }
                if (!ProtectedPop(handle))
                {
                    localFailures++;
                }
            }
            else
            {
                if (!AddRefPush(handle))
                {
                    localFailures++;
                }
                if (!AddRefPop(handle))
                {
                    localFailures++;
                }
            }
            local += 2;
        }
        Interlocked.Add(ref operations, local);
        Interlocked.Add(ref failures, localFailures);
    })).ToArray();
    start.SignalAndWait();
    Task.WaitAll(workers);
    failedOperations = failures;
    if (failures != 0)
    {
        throw new InvalidOperationException($"benchmark observed {failures} failed native operations");
    }
    return operations / (double)seconds;
}

static bool ProtectedPush(QueueHandle handle)
{
    int stripe = handle.Gate.Enter();
    try
    {
        return NativeMethods.Push(handle.Raw, 1) != 0;
    }
    finally
    {
        handle.Gate.Exit(stripe);
    }
}

static bool ProtectedPop(QueueHandle handle)
{
    int stripe = handle.Gate.Enter();
    try
    {
        return NativeMethods.Pop(handle.Raw, out ulong _) != 0;
    }
    finally
    {
        handle.Gate.Exit(stripe);
    }
}

static bool AddRefPush(QueueHandle handle)
{
    bool added = false;
    handle.DangerousAddRef(ref added);
    try
    {
        return NativeMethods.Push(handle.Raw, 1) != 0;
    }
    finally
    {
        if (added)
        {
            handle.DangerousRelease();
        }
    }
}

static bool AddRefPop(QueueHandle handle)
{
    bool added = false;
    handle.DangerousAddRef(ref added);
    try
    {
        return NativeMethods.Pop(handle.Raw, out ulong _) != 0;
    }
    finally
    {
        if (added)
        {
            handle.DangerousRelease();
        }
    }
}
