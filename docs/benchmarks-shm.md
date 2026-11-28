# Shared-memory channel benchmarks (descriptive)

Status: **descriptive**, not a release claim. The numbers below come from a
clean commit; the preregistered final gate (30 paired runs, block bootstrap,
Holm adjustment) has not been run.

- Protocol of record: `bench/shm/PROTOCOL.md`, SHA-256
  `03adcf459c27af2e39a5a5fd9f623d792758184b4178fa9b1cd3fa4fd5deeab1`.
- Result directory: `.bench/results/20261128T223458Z/` (untracked), with
  `manifest.txt`, `commands.txt`, per-run logs, `summary.csv`, and `summary.md`.
- Harness: `bench/shm/`, `bench/comparators/`, `tools/bench_shm.sh`.

## 1. Environment

| Item | Value |
|---|---|
| Machine | Apple M3 Max, 14 logical CPUs, 36 GiB, Mac15,10 |
| OS | macOS 27.2.1 (26B131), Darwin 27.2.0 |
| Compiler | Apple clang 21.0.0 (clang-2100.4.1.1) |
| Build | CMake 4.5.1, `-O3 -std=c++17`, LTO off |
| Worktree | `dev/shm-multiprocess`, clean commit `aa6496e` (`git_dirty=0`) |
| Rust | rustc 1.100.0 |
| iceoryx2 | 0.10.1 (`=0.10.1`, crate SHA-256 `caeb21ff…d60ed9`) |
| Redis | 7.4.5, build `ab259816`, tarball SHA-256 `00bb2805…65633bb` |
| NATS | nats-server 2.15.3, git `2a9066e`, tarball SHA-256 `a7e25e32…fe5f810` |

The runner was invoked as `tools/bench_shm.sh` with `REPS=7`, `WARMUP=2`,
`PILOT_REPS=5` (Redis/NATS). The C++ harness uses
`clock_gettime(CLOCK_MONOTONIC)`; Rust comparators use `std::time::Instant`.

## 2. Method

- One orchestrator process forks/execs one process per participant. Each
  participant connects to the named channel itself. Throughput runs use
  `P + C` participant processes; latency uses two.
- Every message contains a 16-byte `(sequence, producer, tag)` header and a
  deterministic body. Consumers compare every body byte and set a
  per-producer sequence bit. The parent ORs consumer bitmaps and requires
  every sequence exactly once. Any loss, duplicate, corruption, timeout, or
  nonzero worker exit fails the run and is recorded, not replaced.
- Throughput counts a fixed number of messages after warmup. Latency is
  closed-loop ping-pong over two unidirectional channels, reported as
  half-RTT. The serial endpoint uses batch 1 and times the whole run; the
  batched endpoint is a pipelined sensitivity, not a better latency.
- `mpmc_shm` slots: 4096 for 64 B and 4 KiB, 256 for 1 MiB. iceoryx2
  subscriber buffer: matching 4096 and 256. Every contender writes and
  verifies the payload body.
- macOS placement is best-effort `QOS_CLASS_USER_INTERACTIVE`; there is no
  affinity on Apple Silicon. Linux would use `sched_setaffinity`. Each JSON
  record carries the participant process count (2 for 1P1C, 8 for 4P4C, plus
  the orchestrator) and the placement string; the worker logs repeat it.
- Redis uses `LPUSH`/`BRPOP` (with pipelined `RPOP` while data is available)
  over a Unix socket; persistence is disabled. NATS uses core NATS with a
  queue group over loopback TCP and `max_payload: 8388608`. Both bound
  in-flight messages (Redis `LLEN` window; NATS shared publish/receive
  counters) so broker memory does not grow without bound.

## 3. Results

Descriptive medians of 7 measured runs after 2 warmups (5 warmups for the
brokers). Brackets are min–max. The protocol's verdict labels are not used
for these descriptive rows; only the paired gate can assign them.

### 3.1 `mpmc_shm` throughput (per-byte verified)

| Topology | Payload | Median | Min–max | GiB/s | ns/msg |
|---|---|---|---|---|---|
| 1P1C | 64 B | 8.943 M msg/s | 8.699–8.986 M | 0.53 | 111.8 |
| 1P1C | 4 KiB | 4.429 M msg/s | 4.264–4.462 M | 16.90 | 225.8 |
| 1P1C | 1 MiB | 45.7 k msg/s | 45.0–45.9 k | 44.65 | 21 872 |
| 4P4C | 64 B | 4.271 M msg/s | 4.243–4.409 M | 0.25 | 234.2 |
| 4P4C | 4 KiB | 3.951 M msg/s | 3.852–3.993 M | 15.07 | 253.1 |
| 4P4C | 1 MiB | 68.1 k msg/s | 60.1–77.8 k | 66.46 | 14 694 |
| 1P1C control plane | 0 B | 8.666 M msg/s | 8.409–8.736 M | 0 | 115.4 |
| 4P4C control plane | 0 B | 4.379 M msg/s | 4.340–4.465 M | 0 | 228.4 |

