<!--
SPDX-FileCopyrightText: 2026 Mohammad Mahdi Abdollahpour
SPDX-License-Identifier: CPAL-1.0
-->

# Benchmarks

Benchmarks are separate from the test suite. Results are machine-specific:
compare only runs with the same CPU, compiler, and governor settings.

## At a glance

| Family                 | Command                                                          | What it measures                                           |
| ---------------------- | ---------------------------------------------------------------- | ---------------------------------------------------------- |
| In-process queue       | `bazel run -c opt //bench:mpmc_bench -- 4 4 2000000 1024`        | Linked library throughput and latency.                     |
| Header-only queue      | `bazel run -c opt //bench:mpmc_bench_header -- 4 4 2000000 1024` | Header-only path at the caller's optimization level.       |
| Shared-memory channel  | `tools/bench_shm.sh`                                             | Multi-process latency and throughput matrix.               |
| Fluent consumer        | `bazel run -c opt //bench:shm_fluent_bench -- 2`                 | Consume-side overhead of the fluent API.                   |
| Large-object streaming | `tools/bench_large_objects.sh`                                   | Generation, transport, and verification of large payloads. |
| C# lease               | `tools/bench_csharp.sh`                                          | `MpmcQueue` cost through the `SafeHandle` lease.           |

## In-process queue

### When to use the in-process queue benchmark

Measure the in-process bounded MPMC queue through the compiled library or the
header-only path. Use both targets to see the cost of the calling convention
and optimization level.

### In-process queue command

```sh
bazel run -c opt //bench:mpmc_bench -- 4 4 2000000 1024
bazel run -c opt //bench:mpmc_bench_header -- 4 4 2000000 1024
```

Arguments are producers, consumers, operations, and capacity.

### What the in-process queue measures

| Target                      | Path                                                     |
| --------------------------- | -------------------------------------------------------- |
| `//bench:mpmc_bench`        | The linked library.                                      |
| `//bench:mpmc_bench_header` | The header-only path at the caller's optimization level. |

### What the in-process queue does not measure

- A reference implementation unless a real external checkout is supplied.
- The analysis-only stub, which must never be run or cited as evidence.
- Correctness; the test suite covers that separately.

### Reference comparison and the stub

`bench/compare.cpp` compares against the external `mpmc-queue` reference only
when a real checkout of that repository is supplied on the include path.

The `bench/reference/mpmc_queue.hpp` stub is analysis-only. It declares but
never defines the reference members, and it must not be used for a run or cited
as comparison evidence.

- A stub-backed executable fails to link.
- `//bench:compare` is compiled only for analysis.
- `//bench:reference_link_fail` compiles the same header, requires the link
  step to fail with both `mpmc_queue::try_push` and `mpmc_queue::try_pop`
  unresolved, and links a control translation unit that includes the header
  but calls neither member.

### In-process queue output

The targets print their measurements to standard output. Record the compiler,
CPU, operation counts, and capacity with any result.

### See also: in-process queue

- [Algorithm](../design/algorithm.md)
- [Tests](test.md)

## Shared-memory channel

### When to use the shared-memory benchmark

Measure the named shared-memory channel across processes, including latency and
throughput cells and the optional external comparators.

### Shared-memory command

```sh
tools/bench_shm.sh
```

### What the shared-memory benchmark measures

The script builds the canonical library, records the compiler, kernel, CPU,
source hashes, and dependency hashes, then runs the multi-process
latency/throughput matrix. The protocol and fairness rules are in
[`bench/shm/PROTOCOL.md`](../../bench/shm/PROTOCOL.md).

Redis, NATS, and iceoryx2 comparators are built when their local dependencies
are available. They are not part of the proof or test surface.

### What the shared-memory benchmark does not measure

- Comparator families that were skipped or whose local dependencies are
  missing.
- The proof or test surface; comparator results are not correctness evidence.
- Cross-machine comparisons; record the compiler, kernel, CPU, and hashes.

### Shared-memory environment variables

Every requested cell is recorded in `cell-status.tsv` and its artifact name in
`expected-artifacts.txt`. A requested cell that exits nonzero or leaves a
missing or empty artifact fails the run after the remaining cells and the
summary are processed. A build or server-start failure for a family that was
not skipped also fails the run.

| Variable       | Effect                    |
| -------------- | ------------------------- |
| `SKIP_REDIS=1` | Omit the Redis family.    |
| `SKIP_NATS=1`  | Omit the NATS family.     |
| `SKIP_IOX2=1`  | Omit the iceoryx2 family. |

