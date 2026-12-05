// Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
// SPDX-License-Identifier: CPAL-1.0

using System.Diagnostics;
using Mpmc.Lean;

const int capacity = 4096;
const int seconds = 3;
const int warmupSeconds = 1;
int[] threadCounts = [1, 4];
List<(string Mode, int Threads, double Ops)> results = [];
foreach (int threads in threadCounts)
{
    _ = Measure(threads, warmupSeconds, out _);
    for (int repetition = 0; repetition < 3; repetition++)
    {
        results.Add(("lease", threads, Measure(threads, seconds, out _)));
    }
}

Console.Out.WriteLine("mode,threads,median_pairs_per_second,min,max,samples");
foreach (IGrouping<(string Mode, int Threads), (string Mode, int Threads, double Ops)> group in
         results.GroupBy(static item => (item.Mode, item.Threads)))
{
    double[] values = [.. group.Select(static item => item.Ops).OrderBy(static value => value)];
    double median = values[values.Length / 2];
    Console.WriteLine(
        $"{group.Key.Mode},{group.Key.Threads},{median:F0},{values[0]:F0},{values[^1]:F0},{values.Length}");
}

static double Measure(int threads, int seconds, out long failedOperations)
{
    using MpmcQueue queue = new(capacity);
    using Barrier start = new(threads + 1);
    long operations = 0;
    long failures = 0;
    Task[] workers = new Task[threads];
    for (int workerIndex = 0; workerIndex < threads; workerIndex++)
    {
        workers[workerIndex] = Task.Run(() =>
        {
            long local = 0;
            long localFailures = 0;
            start.SignalAndWait();
            Stopwatch watch = Stopwatch.StartNew();
            while (watch.Elapsed < TimeSpan.FromSeconds(seconds))
            {
                // One push/pop pair per iteration, each through the public
                // SafeHandle lease used by the binding.
                if (!queue.TryPush(1))
                {
                    localFailures++;
                    Thread.SpinWait(8);
                    continue;
                }
                while (!queue.TryPop(out ulong _))
                {
                    Thread.SpinWait(8);
                }
                local++;
            }
            _ = Interlocked.Add(ref operations, local);
            _ = Interlocked.Add(ref failures, localFailures);
        });
    }
    start.SignalAndWait();
    Task.WaitAll(workers);
    failedOperations = failures;
    return failures != 0
        ? throw new InvalidOperationException($"benchmark observed {failures} failed native operations")
        : operations / (double)seconds;
}
