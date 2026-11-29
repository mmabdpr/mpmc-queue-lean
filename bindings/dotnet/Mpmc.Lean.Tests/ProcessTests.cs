// Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
// SPDX-License-Identifier: CPAL-1.0

using System.Diagnostics;
using Xunit;

namespace Mpmc.Lean.Tests;

public sealed class ProcessTests
{
    [Fact]
    public async Task ManagedConsumerReceivesFromParentExactlyOnce()
    {
        string name = TestEnvironment.NewChannelName("cs-parent");
        const int count = 500;
        try
        {
            using var channel = ShmChannel.Connect(name, Options());
            using Process consumer = StartHarness("consumer", name, count.ToString());
            Task<string> stdout = consumer.StandardOutput.ReadToEndAsync();
            Task<string> stderr = consumer.StandardError.ReadToEndAsync();
            try
            {
                for (int i = 0; i < count; i++)
                {
                    byte[] payload = new byte[8];
                    BitConverter.TryWriteBytes(payload, 0);
                    BitConverter.TryWriteBytes(payload.AsSpan(4), i);
                    Assert.True(channel.TrySend(payload).IsPublished);
                }

                await consumer.WaitForExitAsync().WaitAsync(TimeSpan.FromSeconds(20));
            }
            finally
            {
                KillIfRunning(consumer);
            }
            string output = await stdout;
            string errors = await stderr;
            Assert.Equal(0, consumer.ExitCode);
            Assert.True(string.IsNullOrWhiteSpace(errors), errors);

            int[] seen = new int[count];
            foreach (string line in output.Split('\n', StringSplitOptions.RemoveEmptyEntries))
            {
                string[] parts = line.Split(',');
                Assert.Equal(2, parts.Length);
                int id = int.Parse(parts[0], System.Globalization.CultureInfo.InvariantCulture);
                int sequence = int.Parse(parts[1], System.Globalization.CultureInfo.InvariantCulture);
                Assert.Equal(0, id);
                Assert.InRange(sequence, 0, count - 1);
                seen[sequence]++;
            }
            Assert.All(seen, n => Assert.Equal(1, n));
        }
        finally
        {
            _ = ShmChannel.Remove(name);
        }
    }

    [Fact]
    public async Task MultipleManagedProducersAreExactlyOnce()
    {
        string name = TestEnvironment.NewChannelName("cs-multi");
        const int producers = 2;
        const int perProducer = 500;
        try
        {
            using var channel = ShmChannel.Connect(name, Options());
            using Process first = StartHarness("producer", name, perProducer.ToString(), "0");
            using Process second = StartHarness("producer", name, perProducer.ToString(), "1");
            try
            {
                int total = producers * perProducer;
                int[] seen = new int[total];
                int received = 0;
                var deadline = DateTime.UtcNow.AddSeconds(20);
                while (received < total)
                {
                    if (DateTime.UtcNow >= deadline)
                    {
                        throw new TimeoutException($"received {received}/{total} producer messages");
                    }
                    var result = channel.TryReceive(
                        0,
                        (int _, ReadOnlySpan<byte> payload) =>
                        {
                            int producer = BitConverter.ToInt32(payload);
                            int sequence = BitConverter.ToInt32(payload[4..]);
                            int index = (producer * perProducer) + sequence;
                            if ((uint)index >= (uint)seen.Length ||
                                Interlocked.Increment(ref seen[index]) != 1)
                            {
                                throw new InvalidDataException(
                                    $"invalid/duplicate producer={producer} sequence={sequence}");
                            }
                            received++;
                        });
                    if (result.Status == ShmReceiveStatus.Empty)
                    {
                        Thread.SpinWait(8);
                        continue;
                    }
                    Assert.Equal(ShmReceiveStatus.Ok, result.Status);
                }

                await first.WaitForExitAsync().WaitAsync(TimeSpan.FromSeconds(20));
                await second.WaitForExitAsync().WaitAsync(TimeSpan.FromSeconds(20));
                Assert.Equal(0, first.ExitCode);
                Assert.Equal(0, second.ExitCode);
                Assert.All(seen, n => Assert.Equal(1, n));
            }
            finally
            {
                KillIfRunning(first);
                KillIfRunning(second);
            }
        }
        finally
        {
            _ = ShmChannel.Remove(name);
        }
    }

    private static void KillIfRunning(Process process)
    {
        try
        {
            if (!process.HasExited)
            {
                process.Kill(entireProcessTree: true);
                process.WaitForExit(5000);
            }
        }
        catch (InvalidOperationException)
        {
            // Already exited.
        }
    }