These skip variables are the explicit way to omit a family.

### Shared-memory summary validation

`tools/bench_summary.py` requires `expected-artifacts.txt` to exist and name at
least one artifact. It requires every summary object to declare an explicit
non-negative `failed_runs` count and a strictly positive median measurement.

It reports:

- malformed JSON/JSONL records;
- empty summary objects;
- rows reporting failed runs;
- missing `failed_runs`;
- zero or negative measurements;
- whitespace-only JSONL files;
- missing or empty declared artifacts;
- a declared artifact that exists but yields no validated row.

The summarizer writes `summary.md` and `summary.csv` and then exits nonzero
when any of those evidence problems occurred. Summary generation is not
optional: the runner reports the summarizer's failure and keeps the run
artifacts under `.bench/results/` for diagnosis.

`tools/test_bench_summary.sh` exercises these fixture cases, including a
missing manifest, a missing `failed_runs` count, and a zero measurement. CI
runs that fixture script in every Python quality cell.

### Shared-memory latency self-test

The latency evidence path can be checked without a broker or a daemon:

```sh
bazel test -c opt //bench:shm_latency_selftest //bench:shm_latency_smoke
```

### Shared-memory output and artifacts

- `cell-status.tsv`: every requested cell.
- `expected-artifacts.txt`: artifact names for every requested cell.
- `summary.md` and `summary.csv`: generated summary tables.
- `.bench/results/`: retained run artifacts for diagnosis.

Store raw logs and the manifest from `tools/bench_shm.sh`.

### See also: shared-memory channel

- [Shared-memory harness](../../bench/shm/README.md)
- [Benchmark protocol](../../bench/shm/PROTOCOL.md)
- [Shared-memory concepts](../concepts/shared-memory.md)

## Fluent consumer overhead

### When to use the fluent consumer benchmark

Check the consume-side cost of the fluent API when a tight scan is
performance-sensitive.

### Fluent consumer command

```sh
bazel run -c opt //bench:shm_fluent_bench -- 2
```

### What the fluent consumer benchmark measures

This opt-in microbenchmark pre-fills a real named channel and times only the
consume side. It compares:

- a raw byte loop;
- `borrow_ref::operator[]`;
- `borrow_ref::for_each_byte`;
- the FNV built-in.

On the local macOS M3 Max pilot, `for_each_byte` and built-ins were within a
few percent of the raw equivalent at 1 MiB, while per-byte `operator[]` was
scalar and roughly an order of magnitude slower. Use built-ins, typed loads, or
`for_each_byte` for tight scans.

### What the fluent consumer benchmark does not measure

- The send path or channel setup.
- A CI gate; this is evidence, not a regression gate.
- Portable absolute numbers; results are host-specific.

### Fluent consumer output

Record the compiler, CPU, size, repetitions, and payload layout with any
result.

### See also: fluent consumers

- [Fluent consumers design](../design/fluent-api.md)
- [Shared-memory harness](../../bench/shm/README.md)

## Large-object streaming

### When to use the large-object benchmark

Measure streaming a large object as an ordered sequence of chunks over a
one-producer/one-consumer channel, and compare it with other transports.

### Large-object command

```sh
tools/bench_large_objects.sh
LARGE=1 tools/bench_large_objects.sh
```

### Large-object matrix

The default matrix covers 64 MiB, 256 MiB, and 1 GiB with 1 MiB, 4 MiB, and
16 MiB chunks and a two-slot ring. `LARGE=1` adds 4 GiB and 8 GiB rows.

| Setting        | Payload and shape                                                            |
| -------------- | ---------------------------------------------------------------------------- |
| default        | `document`: fixed-layout synthetic record with string, map, tree, and graph. |
| `KIND=records` | Smaller-record sensitivity row; still fully validated.                       |
| `LARGE=1`      | Adds 4 GiB and 8 GiB rows.                                                   |

The default payload is payload-bound, so `KIND=records` is the smaller-record
sensitivity row. The transfer is generated and verified incrementally. The
channel mapping is the ring plus alignment and queue metadata, not the logical
object size.

### What the large-object benchmark measures

- GiB/s.
- Per-chunk end-to-end latency, including fill, backpressure, and verification.
- Peak RSS.

Timing starts after the consumer is ready and excludes copy scratch allocation.
The benchmark measures generation plus transport plus verification.

