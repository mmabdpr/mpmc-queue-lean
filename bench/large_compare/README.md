# Large-object comparison benchmark

Design and implementation notes for comparing a streamed large object across
`mpmc_shm`, iceoryx2, Redis, and NATS. This is a separate harness from the
small-message comparators. It does not change the channel ABI or claim that
one transport is universally faster.

## Status

Stages 1-5 are implemented on `dev/large-compare-impl`: the shared frame,
document payload, control region, supervisor, mpmc/iceoryx2/Redis/NATS
adapters, golden selftest, the exact/odd-tail/boundary/one-chunk/three-chunk
smokes, and the matrix runner plus summary. The 64 MiB-8 GiB 1P1C pilot and
the 4x1P1C scaling pilot have run on the macOS development host. A harness
correction (wide payload stores, direct document writes, matched spin waits,
and thin-LTO parity) invalidated the first pilot's mpmc/Redis/NATS rows; the
corrected mpmc-versus-iceoryx2 rows are below, and the broker, 8/16 MiB, and
server-cost rows are withdrawn pending a rerun. The 4P4C competing pilot is
not implemented; the runner does not yet orchestrate 4x1P1C (the pilot used
four concurrent `large_compare run` invocations).

## What is compared

A logical object is split into fixed-size chunks. A producer sends every
chunk; a consumer validates the chunks, updates a cumulative hash, and
signals completion only after the final required chunk. The object is never
materialized.

Two tracks use the same chunk envelope and admission window:

| Track | Payload validation | Purpose |
|---|---|---|
| Transport | Header and chunk geometry only; checksum omitted | Isolate the transport and framing cost |
| Object | Full payload check plus cumulative checksum | Headline end-to-end result |

Both tracks write every payload byte on the producer and read/touch every
payload byte on the consumer. The Transport track uses the same v1 header
with a zero checksum and geometry checks; the Object track enables the
cumulative checksum and payload validation. The difference is validation
under that configuration, not an isolated checksum cost. The unordered
competing pilot uses a separately labeled per-chunk-checksum protocol.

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

| Object | Chunk sizes | Implementations |
|---|---:|---|
| 64 MiB | 1 MiB, 4 MiB | mpmc, iceoryx2, Redis, NATS |
| 256 MiB | 1 MiB, 4 MiB | mpmc, iceoryx2, Redis, NATS |
| 1 GiB | 1 MiB, 4 MiB | mpmc, iceoryx2, Redis, NATS |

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

| Object | Chunk | Scope |
|---|---:|---|
| 256 MiB | 8 MiB | mpmc, iceoryx2, Redis; NATS with `max_payload >= 8 MiB + 64`, labeled tuned |
| 256 MiB | 16 MiB | mpmc, iceoryx2, Redis; NATS only with a raised, labeled limit |

NATS' stock `max_payload` is 1 MiB, so every NATS row uses a raised limit. The
pilot used 16 MiB for 1/4/8 MiB chunks and 32 MiB for the 16 MiB chunk. A
framed chunk must satisfy `chunk + 64 <= max_payload`. Label every tuned NATS
row with its limit; do not present it as stock NATS.

### Four independent streams

| Object per stream | Chunk | Implementations |
|---|---:|---|
| 64 MiB | 1 MiB, 4 MiB | mpmc, iceoryx2 (partitioned), Redis, NATS |
| 256 MiB | 1 MiB, 4 MiB | mpmc, iceoryx2 (partitioned), Redis, NATS |
| 1 GiB | 1 MiB, 4 MiB | mpmc, iceoryx2 (partitioned), Redis, NATS |

This is four independent 1P1C streams, one per pair, aggregating four objects.
It measures scaling of dedicated channels/services/queues, not competing
consumption. iceoryx2 is labeled `partitioned 4×1P1C`; it is not MPMC.

A separate 4P4C competing-consumer pilot is limited to mpmc, Redis, and NATS.
It uses one object per stream, four producers with disjoint offset ranges,
per-chunk checksums, and a completeness bitmap. It does not use a cumulative
ordered hash or an object-sized reassembly buffer. The shared credit pool and
completion bitmap live in shared memory; the credit pool is not broker
memory. Do not compare that row with iceoryx2.

