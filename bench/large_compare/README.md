<!--
SPDX-FileCopyrightText: 2026 Mohammad Mahdi Abdollahpour
SPDX-License-Identifier: CPAL-1.0
-->

# Large-object comparison benchmark

This page documents the harness that compares a streamed large object across
`mpmc_shm`, iceoryx2, Redis, and NATS.

It is a separate harness from the small-message comparators. It does not change
the channel ABI or claim that one transport is universally faster.

## Scope

### What it measures

- End-to-end streaming of one logical object split into fixed-size chunks. A
  producer sends every chunk; a consumer validates the chunks, updates a
  cumulative hash, and signals completion only after the final required chunk.
  The object is never materialized.
- Two tracks over the same chunk envelope and admission window: Transport
  (header and geometry only, checksum omitted) and Object (full payload check
  plus cumulative checksum).
- The 1P1C headline, four independent 1P1C streams, 4/8 GiB stress rows, and
  8/16 MiB chunk-size sensitivity.
- Four adapters: `mpmc_shm`, iceoryx2, Redis, and NATS. Shared-memory and
  brokered socket families are reported separately.

### What it does not measure

- The queue alone. Transport rows include the payload write/touch and two
  adapter-specific generators; with `--prezero` they also add a full-chunk zero
  to the mpmc side.
- Competing consumers. The 4P4C pilot is deferred and outside this matrix; the
  four-stream mode is four independent 1P1C streams.
- A universal transport ranking. All published rows here are macOS pilot
  measurements; a pinned-Linux, paired, counterbalanced run with confidence
  intervals is required before a production performance claim.
- Durability, remote networking, authentication, crash recovery, or
  exactly-once delivery.
- A Redis capability limit. The Redis column is limited by this
  adapter/server interaction, not by Redis generally.
- iceoryx2 competing-consumer behavior. iceoryx2 0.11.0 has no
  competing-consumer mode, and this harness does not exercise it.
- A prefilled-template copy control. That control is not implemented; the
  adapter-as-written rows and the matched-zero control are the available
  evidence.

## Status

- Implemented: the shared frame and document payload, the control region, the
  supervisor, the mpmc/iceoryx2/Redis/NATS adapters, the golden and barrier
  selftests, the exact/odd-tail/boundary/one-chunk/three-chunk smokes, a
  synchronized four-stream smoke, and the matrix runner with a plan, summary,
  paired-summary output, and `--streams 4` mode.
- The 64 MiB-8 GiB 1P1C pilot and an earlier 4x1P1C scaling pilot ran on the
  macOS development host.
- A harness correction (wide payload stores, direct document writes, matched
  spin waits, and a matched loan-zero control) invalidated the first pilot's
  mpmc/Redis/NATS rows.