### What the large-object benchmark does not measure

- A serializer comparison.
- The logical object size as channel memory; the reported ring is `slots`
  times the slot stride plus queue headers and guards.
- Full verification when `--verify none` is used. That mode still generates
  and validates the header, but omits the cumulative wire hash and payload
  check.
- Latency beyond the sampled chunks: latency is sampled from at most the first
  100,000 chunks per repetition. When the object has more than 4096 chunks and
  `slots` is at least 4096, latency sampling is omitted.

`peak_rss` is the process high-water mark across warmup and repetitions and
includes touched shared-memory pages.

### Large-object output and artifacts

The benchmark reports GiB/s, per-chunk end-to-end latency, and peak RSS. See
[`bench/shm/large_object_bench.cpp`](../../bench/shm/large_object_bench.cpp)
and the [wire format](../../examples/large_object/README.md).

### Large-object comparative runner

The comparative harness is in
[`bench/large_compare/README.md`](../../bench/large_compare/README.md). The
comparative runner is separate from `tools/bench_large_objects.sh`.

- Linux CI builds it and runs the mpmc smokes plus a four-stream mpmc cell
  through the Python runner.
- macOS CI also tests the Rust iceoryx2 adapter and runs a two-process odd-tail
  smoke.
- A separate Linux CI job starts Redis and pinned NATS 2.15.3, runs a small
  mpmc/Redis/NATS smoke with a short tail, and requires a forced NATS
  disconnect to produce a failed row.
- The disconnect check reads the broker's `/varz` `in_msgs` counter through the
  tracked, self-tested `tools/parse_nats_varz.py`. Malformed or incomplete
  broker JSON fails the step instead of being treated as zero traffic.
- It does not publish throughput and does not run the full four-adapter matrix.

The latest clean macOS 1P1C and paired results are in
[`bench/large_compare/README.md#latest-clean-macos-run`](../../bench/large_compare/README.md#latest-clean-macos-run).
They are a development-host pilot, not a pinned-Linux publication.

The runner supports single-stream and synchronized four-stream (`--streams 4`)
modes. It writes its plan, summary, and paired deltas under
`.bench/large-compare/<UTC timestamp>-<pid>/`, and exits nonzero when any row
fails or is skipped or the plan is unreconciled.

Row status contract:

- A measured component is `pass` only when every measured stream row is
  `pass`.
- A warmup component is `warmup` only when every warmup stream row is
  `warmup`.
- Neither may carry a nonempty `error`.
- The aggregate row keeps the summarizer's `pass`/`fail` status; a warmup
  aggregate is `pass` only when all four warmup components are `warmup` with
  no error.
- A row that reports `error` fails even if another field or a later rewrite
  says `pass`.

`python3 tools/bench_large_compare.py --selftest` covers those status, error,
warmup, and aggregate cases in CI without launching a benchmark.

### See also: large-object streaming

- [Large-object comparison](../../bench/large_compare/README.md)
- [Wire format](../../examples/large_object/README.md)
- [Large-object bench source](../../bench/shm/large_object_bench.cpp)

## C# lease cost

### When to use the C# lease benchmark

Track the cost of the C# wrapper's per-operation `SafeHandle` lease across
changes.

### C# lease command

```sh
tools/bench_csharp.sh
```

### What the C# lease benchmark measures

`MpmcQueue` through the per-operation `SafeHandle` lease.

### What the C# lease benchmark does not measure

The C queue's intrinsic throughput. This is a regression number for the C#
wrapper, not a claim about the native queue.

### C# lease output

The script prints its measurements. Record the runtime, hardware, and
configuration with any result.

### See also: C# lease

- [C# design](../design/csharp-design.md)
- [C# binding](../bindings/csharp.md)

## Reporting

Store raw logs and the manifest from `tools/bench_shm.sh`. Do not compare
numbers from different machines or from a debug build. The queue's fast path is
not wait-free, so one descheduled thread can move tail latency without changing
the algorithm.

## Related guides

- [Build](build.md)
- [Verification boundary](../concepts/verification-boundary.md)
- [Shared-memory benchmark protocol](../../bench/shm/PROTOCOL.md)
- [Shared-memory benchmark harness](../../bench/shm/README.md)
- [Large-object comparison benchmark](../../bench/large_compare/README.md)
- [C# lease benchmark](../../bench/csharp/README.md)
