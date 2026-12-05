// Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
// SPDX-License-Identifier: CPAL-1.0
//
// Scenario: a bounded scheduler inbox backed by a single in-process MPMC queue.
//
// The example creates a 1024-slot queue, enqueues job ids 0..1023, proves that
// one more push is rejected while the queue is full, drains every job and
// verifies strict FIFO order, then proves that popping an empty queue fails
// without blocking and clears the out value.
//
// Usage: bazel test //examples/csharp:01_job_queue

using System;
using System.Diagnostics.CodeAnalysis;
using Mpmc.Lean;

namespace Examples.JobQueue;

internal static class Program
{
    private const int Capacity = 1024;

    [SuppressMessage("Design", "CA1031:Do not catch general exception types",
        Justification = "Standalone example entry point converts any failure into its documented nonzero exit code.")]
    private static int Main()
    {
        try
        {
            using MpmcQueue queue = new(Capacity);

            for (int jobId = 0; jobId < Capacity; jobId++)
            {
                if (!queue.TryPush((ulong)jobId))
                {
                    Console.Error.WriteLine(
                        $"job queue rejected job {jobId} before reaching capacity {Capacity}");
                    return 1;
                }
            }

            // The queue is now full: the next push must fail rather than block
            // or grow the queue.
            if (queue.TryPush(9_999))
            {
                Console.Error.WriteLine(
                    "job queue accepted a push beyond its advertised capacity");
                return 1;
            }

            for (int expected = 0; expected < Capacity; expected++)
            {
                if (!queue.TryPop(out ulong jobId))
                {
                    Console.Error.WriteLine(
                        $"job queue became empty after only {expected} of {Capacity} jobs");
                    return 1;
                }

                if (jobId != (ulong)expected)
                {
                    Console.Error.WriteLine(
                        $"FIFO violation: expected job {expected}, received job {jobId}");
                    return 1;
                }
            }

            // The queue is now empty: popping must report failure and clear
            // the out value.
            if (queue.TryPop(out ulong emptyValue))
            {
                Console.Error.WriteLine($"job queue returned {emptyValue} while empty");
                return 1;
            }

            if (emptyValue != 0)
            {
                Console.Error.WriteLine(
                    $"an empty pop must clear the out value, got {emptyValue}");
                return 1;
            }

            Console.WriteLine(
                $"01_job_queue: pushed and popped {Capacity} jobs in FIFO order; " +
                "the full push and the empty pop were rejected as expected");
            return 0;
        }
        catch (Exception error)
        {
            Console.Error.WriteLine($"01_job_queue failed: {error.Message}");
            return 1;
        }
    }
}
