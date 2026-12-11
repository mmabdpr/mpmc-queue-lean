// Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
// SPDX-License-Identifier: CPAL-1.0

using System.Diagnostics.CodeAnalysis;
using System.Diagnostics;
using System.Globalization;
using NUnit.Framework;

namespace Mpmc.Lean.Tests;

/// <summary>Verifies cross-process delivery, crash recovery, and reservation lifetime.</summary>
/// <remarks>
/// These tests orchestrate child processes. The Act phase starts the children,
/// drives the channel, and collects their output; the Assert phase then checks
/// every collected result. The receive and send loops are the documented
/// concurrency exception to a single statement: generation and process setup are
/// separated from the exercised loop, and outcomes are asserted only after it.
/// </remarks>
[SuppressMessage("Design", "CA1515:Consider making public types internal",
    Justification = "NUnit discovers public test fixtures; the test assembly is not a shipped API.")]
public sealed class ProcessTests
{
    /// <summary>Verifies managed consumer receives from parent exactly once.</summary>
    [Test]
    public async Task ManagedConsumerReceivesFromParentExactlyOnce()
    {
        // Arrange
        string name = TestEnvironment.NewChannelName("cs-parent");
        const int count = 500;
        try
        {
            using ShmChannel channel = ShmChannel.Connect(name, Options());
            using Process consumer = StartHarness(
                "consumer", name, count.ToString(CultureInfo.InvariantCulture));
            Task<string> stdout = consumer.StandardOutput.ReadToEndAsync();
            Task<string> stderr = consumer.StandardError.ReadToEndAsync();

            // Act
            List<ShmSendResult> sends = [];
            for (int i = 0; i < count; i++)
            {
                byte[] payload = new byte[8];
                _ = BitConverter.TryWriteBytes(payload, 0);
                _ = BitConverter.TryWriteBytes(payload.AsSpan(4), i);
                sends.Add(channel.TrySend(payload));
            }

            int exitCode;
            string output;
            string errors;
            try
            {
                try
                {
                    await consumer.WaitForExitAsync().WaitAsync(TimeSpan.FromSeconds(20)).ConfigureAwait(false);
                }
                catch
                {
                    KillIfRunning(consumer);
                    await Console.Error.WriteLineAsync(
                        "child stderr: " + await stderr.ConfigureAwait(false)).ConfigureAwait(false);
                    throw;
                }
            }
            finally
            {
                KillIfRunning(consumer);
            }
            exitCode = consumer.ExitCode;
            output = await stdout.ConfigureAwait(false);
            errors = await stderr.ConfigureAwait(false);
            string[][] lines =
            [
                .. output.Split('\n', StringSplitOptions.RemoveEmptyEntries)
                    .Select(line => line.Split(',')),
            ];

            // Assert
            foreach (ShmSendResult sent in sends)
            {
                Assert.That(sent.IsPublished, Is.True, sent.ToString());
            }
            Assert.That(exitCode, Is.EqualTo(0), errors);
            Assert.True(string.IsNullOrWhiteSpace(errors), errors);

            int[] seen = new int[count];
            foreach (string[] parts in lines)
            {
                Assert.AreEqual(2, parts.Length);
                int id = int.Parse(parts[0], CultureInfo.InvariantCulture);
                int sequence = int.Parse(parts[1], CultureInfo.InvariantCulture);
                Assert.AreEqual(0, id);
                Assert.That(sequence, Is.InRange(0, count - 1));
                seen[sequence]++;
            }
            foreach (int n in seen) { Assert.That(n, Is.EqualTo(1)); }
        }
        finally
        {
            _ = ShmChannel.Remove(name);
        }
    }

    /// <summary>Verifies multiple managed producers deliver each message exactly once.</summary>
    [Test]
    public async Task MultipleManagedProducersAreExactlyOnce()
    {
        // Arrange
        string name = TestEnvironment.NewChannelName("cs-multi");
        const int producers = 2;
        const int perProducer = 500;
        try
        {
            using ShmChannel channel = ShmChannel.Connect(name, Options());
            using Process first = StartHarness(
                "producer", name, perProducer.ToString(CultureInfo.InvariantCulture), "0");
            using Process second = StartHarness(
                "producer", name, perProducer.ToString(CultureInfo.InvariantCulture), "1");
            int total = producers * perProducer;
            int[] seen = new int[total];
            int received = 0;
            List<ShmReceiveStatus> nonEmptyStatuses = [];
            int firstExitCode;
            int secondExitCode;
            try
            {
                // Act
                DateTime deadline = DateTime.UtcNow.AddSeconds(20);
                while (received < total)
                {
                    if (DateTime.UtcNow >= deadline)
                    {
                        throw new TimeoutException($"received {received}/{total} producer messages");
                    }
                    ShmReceiveResult result = channel.TryReceive(
                        0,
                        (_, payload) =>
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
                    nonEmptyStatuses.Add(result.Status);
                }

                await first.WaitForExitAsync().WaitAsync(TimeSpan.FromSeconds(20)).ConfigureAwait(false);
                await second.WaitForExitAsync().WaitAsync(TimeSpan.FromSeconds(20)).ConfigureAwait(false);
                firstExitCode = first.ExitCode;
                secondExitCode = second.ExitCode;
            }
            finally
            {
                KillIfRunning(first);
                KillIfRunning(second);
            }

            // Assert
            foreach (ShmReceiveStatus status in nonEmptyStatuses)
            {
                Assert.AreEqual(ShmReceiveStatus.Ok, status);
            }
            Assert.AreEqual(0, firstExitCode);
            Assert.AreEqual(0, secondExitCode);
            foreach (int n in seen) { Assert.That(n, Is.EqualTo(1)); }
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
                _ = process.WaitForExit(5000);
            }
        }
        catch (InvalidOperationException)
        {
            // Already exited.
        }
    }


