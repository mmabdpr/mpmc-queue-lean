// Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
// SPDX-License-Identifier: CPAL-1.0
//
// Scenario: a two-process ping-pong over a pair of named shared-memory channels.
//
// The parent creates a uniquely named request/response channel pair (PID +
// GUID), re-executes this same assembly as a child with --role child, and then
// exchanges 32 ping/pong messages with deadlines. The child connects to the
// same pair, validates each request in order, and answers on the response
// channel. The parent waits for the child, removes both channels in a finally
// block, and reports a short success line.
//
// Usage: bazel test //examples/csharp:03_ping_pong
//        dotnet exec 03_ping_pong.dll              (parent)
//        dotnet exec 03_ping_pong.dll --role child --requests NAME-1 --responses NAME-2 --rounds N

using System;
using System.Diagnostics;
using System.Diagnostics.CodeAnalysis;
using System.Globalization;
using System.IO;
using System.Reflection;
using System.Text;
using System.Threading;
using System.Threading.Tasks;
using Mpmc.Lean;

namespace Examples.PingPong;

internal static class Program
{
    private const int Rounds = 32;
    private const int TimeoutSeconds = 20;

    [SuppressMessage("Design", "CA1031:Do not catch general exception types",
        Justification = "Standalone example entry point converts any failure into its documented nonzero exit code.")]
    private static async Task<int> Main(string[] args)
    {
        try
        {
            if (args.Length == 0)
            {
                return await RunParent().ConfigureAwait(false);
            }

            if (args is
                [
                    "--role", "child",
                    "--requests", var requestsName,
                    "--responses", var responsesName,
                    "--rounds", var roundsText
                ] &&
                int.TryParse(
                    roundsText,
                    NumberStyles.None,
                    CultureInfo.InvariantCulture,
                    out int rounds) &&
                rounds > 0)
            {
                return RunChild(requestsName, responsesName, rounds);
            }

            WriteError(
                "usage: 03_ping_pong [--role child --requests <name> " +
                "--responses <name> --rounds <count>]");
            return 2;
        }
        catch (Exception error)
        {
            WriteError($"03_ping_pong failed: {error.Message}");
            return 1;
        }
    }

    private static void WriteError(string message)
    {
        Console.Error.WriteLine(message);
    }

    private static async Task<int> RunParent()
    {
        string name = NewChannelName();
        string requestsName = RequestName(name);
        string responsesName = ResponseName(name);
        try
        {
            using ShmChannel requests = ShmChannel.Connect(requestsName, Options());
            using ShmChannel responses = ShmChannel.Connect(responsesName, Options());
            using Process child = StartChild(requestsName, responsesName, Rounds);
            Task<string> childOutput = child.StandardOutput.ReadToEndAsync();
            Task<string> childErrors = child.StandardError.ReadToEndAsync();

            try
            {
                for (int round = 0; round < Rounds; round++)
                {
                    Send(requests, $"ping:{round}");
                    string reply = Receive(responses, TimeSpan.FromSeconds(TimeoutSeconds));
                    if (reply != $"pong:{round}")
                    {
                        throw new InvalidDataException(
                            $"round {round}: expected 'pong:{round}', received '{reply}'");
                    }
                }

                try
                {
                    await child.WaitForExitAsync()
                        .WaitAsync(TimeSpan.FromSeconds(TimeoutSeconds)).ConfigureAwait(false);
                }
                catch (TimeoutException)
                {
                    throw new TimeoutException(
                        $"child did not exit within {TimeoutSeconds}s after the last pong");
                }

                string output = await childOutput.ConfigureAwait(false);
                string errors = await childErrors.ConfigureAwait(false);
                if (child.ExitCode != 0)
                {
                    throw new InvalidOperationException(
                        $"child exited with code {child.ExitCode}: {errors.Trim()}");
                }

                if (!string.IsNullOrWhiteSpace(errors))
                {
                    throw new InvalidOperationException(
                        $"child wrote to stderr: {errors.Trim()}");
                }

                if (output.Length > 0)
                {
                    Console.Write(output);
                }
            }
            finally
            {
                Kill(child);
            }

            Console.WriteLine(
                $"03_ping_pong: parent and child (pid {child.Id}) exchanged " +
                $"{Rounds} ping/pong rounds over '{name}'");
            return 0;
        }
        finally
        {
            Remove(requestsName);
            Remove(responsesName);
        }
    }

    private static int RunChild(string requestsName, string responsesName, int rounds)
    {
        using ShmChannel requests = ShmChannel.Connect(requestsName, Options());
        using ShmChannel responses = ShmChannel.Connect(responsesName, Options());
        for (int round = 0; round < rounds; round++)
        {
            string ping = Receive(requests, TimeSpan.FromSeconds(TimeoutSeconds));
            if (ping != $"ping:{round}")
            {
                throw new InvalidDataException(
                    $"round {round}: expected 'ping:{round}', received '{ping}'");
            }

            Send(responses, $"pong:{round}");
        }

        Console.WriteLine(
            $"03_ping_pong child: answered {rounds} pings on '{requestsName}'");
        return 0;
    }

