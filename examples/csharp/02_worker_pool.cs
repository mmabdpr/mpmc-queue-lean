// Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
// SPDX-License-Identifier: CPAL-1.0
//
// Scenario: a worker pool with two producers and three consumers sharing one
// bounded MPMC queue.
//
// Producers emit disjoint ranges of job ids. Consumers pop without blocking,
// count every id once, and exit when the producers have finished and the queue
// is empty. A completion flag handles normal shutdown; a CancellationToken
// interrupts consumers on the failure path.
//
// Usage: bazel test //examples/csharp:02_worker_pool

using System;
using System.Diagnostics.CodeAnalysis;
using System.IO;
using System.Threading;
using System.Threading.Tasks;
using Mpmc.Lean;

namespace Examples.WorkerPool;

internal static class Program
{
    private const int ProducerCount = 2;
    private const int ConsumerCount = 3;
    private const int JobsPerProducer = 500;
    private const int TotalJobs = ProducerCount * JobsPerProducer;
    private const int QueueCapacity = 256;

    [SuppressMessage("Design", "CA1031:Do not catch general exception types",
        Justification = "Standalone example entry point converts any failure into its documented nonzero exit code.")]
    private static async Task<int> Main()
    {
        try
        {
            using MpmcQueue queue = new(QueueCapacity);
            RunState state = new(TotalJobs);
            using CancellationTokenSource cancellation = new();

            Task[] producers = new Task[ProducerCount];
            for (int producer = 0; producer < ProducerCount; producer++)
            {
                int index = producer;
                producers[index] = Task.Factory.StartNew(
                    () => Produce(queue, index * JobsPerProducer, JobsPerProducer),
                    CancellationToken.None,
                    TaskCreationOptions.LongRunning,
                    TaskScheduler.Default);
            }

            Task[] consumers = new Task[ConsumerCount];
            for (int consumer = 0; consumer < ConsumerCount; consumer++)
            {
                consumers[consumer] = Task.Factory.StartNew(
                    () => Consume(queue, state, cancellation.Token),
                    CancellationToken.None,
                    TaskCreationOptions.LongRunning,
                    TaskScheduler.Default);
            }

            try
            {
                await Task.WhenAll(producers).WaitAsync(TimeSpan.FromSeconds(30)).ConfigureAwait(false);

                // Every push happened before this store, so consumers that see
                // the flag and an empty queue can stop safely.
                Volatile.Write(ref state.Completed, 1);

                await Task.WhenAll(consumers).WaitAsync(TimeSpan.FromSeconds(30)).ConfigureAwait(false);
            }
            catch
            {
                Cancel(cancellation);
                Volatile.Write(ref state.Completed, 1);
                try
                {
                    await Task.WhenAll(consumers).WaitAsync(TimeSpan.FromSeconds(5)).ConfigureAwait(false);
                }
                catch (Exception)
                {
                    // Preserve the original failure below.
                }
                throw;
            }

            if (Volatile.Read(ref state.Received) != TotalJobs)
            {
                throw new InvalidOperationException(
                    $"consumers received {Volatile.Read(ref state.Received)} of {TotalJobs} jobs");
            }

            for (int jobId = 0; jobId < TotalJobs; jobId++)
            {
                if (Volatile.Read(ref state.Seen[jobId]) != 1)
                {
                    throw new InvalidOperationException(
                        $"job {jobId} was delivered {state.Seen[jobId]} times");
                }
            }

            if (queue.TryPop(out ulong leftover))
            {
                throw new InvalidOperationException(
                    $"queue was not drained: job {leftover} remained after shutdown");
            }

            Console.WriteLine(
                $"02_worker_pool: {ProducerCount} producers and {ConsumerCount} consumers " +
                $"delivered {TotalJobs} unique jobs exactly once, then shut down cleanly");
            return 0;
        }
        catch (Exception error)
        {
            WriteError($"02_worker_pool failed: {error.Message}");
            return 1;
        }
    }

    private static void Cancel(CancellationTokenSource cancellation)
    {
        cancellation.Cancel();
    }

    private static void WriteError(string message)
    {
        Console.Error.WriteLine(message);
    }

    private static void Produce(MpmcQueue queue, int firstJobId, int count)
    {
        for (int offset = 0; offset < count; offset++)
        {
            ulong jobId = (ulong)(firstJobId + offset);
            while (!queue.TryPush(jobId))
            {
                Thread.SpinWait(64);
            }
        }
    }

    private static void Consume(MpmcQueue queue, RunState state, CancellationToken token)
    {
        while (true)
        {
            if (queue.TryPop(out ulong jobId))
            {
                Deliver(state, jobId);
                continue;
            }

            if (Volatile.Read(ref state.Completed) != 0)
            {
                // Completion is published after the last push. If the queue
                // still looks empty after that, no producer can add more work.
                // The second pop closes the race with a push that became
                // visible just after the first observation.
                if (!queue.TryPop(out jobId))
                {
                    return;
                }
                Deliver(state, jobId);
                continue;
            }

            token.ThrowIfCancellationRequested();
            Thread.SpinWait(64);
        }
    }

    private static void Deliver(RunState state, ulong jobId)
    {
        if (jobId >= (ulong)state.Seen.Length)
        {
            throw new InvalidDataException($"consumer received out-of-range job {jobId}");
        }

        int index = (int)jobId;
        if (Interlocked.Increment(ref state.Seen[index]) != 1)
        {
            throw new InvalidDataException($"job {jobId} was delivered more than once");
        }
        _ = Interlocked.Increment(ref state.Received);
    }

    private sealed class RunState(int totalJobs)
    {
        public int[] Seen { get; } = new int[totalJobs];

        public int Received;

        public int Completed;
    }
}