Descriptor-only ablation (header written, body not touched; **not** credited
with delivered bytes):

| Topology | Payload | Median | Min–max |
|---|---|---|---|
| 1P1C | 64 B | 8.831 M msg/s | 8.641–8.956 M |
| 1P1C | 4 KiB | 8.879 M msg/s | 8.644–9.038 M |
| 1P1C | 1 MiB | 8.596 M msg/s | 8.544–8.655 M |

The 4 KiB full-versus-descriptor gap (4.43 vs 8.88 M msg/s) is the cost of
writing and checking 4 KiB per message, not a queue-path improvement. The
1 MiB descriptor row is not a throughput claim: no payload bytes moved.

### 3.2 `mpmc_shm` closed-loop latency

| Payload | Serial (batch 1) | Min–max | Batched | Min–max |
|---|---|---|---|---|
| 64 B | 240.9 ns half-RTT | 225.8–256.6 | 86.4 ns (batch 32) | 85.6–94.1 |
| 4 KiB | 475.8 ns | 470.0–501.8 | 185.8 ns (batch 32) | 184.2–186.6 |
| 1 MiB | 35 665.8 ns | 35 402.5–35 731.5 | 23 266.6 ns (batch 4) | 23 245.1–23 822.9 |

The batched column is pipelined: it amortizes several messages per round trip
and is expected to be lower. The serial column is the latency endpoint. On
this macOS, `clock_gettime` steps by 1000 ns, so per-batch 64 B samples are
mostly 0 or 1000 ns; only the whole-run aggregate is meaningful.

### 3.3 iceoryx2 0.10.1 (1P1C only)

| Endpoint | Payload | iceoryx2 | `mpmc_shm` | Ratio (mpmc/iox) |
|---|---|---|---|---|
| Throughput | 64 B | 6.908 M msg/s (6.488–7.249) | 8.943 M | 1.29× |
| Throughput | 4 KiB | 3.323 M msg/s (3.099–3.534) | 4.429 M | 1.33× |
| Throughput | 1 MiB | 45.1 k msg/s (44.1–45.3) | 45.7 k | 1.01× |
| Latency | 64 B | 253.4 ns (245.0–262.2) | 240.9 ns | 0.95× |
| Latency | 4 KiB | 527.1 ns (506.9–547.0) | 475.8 ns | 0.90× |
| Latency | 1 MiB | 35 229.6 ns (34 680.7–36 286.3) | 35 665.8 ns | 1.01× |

iceoryx2 is a loan-based pub/sub fan-out API; at 1P1C it is effectively one
publisher and one subscriber. It has no competing-consumer 4P4C mode, so no
4P4C row exists. The latency comparison is depth-mismatched: `mpmc_shm` uses
64 slots and verifies every payload byte on receipt, while the iceoryx2
comparator uses subscriber buffers of 8 (64 B, 4 KiB) or 4 (1 MiB) and
verifies in place through the loan. These are descriptive point estimates,
not the preregistered paired gate; do not read the ratio column as a verdict.
The 1 MiB throughput difference and the latency differences are within the
declared margins. The 4 KiB latency point estimate is 9.7% faster, just under
the 10% win margin; 64 B is 4.9% faster.

### 3.4 Redis and NATS (separate broker family, no comparative verdict)

| Broker | Topology | 64 B | 4 KiB | 1 MiB |
|---|---|---|---|---|
| Redis 7.4.5 | 1P1C | 500.1 k msg/s | 15.9 k msg/s (0.06 GiB/s) | 72 msg/s (0.07 GiB/s) |
| Redis 7.4.5 | 4P4C | 946.0 k msg/s | 67.4 k msg/s (0.26 GiB/s) | 288 msg/s (0.28 GiB/s) |
| NATS 2.15.3 | 1P1C | 716.4 k msg/s | 527.6 k msg/s (2.01 GiB/s) | 3.6 k msg/s (3.54 GiB/s) |
| NATS 2.15.3 | 4P4C | 2.979 M msg/s | 359.1 k msg/s (1.37 GiB/s) | 2.6 k msg/s (2.50 GiB/s) |

These cross a socket and a broker thread and have different delivery
semantics. They are reported for context only; the summary labels them
`separate (broker; no verdict)`. A single Redis Unix-socket connection tops
out near 80 MB/s on this machine, which explains the 4 KiB and 1 MiB rows;
`redis-benchmark -c 1 -P 256` shows the same ceiling. NATS 4P4C benefits from
parallel subscribers at 64 B but is slower than 1P1C at 4 KiB in this pilot
(slow-consumer/queue-group scheduling); it is not a like-for-like MPMC
comparator.

