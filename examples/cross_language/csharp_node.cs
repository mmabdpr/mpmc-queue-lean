// Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
// SPDX-License-Identifier: CPAL-1.0
//
// Cross-language demo: the C# participant.
//
// The C++ creator has already created the three named inbox channels.  This
// process attaches to all of them, sends one hello and one echo to each peer's
// inbox, and reads only its own inbox.  It exits nonzero on any protocol,
// timeout, or native failure.
//
// Usage: csharp_node --base NAME

using System;
using System.Diagnostics;
using System.Diagnostics.CodeAnalysis;
using System.IO;
using System.Text;
using System.Threading;

namespace Mpmc.Lean.Examples;

internal static class CrossLanguageCSharpNode
{
    private const int Self = 1;
    private const int Total = 6;
    private const int Capacity = 16;
    private const int SlotSize = 128;

    private static readonly Peer[] Peers =
    [
        new("cpp", 1),
        new("csharp", 2),
        new("rust", 3),
    ];

    [SuppressMessage("Design", "CA1031:Do not catch general exception types",
        Justification = "Standalone example entry point converts any failure into its documented nonzero exit code.")]
    private static int Main(string[] args)
    {
        try
        {
            if (args is ["--base", var baseName] && baseName.Length > 0)
            {
                return Run(baseName);
            }

            Console.Error.WriteLine("usage: csharp_node --base <name>");
            return 2;
        }
        catch (Exception error)
        {
            Console.Error.WriteLine($"cross_language csharp failed: {error.Message}");
            return 1;
        }
    }

    private static int Run(string baseName)
    {
        TimeSpan timeout = TimeSpan.FromSeconds(20);
        Stopwatch clock = Stopwatch.StartNew();
        ShmChannel[] channels = new ShmChannel[Peers.Length];
        try
        {
            for (int index = 0; index < Peers.Length; index++)
            {
                channels[index] = Connect(
                    $"{baseName}-to-{Peers[index].Name}",
                    clock,
                    timeout);
            }

            for (int peer = 0; peer < Peers.Length; peer++)
            {
                if (peer == Self)
                {
                    continue;
                }

                Send(
                    channels[peer],
                    Message(Peers[Self].Name, Peers[peer].Name, "hello", 0, Peers[Self].Id),
                    clock,
                    timeout);
            }

            for (int peer = 0; peer < Peers.Length; peer++)
            {
                if (peer == Self)
                {
                    continue;
                }

                Send(
                    channels[peer],
                    Message(Peers[Self].Name, Peers[peer].Name, "echo", 1, Total),
                    clock,
                    timeout);
            }

            ExpectExchange(channels[Self], clock, timeout);
            int exchanges = (Peers.Length - 1) * 2;
            Console.WriteLine(
                $"cross_language: csharp sent={exchanges} received={exchanges} peers=cpp:2,csharp:0,rust:2");
            return 0;
        }
        finally
        {
            foreach (ShmChannel? channel in channels)
            {
                channel?.Dispose();
            }
        }
    }

    private static ShmChannel Connect(string name, Stopwatch clock, TimeSpan timeout)
    {
        ShmOptions options = new(Capacity: Capacity, SlotSize: SlotSize, Peers: ShmPeers.SameUid);
        while (clock.Elapsed < timeout)
        {
            if (ShmChannel.TryConnect(name, options, out ShmChannel? channel, out ShmStatus status))
            {
                return channel;
            }

            if (status is not (ShmStatus.Busy or ShmStatus.Timeout))
            {
                throw new InvalidOperationException($"connect to '{name}' failed: {status}");
            }

            Thread.Sleep(1);
        }

        throw new TimeoutException($"timed out connecting to '{name}'");
    }

    private static void Send(
        ShmChannel channel,
        string payload,
        Stopwatch clock,
        TimeSpan timeout)
    {
        byte[] bytes = Encoding.UTF8.GetBytes(payload);
        while (clock.Elapsed < timeout)
        {
            ShmSendResult result = channel.TrySend(bytes);
            if (result.IsPublished)
            {
                return;
            }

            if (result.Status == ShmSendStatus.NoBuffer)
            {
                Thread.Sleep(1);
                continue;
            }

            throw new InvalidOperationException(
                $"send failed: disposition={result.Disposition}, status={result.Status}");
        }

        throw new TimeoutException("timed out waiting for send capacity");
    }

    private static string Receive(ShmChannel channel, Stopwatch clock, TimeSpan timeout)
    {
        byte[] buffer = new byte[channel.SlotSize];
        while (clock.Elapsed < timeout)
        {
            ShmReceiveResult result = channel.TryReceive(buffer, out int length);
            if (result.Status == ShmReceiveStatus.Ok)
            {
                return result.Cleanup == ShmCleanupOutcome.Succeeded
                    ? Encoding.UTF8.GetString(buffer, 0, length)
                    : throw new InvalidOperationException(
                        $"release failed: {result.CleanupStatus}");
            }

            if (result.Status == ShmReceiveStatus.Empty)
            {
                Thread.Sleep(1);
                continue;
            }

            throw new InvalidOperationException($"receive failed: {result.Status}");
        }

        throw new TimeoutException("timed out waiting for a message");
    }

    private static void ExpectExchange(
        ShmChannel inbox,
        Stopwatch clock,
        TimeSpan timeout)
    {
        string[] expected = new string[(Peers.Length - 1) * 2];
        bool[] seen = new bool[expected.Length];
        int next = 0;
        for (int peer = 0; peer < Peers.Length; peer++)
        {
            if (peer == Self)
            {
                continue;
            }

            expected[next++] = Message(Peers[peer].Name, Peers[Self].Name, "hello", 0, Peers[peer].Id);
            expected[next++] = Message(Peers[peer].Name, Peers[Self].Name, "echo", 1, Total);
        }

        for (int receivedCount = 0; receivedCount < expected.Length; receivedCount++)
        {
            string received = Receive(inbox, clock, timeout);
            bool matched = false;
            for (int index = 0; index < expected.Length; index++)
            {
                if (!seen[index] && received == expected[index])
                {
                    seen[index] = true;
                    matched = true;
                    break;
                }
            }

            if (!matched)
            {
                throw new InvalidDataException($"unexpected or duplicate exchange payload: '{received}'");
            }
        }
    }

    private static string Message(
        string source,
        string destination,
        string phase,
        int step,
        int value)
    {
        return $"mpmc-xlang/1 {source} {destination} {phase} {step} {value}";
    }

    private readonly record struct Peer(string Name, int Id);
}
