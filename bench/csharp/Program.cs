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
        double gate = Measure(gate: true, threads, warmupSeconds);
        double addref = Measure(gate: false, threads, warmupSeconds);
        results.Add(("gate", threads, Measure(gate: true, threads, seconds)));
        results.Add(("addref", threads, Measure(gate: false, threads, seconds)));
    }
}

Console.WriteLine("code,threads,median_ops_per_second,min,max,samples");
foreach (IGrouping<(string Mode, int Threads), (string Mode, int Threads, double Ops)> group in
         results.GroupBy(static item => (item.Mode, item.Threads)))
{
    double[] values = group.Select(static item => item.Ops).OrderBy(static value => value).ToArray();
    double median = values[values.Length / 2];
    Console.WriteLine(
        $"{group.Key.Mode},{group.Key.Threads},{median:F0},{values[0]:F0},{values[^1]:F0},{values.Length}");
}

static double Measure(bool gate, int threads, int seconds)
{
    nint pointer = NativeMethods.Create(capacity);
    if (pointer == 0)
    {
        throw new InvalidOperationException("native queue creation failed");
    }
    using var handle = new QueueHandle(pointer);
    using var start = new Barrier(threads + 1);
    long operations = 0;
    Task[] workers = Enumerable.Range(0, threads).Select(_ => Task.Run(() =>
    {
        long local = 0;
        start.SignalAndWait();
        var watch = Stopwatch.StartNew();
        while (watch.Elapsed < TimeSpan.FromSeconds(seconds))
        {
            if (gate)
            {
                int stripe = handle.Gate.Enter();
                try
                {
                    _ = NativeMethods.Push(handle.Raw, 1);
                    _ = NativeMethods.Pop(handle.Raw, out ulong _);
                }
                finally
                {
                    handle.Gate.Exit(stripe);
                }
            }
            else
            {
                bool added = false;
                handle.DangerousAddRef(ref added);
                try
                {
                    _ = NativeMethods.Push(handle.Raw, 1);
                    _ = NativeMethods.Pop(handle.Raw, out ulong _);
                }
                finally
                {
                    if (added)
                    {
                        handle.DangerousRelease();
                    }
                }
            }
            local++;
        }
        Interlocked.Add(ref operations, local);
    })).ToArray();
    start.SignalAndWait();
    Task.WaitAll(workers);
    return operations / (double)seconds;
}
