# Benchmarks

Benchmarks are separate from the test suite. Results are machine-specific;
compare only runs with the same CPU, compiler, and governor settings.

## In-process queue

```sh
bazel run -c opt //bench:mpmc_bench -- 4 4 2000000 1024
bazel run -c opt //bench:mpmc_bench_header -- 4 4 2000000 1024
```

Arguments are producers, consumers, operations, and capacity. The first target
measures the linked library; the second measures the header-only path at the
caller's optimization level. `bench/compare.cpp` compares against a reference
implementation when its include directory is supplied.

## Shared-memory channel

```sh
tools/bench_shm.sh
```

The script builds the canonical library, records the compiler, kernel, CPU,
source hashes, and dependency hashes, then runs the multi-process
latency/throughput matrix. The protocol and fairness rules are in
[`bench/shm/PROTOCOL.md`](../../bench/shm/PROTOCOL.md). Redis, NATS, and
iceoryx2 comparators are built when their local dependencies are available;
they are not part of the proof or test surface.

## C# lease cost

```sh
tools/bench_csharp.sh
```

This measures `MpmcQueue` through the per-operation `SafeHandle` lease. It is a
regression number for the C# wrapper, not a claim about the C queue's intrinsic
throughput. See [C# design](../design/csharp-design.md) for the tradeoff.

## Reporting

Store raw logs and the manifest from `tools/bench_shm.sh`. Do not compare
numbers from different machines or from a debug build. The queue's fast path is
not wait-free, so one descheduled thread can move tail latency without changing
the algorithm.

## See also

- [Build](build.md)
- [Verification boundary](../concepts/verification-boundary.md)
- [Shared-memory benchmark protocol](../../bench/shm/PROTOCOL.md)
