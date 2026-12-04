<!--
SPDX-FileCopyrightText: 2026 Mohammad Mahdi Abdollahpour
SPDX-License-Identifier: CPAL-1.0
-->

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
caller's optimization level. `bench/compare.cpp` compares against the external
`mpmc-queue` reference only when a real checkout of that repository is supplied
on the include path. The `bench/reference/mpmc_queue.hpp` stub is analysis-only,
declares but never defines the reference members, and must not be used for a
run or cited as comparison evidence. A stub-backed executable fails to link;
`//bench:compare` is compiled only for analysis, and
`//bench:reference_link_fail` compiles the same header, requires the link step
to fail with both `mpmc_queue::try_push` and `mpmc_queue::try_pop` unresolved,
and links a control translation unit that includes the header but calls
neither member.

## Shared-memory channel

```sh
tools/bench_shm.sh
```

The script builds the canonical library, records the compiler, kernel, CPU,
source hashes, and dependency hashes, then runs the multi-process
latency/throughput matrix. The protocol and fairness rules are in
[`bench/shm/PROTOCOL.md`](../../bench/shm/PROTOCOL.md). Redis, NATS, and
iceoryx2 comparators are built when their local dependencies are available;
they are not part of the proof or test surface. Every requested cell is
recorded in `cell-status.tsv` and its artifact name in
`expected-artifacts.txt`. A requested cell that exits nonzero or leaves a
missing or empty artifact fails the run after the remaining cells and the
summary are processed; `SKIP_REDIS=1`, `SKIP_NATS=1`, and `SKIP_IOX2=1` are
the explicit way to omit a family. A build or server-start failure for a
family that was not skipped also fails the run.

`tools/bench_summary.py` requires `expected-artifacts.txt` to exist and name at
least one artifact, and requires every summary object to declare an explicit
non-negative `failed_runs` count and a strictly positive median measurement. It
reports malformed JSON/JSONL records, empty summary objects, rows reporting
failed runs, missing `failed_runs`, zero or negative measurements,
whitespace-only JSONL files, missing or empty declared artifacts, and a declared
artifact that exists but yields no validated row. It writes `summary.md` and
`summary.csv` and then exits nonzero when any of those evidence problems
occurred. Summary generation is not optional: the runner reports the
summarizer's failure and keeps the run artifacts under `.bench/results/` for
diagnosis. `tools/test_bench_summary.sh` exercises these fixture cases,
including a missing manifest, a missing `failed_runs` count, and a zero
measurement, and CI runs that fixture script in every Python quality cell.

The latency evidence path can be checked without a broker or a daemon:

```sh
bazel test -c opt //bench:shm_latency_selftest //bench:shm_latency_smoke
```

## Fluent consumer overhead

```sh
bazel run -c opt //bench:shm_fluent_bench -- 2
```

This opt-in microbenchmark pre-fills a real named channel and times only the
consume side. It compares a raw byte loop, `borrow_ref::operator[]`,
`borrow_ref::for_each_byte`, and the FNV built-in. On the local macOS M3 Max
pilot, `for_each_byte` and built-ins were within a few percent of the raw
equivalent at 1 MiB, while per-byte `operator[]` was scalar and roughly an order of magnitude slower.
Use built-ins, typed loads, or `for_each_byte` for tight scans. This is
evidence, not a CI gate; record the compiler, CPU, size, repetitions, and
payload layout with any result.

## Large-object streaming

```sh
tools/bench_large_objects.sh
LARGE=1 tools/bench_large_objects.sh
```

The default matrix covers 64 MiB, 256 MiB, and 1 GiB with 1 MiB, 4 MiB, and
16 MiB chunks and a two-slot ring. `LARGE=1` adds 4 GiB and 8 GiB rows. The
default payload is `document`: a fixed-layout synthetic record with a string,
map, tree, and graph. It is payload-bound, so `KIND=records` is the
smaller-record sensitivity row; it is still fully validated. The transfer is
generated and verified incrementally; the channel mapping is the ring plus
alignment and queue metadata, not the logical object size.
Timing starts after the consumer is ready and excludes copy scratch
allocation. The benchmark reports GiB/s, per-chunk end-to-end latency
(including fill, backpressure, and verification), and peak RSS. It measures generation plus
transport plus verification, not a serializer comparison. `--verify none`
still generates and validates the header, but omits the cumulative wire hash
and payload check. See [`bench/shm/large_object_bench.cpp`](../../bench/shm/large_object_bench.cpp)
and the [wire format](../../examples/large_object/README.md). The comparative
harness is in
[`bench/large_compare/README.md`](../../bench/large_compare/README.md). The
comparative runner is separate from `tools/bench_large_objects.sh`: Linux CI
builds it and runs the mpmc smokes plus a four-stream mpmc cell through the
Python runner, while macOS CI also tests the Rust iceoryx2 adapter and runs a
two-process odd-tail smoke. A separate Linux CI job starts Redis and pinned
NATS 2.15.3, runs a small mpmc/Redis/NATS smoke with a short tail, and requires
a forced NATS disconnect to produce a failed row. The disconnect check reads the
broker's `/varz` `in_msgs` counter through the tracked, self-tested
`tools/parse_nats_varz.py`; malformed or incomplete broker JSON fails the step
instead of being treated as zero traffic. It does not publish
throughput and does not run the full four-adapter matrix. The latest clean
macOS 1P1C and paired results are in
[`bench/large_compare/README.md#latest-clean-macos-run`](../../bench/large_compare/README.md#latest-clean-macos-run);
they are a development-host pilot, not a pinned-Linux publication. The runner
supports single-stream and synchronized four-stream (`--streams 4`) modes, writes its
plan, summary, and paired deltas under
`.bench/large-compare/<UTC timestamp>-<pid>/`, and exits nonzero when any row
fails or is skipped or the plan is unreconciled. The row status contract is
explicit: a measured component is `pass` only when every measured stream row is
`pass`, a warmup component is `warmup` only when every warmup stream row is
`warmup`, and neither may carry a nonempty `error`. The aggregate row keeps the
summarizer's `pass`/`fail` status; a warmup aggregate is `pass` only when all
four warmup components are `warmup` with no error. A row that reports `error`
therefore fails even if another field or a later rewrite says `pass`.
`python3 tools/bench_large_compare.py --selftest` covers those status, error,
warmup, and aggregate cases in CI without launching a benchmark.

The reported ring is `slots` times the slot stride plus queue headers and
guards, not the logical object size. `peak_rss` is the process high-water mark
across warmup and repetitions and includes touched shared-memory pages. Latency
is sampled from at most the first 100,000 chunks per repetition; when the
object has more than 4096 chunks and `slots` is at least 4096, latency sampling
is omitted.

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