    private static Process StartChild(string requestsName, string responsesName, int rounds)
    {
        string host = Environment.ProcessPath
            ?? throw new InvalidOperationException(
                "Environment.ProcessPath is unavailable; run this example under the dotnet host");
        string assembly = Assembly.GetEntryAssembly()?.Location
            ?? throw new InvalidOperationException(
                "cannot locate this example's assembly (Assembly.Location is empty)");

        ProcessStartInfo start = new(host)
        {
            UseShellExecute = false,
            RedirectStandardOutput = true,
            RedirectStandardError = true,
            CreateNoWindow = true,
        };

        start.ArgumentList.Add("exec");

        string? runfiles = Environment.GetEnvironmentVariable("RUNFILES_DIR");
        if (!string.IsNullOrEmpty(runfiles))
        {
            // Match the Bazel launcher: deps.json names assemblies by runfiles
            // path, so the child host must probe the same tree.
            start.ArgumentList.Add("--additionalprobingpath");
            start.ArgumentList.Add(runfiles);
            start.Environment["RUNFILES_DIR"] = runfiles;
        }

        string? manifest = Environment.GetEnvironmentVariable("RUNFILES_MANIFEST_FILE");
        if (!string.IsNullOrEmpty(manifest))
        {
            start.Environment["RUNFILES_MANIFEST_FILE"] = manifest;
        }

        start.ArgumentList.Add(assembly);
        start.ArgumentList.Add("--role");
        start.ArgumentList.Add("child");
        start.ArgumentList.Add("--requests");
        start.ArgumentList.Add(requestsName);
        start.ArgumentList.Add("--responses");
        start.ArgumentList.Add(responsesName);
        start.ArgumentList.Add("--rounds");
        start.ArgumentList.Add(rounds.ToString(CultureInfo.InvariantCulture));

        string? libraryPath = Environment.GetEnvironmentVariable("MPMC_LIBRARY_PATH");
        if (!string.IsNullOrEmpty(libraryPath))
        {
            // Resolve the relative Bazel runfiles path once so the child loads
            // the exact same native library as the parent.
            start.Environment["MPMC_LIBRARY_PATH"] = Path.GetFullPath(libraryPath);
        }

        return Process.Start(start)
            ?? throw new InvalidOperationException($"could not start child process '{host}'");
    }

    private static void Send(ShmChannel channel, string message)
    {
        byte[] payload = Encoding.UTF8.GetBytes(message);
        ShmSendResult result = channel.TrySend(payload);
        if (!result.IsPublished)
        {
            throw new InvalidOperationException(
                $"send of '{message}' failed: disposition={result.Disposition}, " +
                $"status={result.Status}");
        }
    }

    private static string Receive(ShmChannel channel, TimeSpan timeout)
    {
        byte[] buffer = new byte[channel.SlotSize];
        Stopwatch clock = Stopwatch.StartNew();
        while (clock.Elapsed < timeout)
        {
            ShmReceiveResult result = channel.TryReceive(buffer, out int length);
            switch (result.Status)
            {
                case ShmReceiveStatus.Ok:
                    return Encoding.UTF8.GetString(buffer, 0, length);
                case ShmReceiveStatus.Empty:
                    Thread.Sleep(1);
                    continue;
                case ShmReceiveStatus.None:
                    break;
                case ShmReceiveStatus.Exhausted:
                    break;
                case ShmReceiveStatus.Removed:
                    break;
                case ShmReceiveStatus.Corrupt:
                    break;
                case ShmReceiveStatus.Forked:
                    break;
                default:
                    throw new InvalidOperationException(
                        $"receive failed: {result.Status}");
            }
        }

        throw new TimeoutException(
            $"no message arrived within {timeout.TotalSeconds:F0}s");
    }

    private static void Kill(Process process)
    {
        try
        {
            if (!process.HasExited)
            {
                process.Kill(entireProcessTree: true);
                _ = process.WaitForExit(5_000);
            }
        }
        catch (InvalidOperationException)
        {
            // The child exited between the check and the kill.
        }
    }

    private static string NewChannelName()
    {
        return $"mpmc-cs-pingpong-{Environment.ProcessId}-{Guid.NewGuid():N}";
    }

    private static string RequestName(string baseName)
    {
        return $"{baseName}-req";
    }

    private static string ResponseName(string baseName)
    {
        return $"{baseName}-rep";
    }

    private static void Remove(string name)
    {
        ShmStatus removed = ShmChannel.Remove(name);
        if (removed is not (ShmStatus.Ok or ShmStatus.NotFound))
        {
            Console.Error.WriteLine(
                $"warning: could not remove channel '{name}': {removed}");
        }
    }

    private static ShmOptions Options()
    {
        return new(Capacity: 8, SlotSize: 128, Peers: ShmPeers.SameUid);
    }
}