    /// <summary>Verifies multiple consumers receive each message exactly once.</summary>
    [Test]
    public async Task MultipleConsumersReceiveEachMessageExactlyOnce()
    {
        // Arrange
        string name = TestEnvironment.NewChannelName("cs-consumers");
        const int consumers = 2;
        const int perConsumer = 400;
        const int total = consumers * perConsumer;
        try
        {
            using ShmChannel channel = ShmChannel.Connect(name, Options());
            using Process first = StartHarness(
                "consumer", name, perConsumer.ToString(CultureInfo.InvariantCulture));
            using Process second = StartHarness(
                "consumer", name, perConsumer.ToString(CultureInfo.InvariantCulture));
            Task<string> firstOut = first.StandardOutput.ReadToEndAsync();
            Task<string> secondOut = second.StandardOutput.ReadToEndAsync();

            // Act
            try
            {
                for (int sequence = 0; sequence < total; sequence++)
                {
                    byte[] payload = new byte[8];
                    _ = BitConverter.TryWriteBytes(payload, 0);
                    _ = BitConverter.TryWriteBytes(payload.AsSpan(4), sequence);
                    ShmSendResult sent = channel.TrySend(payload);
                    if (!sent.IsPublished)
                    {
                        throw new InvalidOperationException($"send failed: {sent}");
                    }
                }

                await Task.WhenAll(first.WaitForExitAsync(), second.WaitForExitAsync())
                    .WaitAsync(TimeSpan.FromSeconds(20)).ConfigureAwait(false);
            }
            finally
            {
                KillIfRunning(first);
                KillIfRunning(second);
            }

            string[] outputs =
            [
                await firstOut.ConfigureAwait(false),
                await secondOut.ConfigureAwait(false),
            ];
            string[][] lines =
            [
                .. outputs.SelectMany(
                    output => output.Split('\n', StringSplitOptions.RemoveEmptyEntries))
                    .Select(line => line.Split(',')),
            ];

            // Assert
            int[] seen = new int[total];
            foreach (string[] parts in lines)
            {
                Assert.AreEqual(2, parts.Length);
                Assert.AreEqual(0, int.Parse(parts[0], CultureInfo.InvariantCulture));
                int sequence = int.Parse(parts[1], CultureInfo.InvariantCulture);
                Assert.That(sequence, Is.InRange(0, total - 1));
                seen[sequence]++;
            }
            foreach (int count in seen) { Assert.That(count, Is.EqualTo(1)); }
        }
        finally
        {
            _ = ShmChannel.Remove(name);
        }
    }

    /// <summary>Verifies crash before prefix is recoverable.</summary>
    [Test]
    public async Task CrashBeforePrefixIsRecoverable()
    {
        // Arrange
        string name = TestEnvironment.NewChannelName("cs-recover");
        try
        {
            // 2 = MPMC_SHM_TEST_CRASH_AFTER_SHM_OPEN; 100 is the harness base.
            using Process child = StartHarness("crash-create", name, "2");

            // Act
            await child.WaitForExitAsync().WaitAsync(TimeSpan.FromSeconds(20)).ConfigureAwait(false);
            int exitCode = child.ExitCode;
            ShmStatus recovery = ShmChannel.Recover(name);
            using ShmChannel channel = ShmChannel.Connect(name, Options());
            bool published = channel.TrySend([1]).IsPublished;

            // Assert
            Assert.AreEqual(102, exitCode);
            Assert.AreEqual(ShmStatus.Ok, recovery);
            Assert.True(published);
        }
        finally
        {
            _ = ShmChannel.Remove(name);
        }
    }