### 4 GiB and 8 GiB

| Object | Chunk | Topology | Scope |
|---|---:|---|---|
| 4 GiB | 4 MiB | 1P1C | mpmc, iceoryx2, Redis, NATS; mpmc mapping preflight, NATS payload check, Redis/iceoryx2 configured preconditions |
| 8 GiB | 4 MiB | 1P1C | mpmc, iceoryx2, Redis, NATS; mpmc mapping preflight, NATS payload check, Redis/iceoryx2 configured preconditions |

These are manual stress rows, not a different algorithmic matrix. One ordered
stream per pair streams into a validation-only consumer or a preallocated,
pre-touched chunk-sized scratch buffer. Do not allocate an object-sized
buffer. Do not add 4P4C or every chunk-size cross product at these sizes.
Redis and NATS are included only when their list/pending memory is bounded by
the same chunk window. The operator must configure Redis `maxmemory` above the
window and NATS `max_pending` above the admitted data; the runner records the
endpoint configuration but does not probe broker memory. A skipped run is
recorded with a reason; it is not silently omitted. Three measured repetitions; never drop a failed run.
The wire index/count are 32-bit, so an 8 GiB object at 1 MiB chunks is 8192
chunks. Add one 4 GiB + 32-byte tail pilot at 4 MiB chunks as a correctness
case, not a headline row. Cap wall time per row and stop with a failed result
on timeout.

## Fairness rules

- **Same object and chunk bytes.** The producer generates the same document
  stream for every implementation; the consumer validates it. The document
  generator writes every byte from `(stream_id, global offset)`; the Transport
  track still writes and reads every byte.
- **Same wait and build policy.** Both workers spin on an empty transport with
  the same periodic liveness check. The C++ harness uses thin LTO to match the
  Rust release profile, and both payload kernels use wide stores and direct
  full-record writes. The iceoryx2 safe-loan path zeroes a new loan before the
  fill; that cost is reported in its send-call time, while the mpmc fill writes
  every payload byte directly. This is an adapter API cost, not a hidden
  transport advantage.
- **Same in-flight budget.** Use a chunk-count window, not a byte count:
  `W = min(8, max(2, chunk_count / 4))`, identical for every implementation
  at a given object/chunk size. At 1 GiB/4 MiB, W=8; at 64 MiB/4 MiB, W=4.
  For the four-stream rows the window is per stream and the aggregate is 4W.
  `mpmc_shm` uses `max(2, nextpow2(W + 1))` slots as its physical ring; the
  credit count remains W. Record both. A one-chunk object therefore uses two
  slots and W=1. For NATS, set `max_pending` above
  `W * (chunk + 64)`; for Redis, size `maxmemory` above the window and record
  the actual memory. Acquire credits before reserve/stage/send and return
  them only after validation and release.
- **Separate transport families.** mpmc and iceoryx2 are shared-memory
  transports; Redis and NATS are loopback broker/socket transports. Never
  merge them into one ranking.
- **Same process model.** One producer process and one consumer process per
  stream. Start timing only after both are ready. Exclude process startup,
  connection setup, and scratch allocation. The producer payload fill is
  reported separately; it is not hidden inside a send-call label.
- **Record server cost.** Redis/NATS broker CPU and RSS are part of the
  result, not hidden from the client measurement. Adapter endpoint
  configuration is recorded in each row; socket buffers, broker versions, and
  `used_memory_peak` are not yet recorded automatically.
- **No silent drops.** iceoryx2 history/overflow off; NATS slow-consumer
  failures reported; Redis list bounded; every run must end with all required
  chunks validated exactly once.
- **No object allocation.** A consumer may validate and discard, or write to a
  preallocated pre-touched destination at `offset`. Reassembly is out of scope.
- **No cross-machine comparison.** Record CPU, OS, compiler, affinity,
  governor, page-cache policy, and broker versions. Published claims require
  pinned Linux hardware; the macOS development host is a pilot only.
- **No hidden payload copies.** Redis and NATS adapters use scatter/gather
  sends and preallocated receive buffers; payload bytes are not copied into a
  per-message string. Command prefixes and line buffers are small. The
  unavoidable kernel socket copy is counted.
