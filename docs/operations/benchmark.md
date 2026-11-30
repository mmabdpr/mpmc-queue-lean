# Benchmarks

The benchmark harness is intentionally separate from the test suite. Results
are machine-specific; compare only runs with the same CPU, compiler, and
governor settings.

## In-process queue

```sh
bazel run -c opt //bench:mpmc_bench -- 4 4 2000000 1024
bazel run -c opt //bench:mpmc_bench_header -- 4 4 2000000 1024
```

Arguments are producers, consumers, operations, and capacity. The first
target measures the linked library; the second measures the header-only path at
the caller's optimization level. `bench/compare.cpp` compares against a
reference implementation when its include directory is supplied.

## Shared-memory channel

```sh
tools/bench_shm.sh
```

The script builds the canonical library with Bazel, records the compiler,
kernel, CPU, source hashes, and dependency hashes, then runs the multi-process
latency/throughput matrix. The wire protocol and fairness rules are documented
in `bench/shm/PROTOCOL.md`. The script also builds Redis, NATS, and iceoryx2
comparators when their local dependencies are available; those comparators are
not part of the library's proof or test surface.

## C# lease cost

```sh
tools/bench_csharp.sh
```

This measures `MpmcQueue` through the per-operation `SafeHandle` lease. It is a
useful regression number for the C# wrapper, not a claim about the C queue's
intrinsic throughput. The previous striped gate was faster but had a weaker
lifetime argument; see [C# design](../design/csharp-design.md).

## Reporting

Store raw logs and the manifest from `tools/bench_shm.sh`; do not compare
numbers from different machines or from a debug build. The queue's
non-blocking fast path is not wait-free, so a single descheduled thread can
move tail latency without changing the algorithm.

## Related

- [Build](build.md)
- [Verification boundary](../concepts/verification-boundary.md)
- [Shared-memory benchmark protocol](../../bench/shm/PROTOCOL.md)