- The latest clean 1P1C and paired tables are in
  [Latest clean macOS run](#latest-clean-macos-run).
- The corrected pilot below is historical adapter evidence and establishes
  neither a raw-throughput lead nor equivalence.
- The synchronized four-stream and 4/8 GiB rows are reported only after their
  clean run; earlier 4x1P1C numbers came from independent
  `large_compare run` invocations with independent start barriers and are not a
  makespan.
- The 4P4C competing pilot is deferred and outside this matrix.

## Latest clean macOS run

Provenance and host:

- The clean four-adapter 1P1C table used `106f15d` (`core-final`).
- The matched-zero and as-written paired 11-repetition runs used `c0271e1`.
- The final synchronized four-stream rerun used `0b5e499`.
- The 4/8 GiB, short-tail, and 8/16 MiB sensitivity rows used `241c8a8`.
- The hardening commits `a04a637`, `6527da3`, `106f15d`, and `f07c174` change
  barrier/supervisor/runner contracts, signal-mask handling, and Linux broker
  RSS sampling, not the timed producer/consumer payload loop.
- `core-final` is the 1P1C rerun after the a04a637/6527da3/106f15d changes;
  `f07c174` only clears inherited signal masks and tightens runner/CI contracts.
- The paired, four-stream, and sensitivity rows predate the hardening.
- `d619885` is the numeric stream-id fix that predates those runs.
- Host: macOS 27.2.1, Mac15,10, Apple M3 Max, Clang; Redis 7.4.5 on a Unix
  socket (`maxmemory` 1 GiB, `noeviction`); NATS 2.15.3 on loopback
  (`max_payload` 16 MiB, `max_pending` 256 MiB configured); iceoryx2 0.10.1.
- No CPU affinity or governor control.
- The `document` body, one warmup, and 5 measured repetitions for the
  four-adapter table; every row in that table uses `--prezero`.
- The as-written section below shows why that flag changes the Transport result.
  The paired tables use 11 repetitions.
- These are macOS pilot numbers, not a pinned-Linux publication.

Object track, GiB/s (median completion time; full payload validation):

| Object  | Chunk | mpmc | iceoryx2 | Redis | NATS |
| ------- | ----: | ---: | -------: | ----: | ---: |
| 64 MiB  | 1 MiB | 4.14 |     4.17 | 0.057 | 2.48 |
| 64 MiB  | 4 MiB | 3.80 |     3.81 | 0.054 | 2.44 |
| 256 MiB | 1 MiB | 4.01 |     4.01 | 0.058 | 2.43 |
| 256 MiB | 4 MiB | 3.95 |     3.94 | 0.055 | 2.67 |
| 1 GiB   | 1 MiB | 4.04 |     4.04 | 0.058 | 2.46 |
| 1 GiB   | 4 MiB | 4.00 |     4.01 | 0.055 | 2.67 |

Transport track, GiB/s (header/geometry plus payload write and touch; not a
queue-only measurement):

| Object  | Chunk |  mpmc | iceoryx2 | Redis | NATS |
| ------- | ----: | ----: | -------: | ----: | ---: |
| 64 MiB  | 1 MiB | 12.38 |    12.45 | 0.057 | 3.35 |
| 64 MiB  | 4 MiB | 12.23 |    12.40 | 0.055 | 3.16 |
| 256 MiB | 1 MiB | 12.27 |    12.49 | 0.058 | 3.41 |
| 256 MiB | 4 MiB | 12.32 |    12.52 | 0.055 | 3.51 |
| 1 GiB   | 1 MiB | 12.32 |    12.49 | 0.058 | 3.31 |
| 1 GiB   | 4 MiB | 12.30 |    12.49 | 0.055 | 3.54 |

The Redis column in these tables is limited by this adapter/server interaction
(about 0.05-0.06 GiB/s) and is not a general Redis baseline or capability
limit. The four-adapter run is descriptive; the paired 11-repetition table is
the materiality evidence.

The paired 11-repetition mpmc-versus-iceoryx2 run uses the same deterministic
stream id per repetition. `delta %` is the median of the per-pair relative
effects; a negative value means mpmc finished sooner. The 95% interval is a
bootstrap of those paired percentages. Under the stated 2% materiality rule,
one of the twelve object/transport cells is material: 1 GiB/4 MiB Transport,
where mpmc finished 2.47% sooner; the other eleven are not material.

| Track     | Object  | Chunk | mpmc GiB/s | iceoryx2 GiB/s | delta % | 95% interval % | material      |
| --------- | ------- | ----: | ---------: | -------------: | ------: | -------------: | ------------- |
| Object    | 64 MiB  | 1 MiB |      3.885 |          3.866 |   +0.01 |  [-0.99, 0.73] | no            |
| Object    | 64 MiB  | 4 MiB |      3.683 |          3.716 |   +0.94 |   [0.24, 2.94] | no (below 2%) |
| Object    | 256 MiB | 1 MiB |      3.934 |          3.877 |   -0.63 | [-2.02, -0.46] | no (below 2%) |
| Object    | 256 MiB | 4 MiB |      3.862 |          3.836 |   -0.67 |  [-1.34, 0.26] | no            |
| Object    | 1 GiB   | 1 MiB |      3.923 |          3.950 |   +0.99 |  [-0.02, 1.71] | no            |
| Object    | 1 GiB   | 4 MiB |      3.889 |          3.895 |   -0.10 |  [-0.59, 0.71] | no            |
| Transport | 64 MiB  | 1 MiB |     12.084 |         11.848 |   -2.10 |  [-8.32, 2.90] | no            |
| Transport | 64 MiB  | 4 MiB |     11.784 |         11.950 |   +0.35 |  [-2.44, 3.58] | no            |
| Transport | 256 MiB | 1 MiB |     11.725 |         11.757 |   -0.38 |  [-1.70, 1.87] | no            |
| Transport | 256 MiB | 4 MiB |     12.009 |         11.756 |   -1.53 |  [-5.44, 1.68] | no            |
| Transport | 1 GiB   | 1 MiB |     11.619 |         11.829 |   +0.32 |  [-1.35, 3.49] | no            |
| Transport | 1 GiB   | 4 MiB |     12.097 |         11.756 |   -2.47 | [-4.40, -1.61] | yes           |

Interpretation:

- Run-to-run variation is visible: the 256 MiB/1 MiB iceoryx2 Transport median
  was 12.49 GiB/s in the 5-rep core table and 11.76 GiB/s in the 11-rep paired
  run.
- Use the paired table for mpmc/ice materiality; the four-adapter table is a
  descriptive snapshot.
- The largest object median difference is 0.99%; the material 1 GiB/4 MiB
  Transport row is -2.47%.
- The intervals are wide: Transport intervals extend to about ±8%, so
  differences larger than 2% are not excluded elsewhere.
- The data show one material Transport cell, not a consistent mpmc lead and not
  equivalence.
- Twelve cells are tested at 95% without a multiplicity correction; one
  material cell is therefore provisional and could be a false positive.
- Redis and NATS are brokered socket baselines and are not ranked with the
  shared-memory transports.

### As-written adapter configuration

The same 11-repetition paired design without `--prezero` measures the adapters
as written. The iceoryx2 adapter zeroes the full loan before filling it; the
mpmc adapter writes the payload directly and pays no extra zero pass. All six
Transport rows favor mpmc materially under the stated 2% rule; the 64 MiB/1 MiB
Object row is also material, and the other five Object rows are not. A negative
delta means mpmc finished sooner.

| Track     | Object  | Chunk | mpmc GiB/s | iceoryx2 GiB/s | delta % |  95% interval % | material      |
| --------- | ------- | ----: | ---------: | -------------: | ------: | --------------: | ------------- |
| Object    | 64 MiB  | 1 MiB |      3.865 |          3.820 |   -2.30 |  [-2.94, -1.19] | yes           |
| Object    | 64 MiB  | 4 MiB |      3.704 |          3.716 |   +0.77 |   [-1.13, 3.28] | no            |
| Object    | 256 MiB | 1 MiB |      3.911 |          3.903 |   -0.60 |   [-1.18, 0.25] | no            |
| Object    | 256 MiB | 4 MiB |      3.857 |          3.802 |   -1.63 |  [-2.06, -0.24] | no (below 2%) |
| Object    | 1 GiB   | 1 MiB |      3.915 |          3.940 |   +0.43 |   [-0.23, 1.33] | no            |
| Object    | 1 GiB   | 4 MiB |      3.868 |          3.874 |   -0.25 |   [-0.45, 0.49] | no            |
| Transport | 64 MiB  | 1 MiB |     13.021 |         12.171 |   -6.77 | [-12.39, -4.70] | yes           |
| Transport | 64 MiB  | 4 MiB |     12.662 |         11.996 |   -5.09 | [-10.49, -4.08] | yes           |
| Transport | 256 MiB | 1 MiB |     12.366 |         11.588 |   -6.29 |  [-9.74, -4.67] | yes           |
| Transport | 256 MiB | 4 MiB |     12.506 |         11.792 |   -6.25 |  [-8.84, -2.36] | yes           |
| Transport | 1 GiB   | 1 MiB |     12.330 |         11.725 |   -3.54 |  [-6.73, -1.50] | yes           |
| Transport | 1 GiB   | 4 MiB |     12.448 |         11.649 |   -7.30 |  [-9.09, -5.49] | yes           |

- As written, mpmc is materially ahead on all six Transport rows by 3.5-7.3%,
  and on the 64 MiB/1 MiB Object row by 2.30%; the other Object rows are not
  material.
- The Transport advantage is consistent with the extra iceoryx2 loan zero plus
  two different payload generators; those contributions were not isolated.
- It is not evidence that the mpmc queue alone is faster, and the iceoryx2 side
  could remove the zero with a sound uninitialized-loan path.

### Four independent 1P1C streams

The synchronized four-stream run starts four one-rep processes per cell behind
one shared barrier and reports the aggregate makespan over four objects. It uses
3 measured repetitions, `--prezero`, and 4 MiB or 1 MiB chunks. These are
medians of three runs, not paired intervals; they are descriptive and are not a
ranking. The largest observed start skew in this run was 1.342 ms across the
C++ `started_ns` values; the streams never started at exactly one instant.

| Object  | Chunk | mpmc obj / tr | iceoryx2 obj / tr | Redis obj / tr | NATS obj / tr |
| ------- | ----: | ------------: | ----------------: | -------------: | ------------: |
| 64 MiB  | 1 MiB | 15.31 / 43.30 |     15.25 / 36.00 |    0.26 / 0.26 |   2.59 / 2.49 |
| 64 MiB  | 4 MiB | 14.63 / 41.76 |     14.70 / 42.07 |    0.27 / 0.28 |   2.71 / 2.40 |
| 256 MiB | 1 MiB | 15.50 / 39.98 |     15.52 / 37.18 |    0.26 / 0.27 |   2.59 / 2.49 |
| 256 MiB | 4 MiB | 15.37 / 44.61 |     15.29 / 42.74 |    0.27 / 0.28 |   2.97 / 2.48 |
| 1 GiB   | 1 MiB | 15.63 / 44.66 |     15.66 / 41.95 |    0.26 / 0.27 |   2.63 / 2.53 |
| 1 GiB   | 4 MiB | 15.49 / 44.95 |     15.53 / 40.36 |    0.27 / 0.28 |   3.00 / 2.38 |

The Redis aggregate column is adapter/server-limited here, not a Redis scaling
claim.

- Values are GiB/s from the aggregate makespan; `obj` is the full document
  object track and `tr` is the transport track.
- Object throughput is close (within 0.5%) between mpmc and iceoryx2.
- Transport medians favor mpmc in five of six rows by about 4-20%; 64 MiB/4 MiB
  favors iceoryx2 by about 1%.
- The run-to-run spread is material at three repetitions, so these are
  descriptive, not a ranking.
- Redis and NATS are broker baselines: Redis is about 0.26-0.28 GiB/s and NATS
  about 2.4-3.0 GiB/s.
- Four independent streams exercise aggregate scaling, not competing consumers;
  the 4P4C pilot remains separate and is not implemented.

### 4 GiB and 8 GiB results

Manual stress rows, 4 MiB chunks, 1P1C, `--prezero`, 3 measured repetitions and
no warmup. Both tracks tested all four adapters. The whole object is never
allocated.

| Object |  mpmc obj / tr | iceoryx2 obj / tr | Redis obj / tr | NATS obj / tr |
| ------ | -------------: | ----------------: | -------------: | ------------: |
| 4 GiB  | 4.001 / 12.320 |    4.001 / 12.532 |  0.054 / 0.055 | 2.699 / 3.463 |
| 8 GiB  | 4.008 / 12.282 |    4.016 / 12.520 |  0.054 / 0.055 | 2.696 / 3.522 |

- GiB/s from median completion time.
- Object rows are close within 0.4%; transport is within about 1.7-1.9%, with
  iceoryx2 ahead in both rows, and no interval at three repetitions.
- A 4 GiB + 32-byte object with a short final chunk passed for both
  shared-memory adapters in both tracks at 3.912/3.877 GiB/s (object) and
  12.091/11.657 GiB/s (transport) mpmc/iceoryx2; two repetitions, no interval.
- Redis is completion-time-bound in this adapter configuration at about 74 s
  for 4 GiB and 147 s for 8 GiB; its sampled server CPU is about 73 s and 146 s
  and its end RSS about 61 MiB.
- The cause was not isolated from adapter polling, so this is not a Redis
  capability result.
- NATS server CPU is about 2.5-5.8 s, with end RSS 48-61 MiB.
- These are completion-time results, not a ranking.

### Chunk sensitivity

256 MiB object, 1P1C, 3 repetitions, `--prezero`; object / transport GiB/s:

|  Chunk |           mpmc |       iceoryx2 |         Redis |          NATS |
| -----: | -------------: | -------------: | ------------: | ------------: |
|  8 MiB | 3.792 / 12.007 | 3.830 / 11.683 | 0.052 / 0.052 | 2.292 / 2.760 |
| 16 MiB | 3.701 / 11.583 | 3.737 / 12.132 | 0.052 / 0.052 | 2.203 / 2.508 |

- The 8 MiB NATS row used the 16 MiB `max_payload` server; the 16 MiB row used
  the separately started 32 MiB server, so it is a labeled tuned configuration,
  not stock NATS.
- Redis is about 0.052 GiB/s at these chunk sizes; that is a property of this
  adapter/server configuration, not a general Redis limit.
- Three repetitions give no confidence interval; the rows are correctness and
  sensitivity evidence, not a ranking.

### Run provenance

- Every cited clean row has an artifact directory with `env.json`, the plan, the
  raw JSONL, commands, summaries, and logs.
- Artifacts are gitignored and kept at `.bench/large-compare/provenance/<name>`
  on the measurement host; `env.json` records the checkout `git_head` and
  `git_dirty`.
- Every cited run reports `git_dirty: false`; `core-final` also records
  `git_status_query: ok` and SHA-256 values for the harness and iceoryx2
  binaries.
- The older cited artifacts predate those fields, so an empty dirty list there
  cannot be distinguished from a failed git query, and their prebuilt binary
  identity is not independently hashed.
- A new run records a failed query as `git_dirty: null`, never as a clean tree.
- The digest is the first 16 hex digits of SHA-256 over `summary.md`.

| Run                 | `git_head`   | dirty | summary digest     |
| ------------------- | ------------ | ----- | ------------------ |
| `core-final`        | `106f15d62a` | false | `57f0c13eaec32022` |
| `paired-final`      | `c0271e1ed8` | false | `a9bb6c4b218b4508` |
| `as-written-final`  | `c0271e1ed8` | false | `3f608ec5b93de5d6` |
| `four-stream-final` | `0b5e499386` | false | `82efda1e71b786e7` |
| `chunk-8m-final`    | `241c8a8707` | false | `9dcf799f13e834e6` |
| `chunk-16m-final`   | `241c8a8707` | false | `20c8c4cedfe3af7f` |
| `large-4g8g-final`  | `241c8a8707` | false | `aabe224e7ddcb43f` |
| `tail-final`        | `241c8a8707` | false | `ac402dd1d98925a0` |

- `core-final` used the `106f15d` harness with the current plan schema and is
  the only row set rerun after the final hardening.
- The paired and as-written rows used the `c0271e1`-tree harness;
  `bench/large_compare` sources were unchanged from `c0271e1` through
  `0b5e499`, so the four-stream and sensitivity rows share that pre-hardening
  harness.
- Those earlier rows include the deadline-renewal change noted below.
- The `a04a637`, `6527da3`, `106f15d`, and `f07c174` hardening changes barrier,
  supervisor, runner, and signal-mask contracts and Linux broker RSS sampling
  but not the timed producer/consumer payload loop; only `core-final` was rerun
  after the measurement-relevant changes.
- Runners are at each run's recorded head; `git_head` is that checkout head, not
  a hash of the prebuilt harness binary.
- `core-final` records both executable hashes; the older cited artifacts
  predate that field and are reported as prebuilt.
- The four-stream run is the serialized rerun at `0b5e499`, before the final
  hardening; an earlier four-stream attempt was discarded because it overlapped
  other benchmarks on the same host.
- These are still macOS pilot results, and a pinned-Linux run is required
  before publication.

## What is compared

A logical object is split into fixed-size chunks. A producer sends every
chunk; a consumer validates the chunks, updates a cumulative hash, and
signals completion only after the final required chunk. The object is never
materialized.

Two tracks use the same chunk envelope and admission window:

| Track     | Payload validation                               | Purpose                                            |
| --------- | ------------------------------------------------ | -------------------------------------------------- |
| Transport | Header and chunk geometry only; checksum omitted | Transport plus payload write/touch; not queue-only |
| Object    | Full payload check plus cumulative checksum      | Headline end-to-end result                         |

The C channel ABI is unchanged. The C++ header adds a consuming
`mpmc::shm::message::release()` method covered by its own test; that C++ surface
is not an ABI change but is a new header-level API.

- Both tracks write every payload byte on the producer and read/touch every
  payload byte on the consumer.
- The Transport track uses the same v1 header with a zero checksum and geometry
  checks; the Object track enables the cumulative checksum and payload
  validation.
- The difference is validation under that configuration, not an isolated
  checksum cost.
- The Transport track is not a queue-only measurement: it still includes the
  payload write/touch and two adapter-specific generators. With `--prezero` it
  also adds a full-chunk zero to the mpmc side.
- Do not attribute a Transport difference to the queue alone.
- The unordered competing pilot uses a separately labeled per-chunk-checksum
  protocol.

Each adapter receives and sends the same bytes. The shared pieces live in
`bench/large_compare/common`:

- 64-byte little-endian header: `u64` stream id, total bytes and offset;
  `u32` chunk index and count; object kind, final flag, cumulative word-wise
  hash. All size arithmetic is checked before allocation or send.
- Chunk credits, returned across processes, and a completion bitmap reserved
  for the 4P4C competing pilot.
- Timing, histogram, CPU, RSS, and JSONL code. The ordered 1P1C path uses a
  W-entry published-timestamp ring, not a per-chunk array.

The header is the same application format used by
[`examples/large_object/README.md`](../../examples/large_object/README.md).
It is not part of the `mpmc_shm` ABI.

## Matrix

### Headline: one object, one producer, one consumer

| Object  |  Chunk sizes | Implementations             |
| ------- | -----------: | --------------------------- |
| 64 MiB  | 1 MiB, 4 MiB | mpmc, iceoryx2, Redis, NATS |
| 256 MiB | 1 MiB, 4 MiB | mpmc, iceoryx2, Redis, NATS |
| 1 GiB   | 1 MiB, 4 MiB | mpmc, iceoryx2, Redis, NATS |

The default publication table is 1P1C. Every row uses the same logical object
size, chunk size, in-flight budget, and validation mode. The headline body is
the `document` kind: a fixed-layout synthetic record with a string, map, tree,
and graph, specified in
[`examples/large_object/README.md`](../../examples/large_object/README.md).
It is a payload generator/validator, not a serializer or in-memory object
graph. `records` and `array` are sensitivity/correctness rows, not a second
full matrix. Report producer fill and consumer validation rates in every row;
mark a row payload-bound when either rate is below about 3x the Transport-track
rate.

### Chunk-size sensitivity

| Object  |  Chunk | Scope                                                                       |
| ------- | -----: | --------------------------------------------------------------------------- |
| 256 MiB |  8 MiB | mpmc, iceoryx2, Redis; NATS with `max_payload >= 8 MiB + 64`, labeled tuned |
| 256 MiB | 16 MiB | mpmc, iceoryx2, Redis; NATS only with a raised, labeled limit               |

NATS' stock `max_payload` is 1 MiB, so every NATS row uses a raised limit. The
pilot used 16 MiB for 1/4/8 MiB chunks and 32 MiB for the 16 MiB chunk. A
framed chunk must satisfy `chunk + 64 <= max_payload`. Label every tuned NATS
row with its limit; do not present it as stock NATS.

### Four independent streams

| Object per stream |        Chunk | Implementations                           |
| ----------------- | -----------: | ----------------------------------------- |
| 64 MiB            | 1 MiB, 4 MiB | mpmc, iceoryx2 (partitioned), Redis, NATS |
| 256 MiB           | 1 MiB, 4 MiB | mpmc, iceoryx2 (partitioned), Redis, NATS |
| 1 GiB             | 1 MiB, 4 MiB | mpmc, iceoryx2 (partitioned), Redis, NATS |

- Four independent 1P1C streams, one per pair, aggregate four objects.
- This measures scaling of dedicated channels, services, and queues, not
  competing consumption.
- iceoryx2 is labeled `partitioned 4×1P1C`; it is not MPMC.
- The runner's `--streams 4` mode starts four one-rep processes behind a shared
  barrier.
- The aggregate is `max(finished_ns) - min(started_ns)`; a failed stream fails
  the cell.
- `barrier_go_ns` is the native helper's timestamp immediately after the
  successful release compare-exchange.
- `start_skew_ns` records the release boundary and local start spread.
- The summary reports `start_skew_ms`, `max_start_skew_ms`, and
  `release_to_start_ms`.
- Broker CPU/RSS are sampled per stream after go.
- The intervals overlap, so broker samples are not summed into the aggregate
  and are not a cell-level broker cost.

A separate 4P4C competing-consumer pilot is deferred and outside this matrix.

- It would be limited to mpmc, Redis, and NATS.
- It would use one object per stream, four producers with disjoint offset
  ranges, per-chunk checksums, and a completeness bitmap.
- It would not use a cumulative ordered hash or an object-sized reassembly
  buffer.
- The shared credit pool and completion bitmap would live in shared memory; the
  credit pool is not broker memory.
- Do not compare that row with iceoryx2.

### 4 GiB and 8 GiB

| Object | Chunk | Topology | Scope                                                                                                            |
| ------ | ----: | -------- | ---------------------------------------------------------------------------------------------------------------- |
| 4 GiB  | 4 MiB | 1P1C     | mpmc, iceoryx2, Redis, NATS; mpmc mapping preflight, NATS payload check, Redis/iceoryx2 configured preconditions |
| 8 GiB  | 4 MiB | 1P1C     | mpmc, iceoryx2, Redis, NATS; mpmc mapping preflight, NATS payload check, Redis/iceoryx2 configured preconditions |

- These are manual stress rows, not a different algorithmic matrix.
- One ordered stream per pair streams into a validation-only consumer or a
  preallocated, pre-touched chunk-sized scratch buffer.
- Do not allocate an object-sized buffer.
- Do not add 4P4C or every chunk-size cross product at these sizes.
- Redis and NATS are included only when their list/pending memory is bounded by
  the same chunk window.
- The operator must configure Redis `maxmemory` above the window and NATS
  `max_pending` above the admitted data.
- The runner records the endpoint configuration but does not probe broker
  memory.
- A skipped run is recorded with a reason; it is not silently omitted.
- Three measured repetitions; never drop a failed run.
- The wire index/count are 32-bit, so an 8 GiB object at 1 MiB chunks is 8192
  chunks.
- Add one 4 GiB + 32-byte tail pilot at 4 MiB chunks as a correctness case,
  not a headline row.
- Cap wall time per row and stop with a failed result on timeout.

## Fairness rules

- **Same object and chunk bytes.** The producer generates the same document
  stream for every implementation; the consumer validates it.
  - The document generator writes every byte from `(stream_id, global offset)`.
  - The Transport track still writes and reads every byte.
- **Same wait and build policy.** Both workers use the same architecture pause
  hint and the same periodic liveness check.
  - The C++ harness is built with `-O3`; the Rust release uses LTO.
  - The direction of that asymmetry is unmeasured, and it is not LTO parity.
  - Both payload kernels use wide stores and direct full-record writes.
  - The iceoryx2 adapter zeroes a full loan before fill; the `--prezero`
    control adds the same full-chunk zero to the mpmc side only.
  - Without that control, a transport difference is an adapter-as-written
    effect, not an isolated queue result.
  - The iceoryx2 publisher uses its `RetryUntilDelivered` backpressure; the
    mpmc producer retries in user space.
  - Both are retry-on-full, and the completion includes either path; send-call
    time is reported separately.
- **Same in-flight budget.** Use a chunk-count window, not a byte count:
  `W = min(8, max(2, chunk_count / 4))`, identical for every implementation at
  a given object/chunk size.
  - At 1 GiB/4 MiB, W=8; at 64 MiB/4 MiB, W=4.
  - For the four-stream rows the window is per stream and the aggregate is 4W.
  - `mpmc_shm` uses `max(2, nextpow2(W + 1))` slots as its physical ring; the
    credit count remains W.
  - Record both.
  - A one-chunk object therefore uses two slots and W=1.
  - For NATS, set `max_pending` above `W * (chunk + 64)`; for Redis, size
    `maxmemory` above the window and record the actual memory.
  - Acquire credits before reserve/stage/send and return them only after
    validation and release.
- **Separate transport families.** mpmc and iceoryx2 are shared-memory
  transports; Redis and NATS are loopback broker/socket transports.
  - Never merge them into one ranking.
- **Same process model.** One producer process and one consumer process per
  stream.
  - Start timing only after both are ready.
  - Exclude process startup, connection setup, and scratch allocation.
  - The producer payload fill is reported separately; it is not hidden inside a
    send-call label.
- **Record server cost.** Redis/NATS broker CPU and RSS are part of the result,
  not hidden from the client measurement.
  - Adapter endpoint configuration, including effective socket buffers, is
    recorded in each row.
  - The runner records broker versions, advertised NATS payload limits, and
    Redis `used_memory_peak` before and after the matrix in `env.json` when the
    endpoints are reachable.
  - An unavailable CPU sample is `N/A`, distinct from a real zero.
  - `server_rss_end_mib` is an end sample (macOS `phys_footprint`; Linux
    `VmRSS`), not a peak-over-time sample.
  - NATS `max_pending` is operator-configured and not advertised, so it is
    recorded as unavailable.
- **No silent drops.** iceoryx2 history/overflow off; NATS slow-consumer
  failures reported; Redis list bounded.
  - Every run must end with all required chunks validated exactly once.
- **No object allocation.** A consumer may validate and discard, or write to a
  preallocated pre-touched destination at `offset`.
  - Reassembly is out of scope.
- **No cross-machine comparison.** Record CPU, OS, compiler, affinity,
  governor, page-cache policy, and broker versions.
  - Published claims require pinned Linux hardware; the macOS development host
    is a pilot only.
- **No hidden payload copies.** Redis and NATS adapters use scatter/gather
  sends and preallocated receive buffers; payload bytes are not copied into a
  per-message string.
  - Command prefixes and line buffers are small.
  - The unavoidable kernel socket copy is counted.
- **Payload-bound interpretation.** The Object track includes generation,
  hashing, and full validation; the transport send call is a small fraction of
  its time at 4 MiB chunks.
  - With `--prezero`, the matched zero runs before the fill timer and is
    included in the send label, not the fill label.
  - Do not rank transports from Object-track differences smaller than the
    reported fill/validation uncertainty.
  - The Transport track includes transport plus the payload write/touch and
    generator, so it is not a queue-only comparison; fill time is reported per
    row.
  - A common prefilled-template copy control is not implemented; the
    adapter-as-written rows and the matched-zero control are the available
    evidence.

## Credit return

A producer acquires one credit per chunk before reserving or staging it. The
consumer returns the credit after validating the chunk and releasing its
transport buffer. The return path is part of the measured result.

- **Shared memory:** a small reverse channel per stream; one ack per chunk or
  a batched ack every 4 chunks.
- **Redis:** a reverse list or `INCR` after validation; the ack command and
  response are counted.
- **NATS:** a reverse subject ack after validation; the ack message is counted.
- **4P4C competing pilot:** a shared-memory credit counter plus completeness
  bitmap, updated after validation. The counter is not stored in the broker.

The same ack granularity is used for every implementation. If only one side
can batch, use the same batch size for all. A run that cannot return credits
within its deadline fails; it does not silently run unbounded.

## Running the matrix

```sh
cargo build --release --manifest-path bench/large_compare/iceoryx2/Cargo.toml
python3 tools/bench_large_compare.py \
  --adapters mpmc,iceoryx2,redis,nats \
  --redis-socket /tmp/redis.sock --redis-pid "$(cat /tmp/redis.pid)" \
  --nats-port 4222 --nats-pid "$(cat /tmp/nats.pid)" \
  --sizes 64M,256M,1G --chunks 1M,4M \
  --kinds document --tracks object,transport --reps 5 --warmup 1 \
  --prezero
```

- `--prezero` adds a full-chunk zero to the mpmc fill only, matching the zero
  the iceoryx2 adapter performs on its full loan.
- It does not add work to the iceoryx2 side; Redis and NATS ignore it.
- The `prezero` JSON boolean is the requested comparison mode, not a claim that
  every adapter zeroed.
- As-written rows (without `--prezero`) leave the iceoryx2 loan zero unmatched
  and are adapter-as-written measurements, not queue evidence.
- Even with `--prezero`, generator and write-path differences remain.
- `--large` adds 4 GiB and 8 GiB rows.
- The runner interleaves adapters per repetition; repetitions are not run in
  adapter blocks.
- Add `--streams 4` for synchronized four-stream rows: it starts four one-rep
  processes per cell behind a shared barrier, and a failed stream fails the
  cell. A four-stream warmup is a separate cell and is never mixed into the
  measured aggregate.
- The runner creates a UTC artifact directory with `env.json`, `manifest.txt`,
  `commands.txt`, `plan.jsonl`, `results.jsonl`, `summary.csv`, `summary.md`,
  `paired.csv`, `logs/`, `histograms/`, `runs/` (per-run config, stats, and
  sample files), and the per-row harness JSONL.
- Four-stream runs also write `summary-four-stream.csv` and
  `summary-four-stream-components.csv`.
- The runner exits nonzero when a row fails or is skipped, when plan
  reconciliation fails, or when `--cleanup-sidecars` fails.
- A runner-wide lock refuses a second concurrent matrix, because overlapping
  benchmark processes contaminate CPU and I/O timing; rows must be serialized.
- Redis and NATS endpoints are external; the runner records skips when an
  endpoint is absent.
- Explicit `--redis-data-key`, `--redis-ack-key`, `--nats-subject`,
  `--nats-ack-subject`, `--iceoryx-service`, and `--iceoryx-ack-service` values
  are prefixes; the attempt nonce is appended.
- Redis must use `maxmemory-policy noeviction` with `maxmemory` above the
  window.
- NATS must advertise `max_payload >= chunk + 64`; `max_pending` is an
  operator-configured server limit that NATS does not advertise, so the runner
  records it as unavailable and cannot verify the admitted window.
- iceoryx2 is built by the runner.

## Adapters

All adapters implement `producer_open`/`consumer_open`, `send`, `receive`,
`release`, `send_ack`, `poll_ack`, `close`, `config_json`, and
`max_framed_chunk`. They share the frame encoder, decoder, checksum, credit
accounting, and result schema.

### mpmc_shm

- Dedicated channel per object/stream; 1P1C.
- Slot size = chunk + 64-byte header; slots = nextpow2(W + 1), with W as the
  chunk credit count. The physical ring may exceed the credit window.
- Zero-copy reserve/write/publish and receive/validate/release.
- Copy-send is a separate row, not mixed into the zero-copy headline.

### iceoryx2 0.11.0

- Loan/write/send and receive/validate/release.
- Set `initial_max_slice_len = chunk + 64`, publisher outstanding loans
  \>= W + 1, `subscriber_max_buffer_size` >= W, and at least one borrowed
  sample; history 0 and safe overflow off. Treat any drop/overflow as a
  failed run. Preflight a frame through the service and require exactly one
  recipient on each data send.
- Use a static service/pool sized for buffer slots, borrowed samples, and
  publisher loans per 1P1C service, plus metadata. Check backing-store and
  cgroup headroom for all four services before four-stream runs.
- Use a blocking/retry-on-full strategy and distinguish capacity exhaustion
  from configuration failure.
- 1P1C only. Four independent services are labeled partitioned, not MPMC.

### Redis 7.4.5

- Unix socket, `LPUSH`/`RPOP` or `BRPOP`, pipelined with scatter/gather sends
  and a preallocated receive buffer.
- Set `maxmemory >= 3 * window_bytes` and `maxmemory-policy noeviction`;
  keep `client-query-buffer-limit` above pipelined bytes; disable save and
  appendonly; fix `SO_SNDBUF`/`SO_RCVBUF`; record `used_memory_peak`.
- Redis is single-threaded and completion-time-bound in this adapter
  configuration; the cause was not isolated from adapter polling. Label it as
  a brokered socket baseline, and do not cite the result as a Redis capability
  limit. Record broker CPU and RSS.

### NATS 2.15.3

- Core NATS over loopback TCP; one subscriber for 1P1C; queue group only for
  the competing pilot. Use scatter/gather sends and a bounded line/read buffer;
  no per-message `std::string`.
- Confirm the subscription before timing; wait for a flush/ready handshake.
- Enforce `chunk + 64 <= max_payload`. The pilot used 16 MiB for 1/4/8 MiB
  chunks and 32 MiB for the 16 MiB chunk; stock NATS is 1 MiB. Label the
  raised limit in every row.
- Set `max_pending` above admitted data plus framing headroom, not just
  `W * (chunk + 64)`. NATS does not advertise `max_pending`; the adapter checks
  the advertised payload limit and one PUB frame, and the operator-configured
  pending limit remains unverified. Service publisher `PING` and `-ERR`
  messages during long runs; treat any slow-consumer disconnect or drop as a
  failed run. Record server CPU/RSS and the advertised payload limit.

## Metrics

Per run, emit raw JSONL plus a summary:

- Object completion wall time and body GiB/s.
- Per-chunk submit-to-receive and submit-to-validated latency with explicit
  per-adapter boundaries. Report fill, hash, send-call, receive-call, and
  validation time separately. Reserve is not the same operation across
  systems. Use a bounded histogram; report p99 only with at least 1,000
  samples, otherwise report max.
- Send-call, validation, and checksum time.
- Producer and consumer total CPU time.
- Not yet implemented: credit-stall count/time, steady-state chunk GiB/s,
  per-GiB CPU time, user/system CPU split, the 4P4C competing pilot, and
  targeted iceoryx2 dead-node cleanup after a SIGKILL. Broker versions,
  Redis `maxmemory`/`used_memory_peak`, advertised NATS limits, and effective
  socket buffers are recorded where available; Redis memory is sampled before
  and after the matrix, and an unavailable value is `N/A`.
- Client RSS high-water marks are reported separately. `server_rss_end_mib` is
  a broker end sample, not a peak-over-time claim; four-stream broker samples
  are per stream and are not summed into an aggregate.
- Failure count and reason; a failed run is never replaced or silently
  retried.
- Configuration: object size, chunk size, header bytes, window, slots,
  successful completion and byte counts, adapter endpoint configuration
  (mpmc geometry, Redis socket/keys, NATS subject/max_payload, iceoryx2 service
  names), CPU affinity, and first-touch policy.
- Per-row `pass`/`fail`/`skip` with a reason and unique run id. Preserve raw
  rows and logs for failures.

### Performance criterion

- A material difference requires a paired median relative effect of at least 2%
  and a 95% confidence interval of the paired percentages excluding zero;
  otherwise report no material difference.
- The summarizer emits paired deltas, ratios, percentages, and intervals in
  `paired.csv` and the paired section of `summary.md` when geometry and payload
  seeds match.
- The interval needs at least 11 paired runs, so smaller samples are
  provisional.
- Unpaired per-adapter medians are descriptive, not material-difference
  evidence.

### Warmup and timing

- Each worker first runs a small endpoint pre-touch transfer of
  `2 * ring slots` chunks on the same endpoint. It is setup, not a result row.
- A separate `--warmup N` full-object row may also run; failed warmups fail the
  command.
- Do not discard the first 10% of a measured object because that changes the
  completion-time metric.
- Measure from the supervisor's common monotonic ready barrier through the
  consumer's final validation and release; report the final ack drain
  separately.
- A four-stream makespan requires the synchronized runner; independent `run`
  invocations are not a makespan.
- When a histogram has fewer than 1,000 observations, the p99 field is the
  maximum; use the explicit `*_max_ns` fields.
- Measured repetitions: 11 for the corrected pilot, 5 by default, 3 for
  4/8 GiB.
- The matrix runner interleaves adapters per repetition, alternating the
  adapter order; each repetition is a separate harness invocation.
- Report the median, min, and max of per-run wall time, then derive GiB/s from
  those times. Do not average per-run GiB/s.
- A bootstrap 95% interval of the median may be reported only with at least 11
  measured runs; otherwise label the result provisional.

## Artifacts and CI

`bench/large_compare` produces:

```text
<UTC timestamp>-<pid>/
  env.json
  manifest.txt
  commands.txt
  plan.jsonl
  results.jsonl
  summary.csv
  summary.md
  paired.csv
  summary-four-stream.csv
  summary-four-stream-components.csv
  logs/
  histograms/
  runs/
```

- `summary.csv` holds single-stream per-adapter medians.
- `summary.md` holds the same rows when present, plus the four-stream aggregate,
  per-stream components, and the paired section.
- Four-stream runs also write `summary-four-stream.csv` and
  `summary-four-stream-components.csv`; component rows are not a ranking.
- `paired.csv` contains mpmc-versus-iceoryx2 deltas, ratios, and bootstrap
  intervals for matching geometry keys; when no cells pair, it is empty and
  `summary.md` says so.
- `plan.jsonl` reconciles every planned cell with its result.
- The runner exits nonzero when any row fails or is skipped, when the plan is
  unreconciled, or when `--cleanup-sidecars` fails.

### CI coverage

- Linux CI builds the harness and runs the two-process mpmc smokes: an exact
  64 MiB object on both tracks, a 64 MiB + 32-byte object, a 3,000,019-byte
  object with a 1,000,003-byte chunk (mid-document starts and a 10-byte tail), a
  one-chunk object, a three-chunk object, the matched-zero control smoke, the
  barrier and synchronized four-stream smokes, and the golden selftest.
- One Linux job also runs the Python runner on a one-rep four-stream mpmc cell,
  exercising the external barrier, per-stream result files, contract checks, and
  summarizer end to end.
- The harness checks exit status, completion counts, per-chunk timestamps, ack
  drain, and cleanup; there is no external JSON-schema check.
- The golden selftest also feeds split RESP and NATS lines through a socketpair
  into the bounded reader. It must not gate on throughput.
- macOS CI builds and tests the Rust iceoryx2 adapter (`cargo test`,
  `cargo fmt -- --check`) and runs a two-process odd-tail smoke (1,048,577 bytes
  at 1 MiB chunks) through the harness.
- The iceoryx2 worker runs `document_conformance` (the same golden aggregate as
  the C++/Python references) at startup, so a payload divergence fails the run.
- A separate Linux CI job starts Redis (distribution package) and pinned NATS
  2.15.3, runs an 8 MiB + 32-byte object through mpmc, Redis, and NATS, and then
  kills NATS during a 4 GiB transfer; the disconnect must produce a failed row.
- The published macOS pilot used Redis 7.4.5 and NATS 2.15.3; the CI versions
  are recorded in the job log and are not used for performance claims.
- A full four-adapter iceoryx2-plus-broker CI matrix does not exist yet.
- Missing comparators are recorded as skipped and excluded from the summary,
  never counted as an empty or zero result.
- Results and `.bench/` artifacts are gitignored and never committed.

### Sidecar cleanup

- Each attempt uses a unique channel name.
- The library unlinks the POSIX shm object when a channel is retired, but it
  leaves the per-channel `.live` and `.lock` sidecars.
- Offline inspection is `tools/clean_shm_sidecars.py`: it is audit-only, refuses
  `--apply`, and reports candidate pairs after checking the local POSIX object
  and active-holder locks.
- Automatic deletion is disabled because an absent name in this IPC namespace
  does not prove absence in another namespace sharing the anchor; removing the
  `.live` record would destroy the identity witness for that object.
- The runner's `--cleanup-sidecars` runs the audit after the summary. Never
  unlink a sidecar for an active channel.

## Pilot correction (2026-12-01)

The first pilot's mpmc, Redis, and NATS rows were dominated by a C++ payload
bug, not by the transport:

- `put_u64`/`get_u64` used byte-wise stores/loads. Wide `memcpy` stores are
  now used on little-endian hosts, with a portable byte-wise fallback.
- `document_fill_range` filled a 4096-byte scratch and copied it. C++ and Rust
  now write full records directly and zero only the unused tails.
- The iceoryx2 worker slept 50 us on an empty receive or credit wait while the
  mpmc worker spun. Both workers now use the same architecture pause hint and
  periodic liveness check.
- The array validator is branchless and four-way unrolled in both adapters.
- The iceoryx2 adapter zeroes a full loan before fill; the mpmc fill overwrites
  every payload byte and did not. The first transport comparison therefore put
  a full-chunk write on only one side. The corrected table uses `--prezero`,
  which adds a full-chunk zero to the mpmc side only.
- The C++ harness is `-O3`; the Rust release uses LTO. The direction of that
  asymmetry is unmeasured and is not described as LTO parity.
- Deadline renewal on every accepted contiguous ack was added in `ad9af96`.
  The earlier `b3f604c` core run predates it; `core-final` and the other cited
  rows include it.

- The first pilot's Redis/NATS, 8/16 MiB chunk, 4x1P1C, and server-cost rows
  were invalid: they were produced with the slow C++ client, and the 4x1P1C
  runs had independent start barriers.
- The iceoryx2 rows changed too (matched spin wait and direct document writes).
- The clean section above replaces those rows; no first-pilot row is used here.
- Matching an extra payload write does not by itself establish equal cost, and
  these measurements do not identify how much of any remaining difference is
  the queue.

## Earlier corrected pilot (historical; superseded by the clean run)

Host: macOS 27.2.1, Mac15,10, Apple M3 Max, Clang, iceoryx2 0.10.1, no hard
affinity or governor control. `document` kind unless noted, median of 11
interleaved measured runs (4/8 GiB: 3); the headline uses the matched-zero
control. These earlier medians are kept for history; the clean paired run
above supersedes them. They are not a published claim.

### Matched-zero control

Both adapters pay one full-chunk initialization before fill. Object track
GiB/s (full payload validation; compute-bound):

| Object  | 1 MiB chunk mpmc / iceoryx2 | 4 MiB chunk mpmc / iceoryx2 |
| ------- | --------------------------: | --------------------------: |
| 64 MiB  |                 4.20 / 4.17 |                 4.02 / 4.03 |
| 256 MiB |                 4.25 / 4.24 |                 4.16 / 4.16 |
| 1 GiB   |                 4.26 / 4.26 |                 4.13 / 4.16 |

Transport track GiB/s (geometry only):

| Object  | 1 MiB chunk mpmc / iceoryx2 | 4 MiB chunk mpmc / iceoryx2 |
| ------- | --------------------------: | --------------------------: |
| 64 MiB  |               12.64 / 13.17 |               12.74 / 13.08 |
| 256 MiB |               12.81 / 13.21 |               12.48 / 12.61 |
| 1 GiB   |               12.33 / 12.52 |               12.29 / 12.49 |

- In the six headline document 1P1C Transport rows, the iceoryx2 median is
  ahead in every row by roughly 1-4%.
- That is descriptive only: the track includes two payload generators and a
  full-chunk zero, so the difference is not attributable to the queue alone.
- The broader 8 GiB, array, and records rows have mixed sign; see below.
- Matched 64 MiB/4 MiB fill p50 was about 283 us (mpmc) and 281 us (iceoryx2);
  validate p50 was about 921 us for both.
- The Object rows differ by about 1% or less.
- These medians establish neither a material difference nor a raw-throughput
  lead.

### As-written adapter rows (historical)

The clean as-written 11-repetition run above supersedes this older 2-4%
estimate. It found a material 3.5-7.3% Transport advantage and one material
Object cell. The iceoryx2 adapter zeroes a full loan while the mpmc fill writes
every payload byte directly; a sound uninitialized-loan path on the iceoryx2
side could remove that extra write, so this is not evidence that the mpmc queue
is faster.

### Earlier large and sensitivity rows (historical)

The current 4/8 GiB and 8/16 MiB chunk rows are in the clean section above. The
earlier corrected pilot's 4/8 GiB medians (mpmc 4.23/4.05 object and 12.52/12.14
transport; iceoryx2 4.24/4.09 and 12.80/11.90) and its array/records medians are
kept only as history; they are superseded by the clean runs and are not used for
claims.