- **Payload-bound interpretation.** The Object track includes generation,
  hashing, and full validation; the send call is below 1% of its time at
  4 MiB chunks. Do not rank transports from Object-track differences smaller
  than the reported fill/validation uncertainty. The Transport track is the
  queue comparison, but it still includes the payload generator; fill time is
  reported per row. A common prefilled-template copy control is planned, not
  yet a headline row.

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
  --kinds document --tracks object,transport --reps 5 --warmup 1
```

`--large` adds 4 GiB and 8 GiB rows. The runner creates a UTC artifact
directory with `env.json`, `manifest.txt`, `commands.txt`, `results.jsonl`,
`summary.csv`, `summary.md`, `logs/`, `runs/` (per-run config, stats, and
sample files), and the per-row harness JSONL. Redis and NATS endpoints are external; the runner records skips when an
endpoint is absent. Explicit `--redis-data-key`, `--redis-ack-key`,
`--nats-subject`, `--nats-ack-subject`, `--iceoryx-service`, and
`--iceoryx-ack-service` values are prefixes; the attempt nonce is appended.
Redis must use `maxmemory-policy noeviction` with
`maxmemory` above the window. NATS must advertise `max_payload >= chunk + 64`
and `max_pending` above the admitted window. iceoryx2 is built by the runner.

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

### iceoryx2 0.10.1

- Loan/write/send and receive/validate/release.
- Set `initial_max_slice_len = chunk + 64`, publisher outstanding loans
  >= W + 1, `subscriber_max_buffer_size` >= W, and at least one borrowed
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
- Redis is single-threaded and broker-bound; label it as a brokered socket
  baseline. Record broker CPU and RSS.

### NATS 2.15.3

- Core NATS over loopback TCP; one subscriber for 1P1C; queue group only for
  the competing pilot. Use scatter/gather sends and a bounded line/read buffer;
  no per-message `std::string`.
- Confirm the subscription before timing; wait for a flush/ready handshake.
- Enforce `chunk + 64 <= max_payload`. The pilot used 16 MiB for 1/4/8 MiB
  chunks and 32 MiB for the 16 MiB chunk; stock NATS is 1 MiB. Label the
  raised limit in every row.
- Set `max_pending` above admitted data plus framing headroom, not just
  `W * (chunk + 64)`. Service publisher `PING` and `-ERR` messages during long
  runs; treat any slow-consumer disconnect or drop as a failed run. Record
  server CPU/RSS and the advertised payload/pending limits.

## Metrics

Per run, emit raw JSONL plus a summary:

- Object completion wall time and body GiB/s.
- Steady-state chunk GiB/s from consumer completions, excluding first/last
  window; report `N/A` when fewer than two interior windows remain.
- Per-chunk submit-to-receive and submit-to-validated latency with explicit
  per-adapter boundaries. Report fill, hash, send-call, receive-call, and
  validation time separately. Reserve is not the same operation across
  systems. Use a bounded histogram; report p99 only with at least 1,000
  samples, otherwise report max.
- Send-call, validation, and checksum time.
- Producer and consumer total CPU time; CPU-seconds per GiB.
- Not yet implemented: credit-stall count/time, steady-state chunk GiB/s,
  user/system CPU split, server version/`maxmemory`/`used_memory_peak`
  recording, 4x1P1C orchestration, the 4P4C competing pilot, and targeted
  iceoryx2 dead-node cleanup after a SIGKILL.
- Peak RSS for each client and each broker; report them separately.
- Failure count and reason; a failed run is never replaced or silently
  retried.
- Configuration: object size, chunk size, header bytes, window, slots,
  successful completion and byte counts, adapter endpoint configuration
  (mpmc geometry, Redis socket/keys, NATS subject/max_payload, iceoryx2 service
  names), CPU affinity, and first-touch policy.
- Per-row `pass`/`fail`/`skip` with a reason and unique run id. Preserve raw
  rows and logs for failures.

Warmup: each worker first runs a small endpoint pre-touch transfer of
`2 * slots` chunks on the same endpoint. It is setup, not a result row. A
separate `--warmup N` full-object row may also run; failed warmups fail the
command. Do not discard the first 10% of a measured object because that changes
the completion-time metric. Measure from the supervisor's common monotonic
ready barrier through the consumer's final validation and release; report the
final ack drain separately. Report four-stream makespan separately from
per-object completion. When a histogram has fewer than 1,000 observations, the
p99 field is the maximum; use the explicit `*_max_ns` fields.
Measured repetitions: 5 for 64 MiB–1 GiB, 3 for 4/8 GiB. The matrix runner
interleaves adapters per object/chunk/track row; repetitions stay within one
run. Report the median, min, and max of per-run wall time, then
derive GiB/s from those times. Do not average per-run GiB/s. A bootstrap 95%
interval of the median may be reported only with at least 11 measured runs;
otherwise label the result provisional.

## Artifacts and CI

`bench/large_compare` produces:

```text
<UTC timestamp>/
  env.json
  manifest.txt
  commands.txt
  results.jsonl
  summary.csv
  summary.md
  logs/
  runs/
