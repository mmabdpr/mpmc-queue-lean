<!--
SPDX-FileCopyrightText: 2026 Mohammad Mahdi Abdollahpour
SPDX-License-Identifier: CPAL-1.0
-->

# Shared-memory benchmark harness

This page describes the multi-process benchmark for `mpmc_shm` and its
in-process kernel ablation.

The runner is `tools/bench_shm.sh`; the preregistered protocol is
[`PROTOCOL.md`](PROTOCOL.md).

## What it measures

| Endpoint            | What it does                                                                                                                                                                      |
| ------------------- | --------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| Throughput          | `P` producers and `C` consumers on one channel. Every message carries `(sequence, producer)`; every body byte is checked. A lost, duplicated, or corrupted message fails the run. |
| Latency             | Closed-loop ping-pong over two unidirectional channels. Serial endpoint uses batch 1; batched endpoint exposes pipelined half-RTT.                                                |
| Control plane       | Payload length 0; only the free/data queue operations run.                                                                                                                        |
| Descriptor ablation | Writes only the 16-byte header; never credited with delivered bytes.                                                                                                              |
| Kernel ablation     | Same queue kernel in one process with threads; the floor, not a competitor.                                                                                                       |

`clock_gettime(CLOCK_MONOTONIC)` is used throughout. On the macOS pilot
machine it reports 1000 ns steps, so per-operation differences are quantized;
serial half-RTT is computed over the whole run. Linux usually has nanosecond
resolution.

macOS has no public hard affinity on Apple Silicon. `--pin 1` requests
`QOS_CLASS_USER_INTERACTIVE` and reports the placement string. Linux uses
`sched_setaffinity` with one CPU per participant. Process count is recorded.

## What it does not measure

- The kernel ablation is an in-process floor, not a competitor.
- Descriptor-only runs are an ablation; they are never credited with delivered
  bytes.
- Redis and NATS cross a socket and a broker thread. Report them as a separate
  family, not as the shared-memory headline.
- The macOS clock quantizes per-operation differences; the reported placement
  string is best effort, not hard affinity.
- The harness is a measurement tool, not a correctness proof. Its validity
  checks reject lost, duplicated, corrupted, or malformed runs; they do not
  prove the queue or channel correct.

## Build and run

```sh
mkdir -p .bench/build
bazel build -c opt //bindings/c:mpmc
clang++ -O3 -std=c++17 -I bindings/c/include bench/shm/shm_bench.cpp \
  bazel-bin/bindings/c/libmpmc.a -lpthread -o .bench/build/shm_bench
```

Run one endpoint:

```sh
./.bench/build/shm_bench --mode throughput --producers 1 --consumers 1 \
  --payload 64 --slots 4096 --reps 5 --warmup 1 --pin 1 \
  --work-dir .bench/work --json result.json
```

`--payload 0` selects the control plane; `--verify descriptor` selects the
ablation; `--api send` measures copying send instead of reserve/publish.

Run the full matrix:

```sh
tools/bench_shm.sh                 # defaults: 1 warmup, 5 measured, 3 pilot
REPS=30 WARMUP=7 tools/bench_shm.sh
SKIP_REDIS=1 SKIP_NATS=1 SKIP_IOX2=1 tools/bench_shm.sh
```

Results, logs, commands, manifest, and summary land under
`.bench/results/<UTC timestamp>/`. Redis and iceoryx2 are built under
`.bench/deps/`; NATS is unpacked there. Broker sockets are unique per run and
loopback-only.

## Large-object stream

`large_object_bench` streams a logical object through one producer/consumer
channel using the wire format in
[`examples/large_object/README.md`](../../examples/large_object/README.md). The
channel never holds the whole object.

```sh
bazel run -c opt //bench:large_object_bench -- \
  --bytes 4G --chunk 4M --slots 2 --reps 3 --warmup 1 \
  --api zero --verify full --kind document
LARGE=1 tools/bench_large_objects.sh
```

`--kind document` is a fixed-layout synthetic record with a string, map, tree,
and graph; it is the default for `tools/bench_large_objects.sh` and the
examples. It is payload-bound, so use `--kind records` for a smaller, uniform
record payload; that row is still fully validated. `--api copy` measures
copy-in send instead of reservation/publish. `--verify full` checks every
payload byte; `--verify checksum` checks the cumulative hash; `--verify none`
omits both the hash and payload check.

The 4/8 GiB rows are opt-in because they move real data; ordinary CI uses
64 MiB examples only. The separate comparative harness is in
[`bench/large_compare/README.md`](../large_compare/README.md).

Timing starts after the consumer is ready and excludes copy scratch
allocation. `peak_rss` is the process high-water mark across warmup and
repetitions and includes touched shared-memory pages. Latency is sampled from at
most the first 100,000 chunks per repetition; sampling is omitted when the
object has more than 4096 chunks and `slots` is at least 4096.

## Comparators

- `bench/comparators/iceoryx2/`: Rust, `iceoryx2 = "=0.10.1"`, loan API,
  pub/sub 1P1C only. No competing-consumer mode, so no 4P4C row.
- `bench/comparators/resp_bench.cpp`: RESP client; Redis
  `LPUSH`/`RPOP`/`BRPOP`, pipelined. 1P1C and 4P4C.
- `bench/comparators/nats_bench.cpp`: NATS text client; core queue group,
  loopback TCP. 1P1C and 4P4C.

Redis and NATS cross a socket and a broker thread; report them as a separate
family, not as the shared-memory headline.

## Validity

A run is valid only when:

- Total count equals `P * per_producer`.
- Every per-producer count is exact.
- Every sequence bit is set once.
- No worker reported an error.

Timeouts kill the process group and record a failed run. Warmup runs are
executed and verified but excluded from the summary.

Derived counts are validated before any allocation or worker launch: producer
count times per-producer work, the padded bitmap size, and latency warmup plus
measured batches times the batch size must all be representable. The kernel
ablation rejects a zero message count. The latency ping worker is placed at
`core-base`; the pong worker is placed at `core-base + 1`, applied exactly once.
The NATS and RESP clients bound protocol lines, reject unknown or malformed
frames, and fail a partial frame after a deterministic deadline.

`tools/bench_summary.py` treats an empty `summary` object, a row reporting
failed runs, a whitespace-only JSONL file, and a declared artifact without at
least one validated row as evidence failures, and exits nonzero.
`tools/test_bench_summary.sh` covers those fixtures.