### Four streams

The synchronized four independent 1P1C result is in the clean section above.
Four concurrent harness invocations with independent start barriers are not a
synchronized makespan and are not reported; the earlier 4x1P1C numbers are not
usable.

The clean section above includes corrected Redis/NATS rows, 8/16 MiB chunk
sensitivity, server CPU/RSS, and the synchronized four-stream run. The earlier
pilot's broker and chunk rows are not used. The 4P4C competing pilot is deferred
and outside this matrix.

### What this supports

The published measurements predate the iceoryx2 0.11.0 dependency bump.

- The first pilot's 5-10% iceoryx2 lead did not survive the harness
  corrections.
- Under matched initialization the 11-repetition paired run finds one material
  Transport cell (1 GiB/4 MiB, -2.47%) and no material Object difference.
- The as-written adapter run finds a material mpmc Transport advantage of
  3.5-7.3% and one material Object cell (64 MiB/1 MiB, -2.30%), consistent with
  the extra iceoryx2 loan zero and two different payload generators, not a
  queue-only effect.
- The synchronized four-stream run ties on Object and mostly favors mpmc on
  Transport, with three-repetition medians and no interval.
- The differentiators remain the bounded MPMC interface (iceoryx2 0.11.0 has no
  competing-consumer mode; this harness does not exercise it), the verification
  story, and no broker.