### 3.5 In-process kernel ablation

| Topology | Median | Min–max |
|---|---|---|
| 1P1C | 113.669 M transfer/s | 87.104–116.509 M |
| 4P4C | 4.846 M transfer/s | 4.730–5.099 M |

The kernel is the same Lean-checked queue with threads, no shared-memory
object, no descriptor copy, and no payload. The 1P1C floor is ~8.8 ns per
transfer; the 4P4C floor is ~206 ns because of CAS contention. This is an
ablation, not a competitor.

## 4. Descriptive comparison

These are descriptive point estimates from 7 runs; none is a confidence-bounded
verdict. The protocol's paired, failure-gated, multiplicity-adjusted 30-pair
gate remains open.

- **1P1C throughput vs iceoryx2 0.10.1**: 1.29× at 64 B, 1.33× at 4 KiB, and
  1.01× at 1 MiB.
- **1P1C latency vs iceoryx2 0.10.1**: 4.9% lower at 64 B, 9.7% lower at
  4 KiB, and ~1% higher at 1 MiB. The earlier run's 4 KiB latency direction
  was not stable; host load affects it.
- **Redis/NATS**: different semantics and a broker thread; listed separately
  for context, with no comparative verdict. `mpmc_shm` throughput at 64 B is
  ~12× NATS 1P1C and ~18× Redis 1P1C; at 4 KiB it is ~8× NATS and ~279×
  Redis.
- **4P4C**: no shared-memory competitor. The broker 4P4C rows are separate
  and are not used to claim an MPMC result.

## 5. Caveats and threats to validity

1. **Clean source, shared host.** The final run used clean commit `aa6496e`
   (`git_dirty=0`). The host was not otherwise idle; the kernel ablation's
   minimum (87.1 M/s) versus median (113.7 M/s) shows load variation. Each
   implementation was run in the same session and the medians are reported
   with min–max.
2. **Apple timer.** `clock_gettime(CLOCK_MONOTONIC)` reports 1 µs steps on
   this machine, not the 41.7 ns hardware timebase. Serial half-RTT uses a
   whole-run elapsed time; per-batch 64 B samples are quantized. Batched
   latency is a pipelined sensitivity, not a latency improvement.
3. **Working sets are matched approximately.** Slots and iceoryx2 buffers are
   both 4096 (64 B/4 KiB) and 256 (1 MiB), but allocator layout, page faults,
   and discovery differ. Cache residency was not measured.
4. **Different APIs.** iceoryx2 is loan-based pub/sub, not MPMC. Redis/NATS are
   brokers. A win over a broker is not evidence about shared-memory systems.
5. **No CPU accounting.** CPU-seconds per message, broker/driver CPU, and
   full placement distributions were not captured. Only participant count and
   QoS/affinity text are recorded.
6. **Redis semantics.** Consumers use pipelined `RPOP` while the list has data
   and `BRPOP` when it is empty. This is FIFO `LPUSH`/`RPOP`/`BRPOP`; it is
   not a single blocking `BRPOP` per message. The pipeline is what pushes a
   single connection above its unpipelined round-trip rate.
7. **NATS semantics.** Core NATS is at-most-once and has no queue-depth
   signal; the shared counter is an application-level in-flight bound. The
   completion condition and slow-consumer behavior differ from MPMC.
8. **macOS only.** No native Linux hardware result is claimed. The harness is
   portable (guarded affinity/QoS, POSIX sockets, no macOS-only APIs in the hot
   path) and is intended for a Linux native rerun.

## 6. What remains for the final gate

- Rebuild from a clean, reviewed commit; keep `src/` unchanged during the run.
- 7 warmup + 30 measured paired runs per endpoint, alternating implementations,
  on an otherwise idle machine; block bootstrap on paired ratios with Holm
  adjustment.
- Record CPU-seconds, process placement distribution, resident bytes, and
  cache residency; sweep pool sizes at fixed in-flight depth.
- Run the Linux native matrix (or document that only QEMU/HVF was available
  and do not present it as bare metal).
- Decide whether to include Aeron IPC; if included, add it before the final
  protocol hash and to the Holm family.
- Recompute the protocol hash and record it in the manifest before the final
  run; keep the pilot as historical data, not as a release claim.

## 7. Reproduce

```sh
REPS=7 WARMUP=2 PILOT_REPS=5 tools/bench_shm.sh
# or, for the final-gate size:
REPS=30 WARMUP=7 PILOT_REPS=30 tools/bench_shm.sh
```

The runner builds everything under `.bench/`, starts Redis on a private Unix
socket and NATS on a free loopback port, writes a manifest and raw logs, and
kills both on exit. No sudo, system package, or non-loopback listener is used.