    /// <summary>Verifies crash after prefix is not automatically recovered.</summary>
    [Test]
    public async Task CrashAfterPrefixIsNotAutomaticallyRecovered()
    {
        // Arrange
        string name = TestEnvironment.NewChannelName("cs-corrupt");
        try
        {
            // 5 = MPMC_SHM_TEST_CRASH_AFTER_PREFIX_COMMIT.
            using Process child = StartHarness("crash-create", name, "5");

            // Act
            await child.WaitForExitAsync().WaitAsync(TimeSpan.FromSeconds(20)).ConfigureAwait(false);
            int exitCode = child.ExitCode;
            ShmStatus recovery = ShmChannel.Recover(name);
            ShmStatus removal = ShmChannel.Remove(name);

            // Assert
            Assert.AreEqual(105, exitCode);
            Assert.AreEqual(ShmStatus.Corrupt, recovery);
            Assert.AreEqual(ShmStatus.Ok, removal);
        }
        finally
        {
            _ = ShmChannel.Remove(name);
        }
    }

    /// <summary>Verifies reservation dies with its process and is not reused.</summary>
    [Test]
    public async Task ReservationDiesWithItsProcessAndIsNotReused()
    {
        // Arrange
        string name = TestEnvironment.NewChannelName("cs-death");
        try
        {
            using ShmChannel channel = ShmChannel.Connect(name, Options());
            using Process child = StartHarness("reserve-hold", name, "30000");
            Task<string> line = child.StandardOutput.ReadLineAsync()!;

            // Act
            string? ready = await line.WaitAsync(TimeSpan.FromSeconds(20)).ConfigureAwait(false);
            int sent = 0;
            while (channel.TrySend([1]).IsPublished)
            {
                sent++;
            }

            KillIfRunning(child);
            await child.WaitForExitAsync().WaitAsync(TimeSpan.FromSeconds(20)).ConfigureAwait(false);
            bool publishedAfterDeath = channel.TrySend([2]).IsPublished;

            // Assert
            Assert.AreEqual("RESERVED", ready);
            Assert.That(sent, Is.InRange(0, channel.Capacity));
            Assert.AreEqual(channel.Capacity - 1, sent);
            Assert.False(publishedAfterDeath);
        }
        finally
        {
            _ = ShmChannel.Remove(name);
        }
    }

    private static ShmOptions Options()
    {
        return new(1024, 16, ShmPeers.SameUid);
    }

    private static Process StartHarness(params string[] arguments)
    {
        string? launcher = Environment.GetEnvironmentVariable("MPMC_HARNESS_EXE");
        if (!string.IsNullOrEmpty(launcher) &&
            !launcher.EndsWith(".sh", StringComparison.Ordinal) &&
            File.Exists(launcher + ".sh"))
        {
            launcher += ".sh";
        }
        ProcessStartInfo start;
        if (!string.IsNullOrEmpty(launcher))
        {
            start = new ProcessStartInfo(launcher)
            {
                UseShellExecute = false,
                RedirectStandardOutput = true,
                RedirectStandardError = true,
                CreateNoWindow = true,
            };
            string? runfiles = Environment.GetEnvironmentVariable("RUNFILES_DIR");
            if (string.IsNullOrEmpty(runfiles) &&
                Path.GetFileName(Environment.CurrentDirectory) == "_main")
            {
                runfiles = Directory.GetParent(Environment.CurrentDirectory)?.FullName;
            }
            if (!string.IsNullOrEmpty(runfiles))
            {
                start.Environment["RUNFILES_DIR"] = runfiles;
            }
            string? manifest = Environment.GetEnvironmentVariable("RUNFILES_MANIFEST_FILE");
            if (!string.IsNullOrEmpty(manifest))
            {
                start.Environment["RUNFILES_MANIFEST_FILE"] = manifest;
            }
        }
        else
        {
            string? harnessDll = Environment.GetEnvironmentVariable("MPMC_HARNESS_DLL");
            string host = Environment.ProcessPath ??
                Environment.GetEnvironmentVariable("DOTNET_HOST_PATH") ??
                "dotnet";
            start = new ProcessStartInfo(host)
            {
                UseShellExecute = false,
                RedirectStandardOutput = true,
                RedirectStandardError = true,
                CreateNoWindow = true,
            };
            start.ArgumentList.Add("exec");
            start.ArgumentList.Add(
                string.IsNullOrEmpty(harnessDll) ? TestEnvironment.HarnessDll() : harnessDll);
        }
        string childRoot = Path.Combine(
            Environment.GetEnvironmentVariable("TEST_TMPDIR") ?? Path.GetTempPath(),
            "child");
        string childHome = Path.Combine(childRoot, "home");
        string childTmp = Path.Combine(childRoot, "tmp");
        _ = Directory.CreateDirectory(childHome);
        _ = Directory.CreateDirectory(childTmp);
        start.Environment["HOME"] = childHome;
        start.Environment["DOTNET_CLI_HOME"] = childHome;
        start.Environment["TMPDIR"] = childTmp;
        start.Environment["DOTNET_BUNDLE_EXTRACT_BASE_DIR"] = Path.Combine(childRoot, "bundle");
        foreach (string argument in arguments)
        {
            start.ArgumentList.Add(argument);
        }
        return Process.Start(start) ??
               throw new InvalidOperationException("could not start process harness");
    }
}