- This benchmark is not evidence about contended MPMC performance.

## Claims boundary

- No universal "faster than Redis/NATS/iceoryx2" claim. Under matched
  initialization the 11-repetition paired run finds one material Transport cell
  (1 GiB/4 MiB, -2.47%) and no material Object difference on this host. The
  as-written adapter run finds a material mpmc Transport advantage of 3.5-7.3%
  and one material Object cell (64 MiB/1 MiB, -2.30%); the Transport difference
  is consistent with the full iceoryx2 loan zero plus generator differences, so
  it is not queue-only. The four-stream medians favor mpmc on Transport in five
  of six rows and are close on Object, with only three repetitions.
  A pinned-Linux, paired, counterbalanced rerun with confidence intervals is
  required before any material queue claim. A material difference requires a
  paired median of at least 2% and an interval excluding zero.
- Shared-memory rows and brokered socket rows are separate families.
- iceoryx2 has no competing-consumer result; the 4P4C pilot is deferred and
  outside this matrix.
- 4/8 GiB results use three repetitions and remain provisional.
- This harness does not test durability, remote networking, authentication,
  crash recovery, or exactly-once delivery.

## Residual risks and limitations

- All published rows here are macOS M3 Max pilot measurements with no CPU
  affinity, fixed frequency, or governor control. A pinned-Linux,
  counterbalanced run with confidence intervals is still required before a
  production performance claim.