    [Fact]
    public async Task MultipleConsumersReceiveEachMessageExactlyOnce()
    {
        string name = TestEnvironment.NewChannelName("cs-consumers");
        const int consumers = 2;
        const int perConsumer = 400;
        const int total = consumers * perConsumer;
        try
        {
            using var channel = ShmChannel.Connect(name, Options());
            using Process first = StartHarness("consumer", name, perConsumer.ToString());
            using Process second = StartHarness("consumer", name, perConsumer.ToString());
            Task<string> firstOut = first.StandardOutput.ReadToEndAsync();
            Task<string> secondOut = second.StandardOutput.ReadToEndAsync();
            try
            {
                for (int sequence = 0; sequence < total; sequence++)
                {
                    byte[] payload = new byte[8];
                    BitConverter.TryWriteBytes(payload, 0);
                    BitConverter.TryWriteBytes(payload.AsSpan(4), sequence);
                    var sent = channel.TrySend(payload);
                    if (!sent.IsPublished)
                    {
                        throw new InvalidOperationException($"send failed: {sent}");
                    }
                }

                await Task.WhenAll(first.WaitForExitAsync(), second.WaitForExitAsync())
                    .WaitAsync(TimeSpan.FromSeconds(20));
            }
            finally
            {
                KillIfRunning(first);
                KillIfRunning(second);
            }

            int[] seen = new int[total];
            foreach (string output in new[] { await firstOut, await secondOut })
            {
                foreach (string line in output.Split('\n', StringSplitOptions.RemoveEmptyEntries))
                {
                    string[] parts = line.Split(',');
                    Assert.Equal(2, parts.Length);
                    Assert.Equal(0, int.Parse(parts[0], System.Globalization.CultureInfo.InvariantCulture));
                    int sequence = int.Parse(parts[1], System.Globalization.CultureInfo.InvariantCulture);
                    Assert.InRange(sequence, 0, total - 1);
                    seen[sequence]++;
                }
            }
            Assert.All(seen, count => Assert.Equal(1, count));
        }
        finally
        {
            _ = ShmChannel.Remove(name);
        }
    }

    [Fact]
    public async Task CrashBeforePrefixIsRecoverable()
    {
        string name = TestEnvironment.NewChannelName("cs-recover");
        try
        {
            // 2 = MPMC_SHM_TEST_CRASH_AFTER_SHM_OPEN; 100 is the harness base.
            using Process child = StartHarness("crash-create", name, "2");
            await child.WaitForExitAsync().WaitAsync(TimeSpan.FromSeconds(20));
            Assert.Equal(102, child.ExitCode);
            Assert.Equal(ShmStatus.Ok, ShmChannel.Recover(name));
            using var channel = ShmChannel.Connect(name, Options());
            Assert.True(channel.TrySend([1]).IsPublished);
        }
        finally
        {
            _ = ShmChannel.Remove(name);
        }
    }

    [Fact]
    public async Task CrashAfterPrefixIsNotAutomaticallyRecovered()
    {
        string name = TestEnvironment.NewChannelName("cs-corrupt");
        try
        {
            // 5 = MPMC_SHM_TEST_CRASH_AFTER_PREFIX_COMMIT.
            using Process child = StartHarness("crash-create", name, "5");
            await child.WaitForExitAsync().WaitAsync(TimeSpan.FromSeconds(20));
            Assert.Equal(105, child.ExitCode);
            Assert.Equal(ShmStatus.Corrupt, ShmChannel.Recover(name));
            Assert.Equal(ShmStatus.Ok, ShmChannel.Remove(name));
        }
        finally
        {
            _ = ShmChannel.Remove(name);
        }
    }

    [Fact]
    public async Task ReservationDiesWithItsProcessAndIsNotReused()
    {
        string name = TestEnvironment.NewChannelName("cs-death");
        try
        {
            using var channel = ShmChannel.Connect(name, Options());
            using Process child = StartHarness("reserve-hold", name, "30000");
            Task<string> line = child.StandardOutput.ReadLineAsync()!;
            string? ready = await line.WaitAsync(TimeSpan.FromSeconds(20));
            Assert.Equal("RESERVED", ready);

            int sent = 0;
            while (channel.TrySend([1]).IsPublished)
            {
                sent++;
                Assert.InRange(sent, 0, channel.Capacity);
            }
            Assert.Equal(channel.Capacity - 1, sent);

            KillIfRunning(child);
            await child.WaitForExitAsync().WaitAsync(TimeSpan.FromSeconds(20));
            Assert.False(channel.TrySend([2]).IsPublished);
        }
        finally
        {
            _ = ShmChannel.Remove(name);
        }
    }

    private static ShmOptions Options() => new(1024, 16, ShmPeers.SameUid);

    private static Process StartHarness(params string[] arguments)
    {
        string dotnet = Environment.GetEnvironmentVariable("DOTNET_HOST_PATH") ?? "dotnet";
        var start = new ProcessStartInfo(dotnet)
        {
            UseShellExecute = false,
            RedirectStandardOutput = true,
            RedirectStandardError = true,
            CreateNoWindow = true,
        };
        start.ArgumentList.Add(TestEnvironment.HarnessDll());
        foreach (string argument in arguments)
        {
            start.ArgumentList.Add(argument);
        }
        return Process.Start(start) ??
               throw new InvalidOperationException("could not start process harness");
    }
}