```

CI builds the harness and runs the two-process mpmc smokes: an exact 64 MiB
object on both tracks, a 64 MiB + 32-byte object, a 3,000,019-byte object with
a 1,000,003-byte chunk (mid-document starts and a 10-byte tail), a one-chunk
object, a three-chunk object, and the golden selftest. The harness checks exit
status, completion counts, per-chunk timestamps, ack drain, and cleanup; there
is no external JSON-schema check. The golden selftest also feeds split RESP
and NATS lines through a socketpair into the bounded reader. It must not gate
on throughput.
iceoryx2, Redis, and NATS are not built or run in normal CI; the matrix runner
builds iceoryx2 and expects external broker endpoints. No scheduled all-adapter
job exists yet. Missing comparators are recorded as skipped, never as an empty
or zero result. Results and `.bench/` artifacts are gitignored and never
committed.

## Pilot correction (2026-12-01)

The first pilot's mpmc, Redis, and NATS rows were dominated by a C++ payload
bug, not by the transport:

- `put_u64`/`get_u64` used byte-wise stores/loads. Wide `memcpy` stores are
  now used on little-endian hosts, with a portable byte-wise fallback.
- `document_fill_range` filled a 4096-byte scratch and copied it. C++ and Rust
  now write full records directly and zero only the unused tails.
- The iceoryx2 worker slept 50 us on an empty receive or credit wait while the
  mpmc worker spun. Both workers now spin with the same periodic liveness and
  deadline check.
- The array validator is branchless and four-way unrolled in both adapters.
- The C++ harness builds with thin LTO, matching the Rust release profile.

The first pilot's Redis/NATS, 8/16 MiB chunk, 4x1P1C, and server-cost rows are
withdrawn: they were produced with the slow C++ client and are not comparable
with the corrected rows. The iceoryx2 rows changed too (matched spin wait and
direct document writes), so no first-pilot row is directly comparable. The
reported iceoryx2-versus-mpmc gap was mostly the harness, not the queue.

## Corrected pilot (provisional)

Host: macOS 27.2.1, Mac15,10, Apple M3 Max, Clang, iceoryx2 0.10.1, no hard
affinity or governor control. `document` kind, 4 MiB chunks unless noted,
median of 11 measured runs (4/8 GiB: 3; 4x1P1C: 5 groups). Provisional; not a
published claim.

### One object, one producer, one consumer

Object track GiB/s (full payload validation; compute-bound):

| Object | 1 MiB chunk mpmc / iceoryx2 | 4 MiB chunk mpmc / iceoryx2 |
|---|---:|---:|
| 64 MiB | 4.21 / 4.19 | 4.03 / 4.03 |
| 256 MiB | 4.26 / 4.25 | 4.18 / 4.16 |
| 1 GiB | 4.26 / 4.24 | 4.15 / 4.09 |

Transport track GiB/s (geometry only; the queue comparison):

| Object | 1 MiB chunk mpmc / iceoryx2 | 4 MiB chunk mpmc / iceoryx2 |
|---|---:|---:|
| 64 MiB | 13.42 / 13.14 | 13.58 / 13.11 |
| 256 MiB | 13.40 / 13.02 | 13.05 / 12.59 |
| 1 GiB | 12.97 / 12.53 | 13.03 / 12.54 |

The Object track spends most of its time generating, hashing, and validating
the payload; the send call is well under 1% of it. Its mpmc-versus-iceoryx2
differences are within about 0.5% and are ties at this precision. The
Transport track is the queue comparison and mpmc is 2-4% faster in every row
above. A separate 31-repetition 64 MiB/4 MiB object run measured mpmc
15.506 ms and iceoryx2 15.458 ms (0.3% apart); do not read a transport ranking
from that row.

### Large objects and four streams

4/8 GiB, 4 MiB chunks, 3 repetitions, object / transport GiB/s:

| Object | mpmc | iceoryx2 |
|---|---:|---:|
| 4 GiB | 4.18 / 13.03 | 4.17 / 12.56 |
| 8 GiB | 4.06 / 13.01 | 4.04 / 12.57 |

Four independent 1P1C streams, 64 MiB each, 4 MiB chunks, five groups:
aggregate `4 * 64 MiB / makespan` was mpmc 14.78 GiB/s versus iceoryx2 14.68
GiB/s on the Object track, and mpmc 46.90 GiB/s versus iceoryx2 42.16 GiB/s on
the Transport track. This is dedicated-stream scaling, not competing
consumption.

### Sensitivity rows

64 MiB, 4 MiB chunks, object / transport GiB/s:

| Kind | mpmc | iceoryx2 |
|---|---:|---:|
| array | 5.68 / 37.9 | 5.65 / 32.8 |
| records | 5.82 / 49.6 | 5.81 / 41.0 |

Redis and NATS are not in this corrected table. Their first-pilot rows were
withdrawn because the C++ client shared the payload bug; rerun them with the
corrected harness before publishing a broker comparison. The 8/16 MiB chunk
sensitivity rows and the Redis/NATS server-cost numbers are withdrawn for the
same reason. The 4P4C competing pilot remains unimplemented.

**What this supports.** On this host/version/configuration, no tested
mpmc-versus-iceoryx2 row is materially slower. The transport path is 2-4%
faster for 1P1C and 11% faster for four independent streams; the Object-track
rows are ties because full document validation dominates. These are
provisional macOS numbers; a pinned Linux run with paired repetitions and
confidence intervals is required before a universal claim.

## Claims boundary

- No universal "faster than Redis/NATS/iceoryx2" claim. On the corrected
  macOS pilot, mpmc is ahead or tied against iceoryx2 in every tested row; the
  transport path is faster, while the compute-bound Object rows are ties
  within about 0.5%. Redis/NATS rows are withdrawn pending a rerun. Pinned
  Linux with paired repetitions and confidence intervals is required before a
  published claim.
- Shared-memory rows and brokered socket rows are separate families.
- iceoryx2 has no competing-consumer result; the 4P4C pilot is not
  implemented yet.
- 4/8 GiB results use three repetitions and remain provisional.
- This harness does not test durability, remote networking, authentication,
  crash recovery, or exactly-once delivery.

## Implementation order

1. Define the credit/ack protocol, supervisor/readiness/deadline/cleanup,
   zero-copy socket I/O, shared frame/checksum, histogram, and result schema;
   add a golden-wire test with an offset above 4 GiB.
2. Add the mpmc adapter and exact/odd-tail 64 MiB correctness smokes in normal
   CI.
3. Add the iceoryx2 adapter with the pool/buffer sizing and readiness
   preflight above.
4. Add Redis and NATS adapters with scatter/gather I/O, bounded windows, and
   server RSS/CPU.
5. Add the orchestrator, matrix runner, summary, and manifest.
6. Run a pilot; verify variance, credit-return behavior, and resource limits
   before publishing any comparison.
7. Rerun the withdrawn Redis/NATS, 8/16 MiB, and server-cost rows with the
   corrected client; add the common prefilled-template Transport control.
8. Run a pinned Linux matrix with paired repetitions and confidence intervals
   before a universal claim.