- Timed rows require an otherwise idle host. The runner now refuses a second
  concurrent matrix, but it cannot detect unrelated load, thermal throttling,
  or a concurrent build started outside the runner.
- Linux CI builds and tests the Rust iceoryx2 adapter, runs the mpmc
  four-stream runner smoke, and runs a bounded Redis/NATS smoke plus a forced
  NATS disconnect. It does not run the full broker matrix, does not publish
  throughput, and does not combine iceoryx2 and brokers in one job. macOS CI
  runs the Rust adapter tests and an odd-tail harness smoke. Broker integration
  beyond that smoke remains an explicit external prerequisite.
- The 4/8 GiB and four-stream rows use three measured repetitions, so they
  have no 95% interval and are sensitivity evidence, not a ranking.
- Redis completion time is dominated by its adapter/server interaction; the
  cause was not isolated from the adapter's polling. Do not cite it as a
  Redis capability limit.
- Redis `maxmemory`/`maxmemory-policy` and NATS `max_pending` are operator
  settings that the harness cannot always verify. A run with unverified limits
  must be labeled accordingly.
- Sidecar cleanup is audit-only; `--apply` is refused because cross-namespace
  identity cannot be verified. Orphan sidecars can remain on a host after a
  killed run. Iceoryx2 services left by SIGKILL are not automatically removed.
  Both are lifecycle limitations of the surrounding system, not measured
  results.
- The four-stream mode measures four independent 1P1C streams. It does not
  exercise contended MPMC, and the 4P4C competing pilot is not implemented.
- Four-stream broker CPU/RSS are sampled per stream after the barrier; the
  intervals overlap and are not summed. Aggregate rows report `N/A` rather
  than inventing a total.
- Transport rows include payload generation, a full-chunk write, and (for
  iceoryx2) a full-loan zero. They are end-to-end adapter measurements, not
  queue-only measurements.
- The C++ harness is `-O3`; the Rust release uses LTO. The direction of that
  build asymmetry is unmeasured.

## Implemented sequence and remaining work

1. Implemented: credit/ack protocol, supervisor/readiness/deadline/cleanup,
   zero-copy socket I/O, shared frame/checksum, histogram, result schema, and a
   golden-wire test with an offset above 4 GiB.
2. Implemented: mpmc adapter and exact/odd-tail 64 MiB correctness smokes in
   normal CI.
3. Implemented: iceoryx2 adapter with the pool/buffer sizing and readiness
   preflight above.
4. Implemented: Redis and NATS adapters with scatter/gather I/O, bounded
   windows, and server RSS/CPU.
5. Implemented: matrix runner, plan reconciliation, summary, paired
   differences, synchronized four-stream mode (`--streams 4`), and clean
   four-adapter 1P1C, four-stream, 4/8 GiB, short-tail, and 8/16 MiB chunk runs.
6. Ran the clean matrix on the macOS development host. Redis/NATS server CPU
   and RSS are recorded; variance and resource limits are not yet verified on
   pinned Linux.
7. Remaining: add the common prefilled-template Transport control and the 4P4C
   competing-consumer pilot. The pilot is not silently implied by the
   four-independent-stream row.
8. Remaining: run a pinned Linux matrix with paired repetitions and confidence
   intervals before any universal claim.
