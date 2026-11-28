# Shared-memory channel benchmarks (descriptive)

Status: **descriptive**, not a release claim. The numbers below come from a
clean commit; the preregistered final gate (30 paired runs, block bootstrap,
Holm adjustment) has not been run.

- Protocol of record: `bench/shm/PROTOCOL.md`, SHA-256
  `03adcf459c27af2e39a5a5fd9f623d792758184b4178fa9b1cd3fa4fd5deeab1`.
- Result directory: `.bench/results/20261128T215821Z/` (untracked), with
  `manifest.txt`, `commands.txt`, per-run logs, `summary.csv`, and `summary.md`.
- Harness: `bench/shm/`, `bench/comparators/`, `tools/bench_shm.sh`.

## 1. Environment

| Item | Value |
|---|---|
| Machine | Apple M3 Max, 14 logical CPUs, 36 GiB, Mac15,10 |
| OS | macOS 27.2.1 (26B131), Darwin 27.2.0 |
| Compiler | Apple clang 21.0.0 (clang-2100.4.1.1) |
| Build | CMake 4.5.1, `-O3 -std=c++17`, LTO off |
| Worktree | `dev/shm-multiprocess`, clean commit `1cc1ee8` (`git_dirty=0`) |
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
brokers). Brackets are min–max. The labels "win"/"non-inferior" below use the
protocol's point-estimate order; they are **not** a preregistered statistical
verdict.

### 3.1 `mpmc_shm` throughput (per-byte verified)

| Topology | Payload | Median | Min–max | GiB/s | ns/msg |
|---|---|---|---|---|---|
| 1P1C | 64 B | 8.930 M msg/s | 8.916–9.050 M | 0.53 | 112.0 |
| 1P1C | 4 KiB | 4.448 M msg/s | 4.223–4.512 M | 16.97 | 224.8 |
| 1P1C | 1 MiB | 46.1 k msg/s | 45.9–46.4 k | 45.05 | 21 679 |
| 4P4C | 64 B | 4.280 M msg/s | 4.211–4.364 M | 0.26 | 233.6 |
| 4P4C | 4 KiB | 4.040 M msg/s | 3.688–4.086 M | 15.41 | 247.5 |
| 4P4C | 1 MiB | 60.6 k msg/s | 55.5–77.4 k | 59.22 | 16 492 |
| 1P1C control plane | 0 B | 8.773 M msg/s | 8.673–8.811 M | 0 | 114.0 |
| 4P4C control plane | 0 B | 4.351 M msg/s | 4.314–4.434 M | 0 | 229.8 |

Descriptor-only ablation (header written, body not touched; **not** credited
with delivered bytes):

| Topology | Payload | Median | Min–max |
|---|---|---|---|
| 1P1C | 64 B | 8.996 M msg/s | 8.871–9.076 M |
| 1P1C | 4 KiB | 8.998 M msg/s | 8.968–9.006 M |
| 1P1C | 1 MiB | 8.605 M msg/s | 8.518–8.676 M |

The 4 KiB full-versus-descriptor gap (4.45 vs 9.00 M msg/s) is the cost of
writing and checking 4 KiB per message, not a queue-path improvement. The
1 MiB descriptor row is not a throughput claim: no payload bytes moved.

### 3.2 `mpmc_shm` closed-loop latency

| Payload | Serial (batch 1) | Min–max | Batched | Min–max |
|---|---|---|---|---|
| 64 B | 226.8 ns half-RTT | 226.2–228.1 | 85.8 ns (batch 32) | 85.6–86.1 |
| 4 KiB | 462.1 ns | 458.3–501.9 | 183.5 ns (batch 32) | 182.5–185.1 |
| 1 MiB | 35 069.5 ns | 34 933.8–35 250.2 | 23 181 ns (batch 4) | 23 097–23 746 |

The batched column is pipelined: it amortizes several messages per round trip
and is expected to be lower. The serial column is the latency endpoint. On
this macOS, `clock_gettime` steps by 1000 ns, so per-batch 64 B samples are
mostly 0 or 1000 ns; only the whole-run aggregate is meaningful.

### 3.3 iceoryx2 0.10.1 (1P1C only)

| Endpoint | Payload | iceoryx2 | `mpmc_shm` | Ratio (mpmc/iox) | Point estimate |
|---|---|---|---|---|---|
| Throughput | 64 B | 7.019 M msg/s (5.711–7.356) | 8.930 M | 1.27× | win |
| Throughput | 4 KiB | 3.572 M msg/s (3.386–3.675) | 4.448 M | 1.25× | win |
| Throughput | 1 MiB | 45.2 k msg/s (45.0–45.5) | 46.1 k | 1.02× | non-inferior |
| Latency | 64 B | 251.3 ns (248.8–261.7) | 226.8 ns | 0.90× | non-inferior |
| Latency | 4 KiB | 530.5 ns (513.2–545.8) | 462.1 ns | 0.87× | win |
| Latency | 1 MiB | 34 710.6 ns (34 575.3–35 434.5) | 35 069.5 ns | 1.01× | non-inferior |

iceoryx2 is a loan-based pub/sub fan-out API; at 1P1C it is effectively one
publisher and one subscriber. It has no competing-consumer 4P4C mode, so no
4P4C row exists. The 1 MiB throughput and latency differences are inside the
declared margins; they are **parity/non-inferior**, not wins. The 64 B latency
point estimate is 9.7% faster, just under the 10% win margin.

### 3.4 Redis and NATS (separate broker family, no win verdict)

| Broker | Topology | 64 B | 4 KiB | 1 MiB |
|---|---|---|---|---|
| Redis 7.4.5 | 1P1C | 497.7 k msg/s | 16.6 k msg/s (0.06 GiB/s) | 73 msg/s (0.07 GiB/s) |
| Redis 7.4.5 | 4P4C | 944.5 k msg/s | 65.1 k msg/s (0.25 GiB/s) | 289 msg/s (0.28 GiB/s) |
| NATS 2.15.3 | 1P1C | 719.5 k msg/s | 527.3 k msg/s (2.01 GiB/s) | 3.3 k msg/s (3.18 GiB/s) |
| NATS 2.15.3 | 4P4C | 2.969 M msg/s | 349.5 k msg/s (1.33 GiB/s) | 2.4 k msg/s (2.36 GiB/s) |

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
| 1P1C | 116.959 M transfer/s | 87.371–117.536 M |
| 4P4C | 4.876 M transfer/s | 4.767–5.462 M |

The kernel is the same Lean-checked queue with threads, no shared-memory
object, no descriptor copy, and no payload. The 1P1C floor is ~8.6 ns per
transfer; the 4P4C floor is ~205 ns because of CAS contention. This is an
ablation, not a competitor.

## 4. Descriptive comparison

Using the protocol's mutually exclusive order (win, then non-inferior,
otherwise neither) on point estimates:

- **1P1C throughput vs iceoryx2 0.10.1**: 1.27× at 64 B and 1.25× at 4 KiB
  (win point estimates); 1.02× at 1 MiB (non-inferior/parity).
- **1P1C latency vs iceoryx2 0.10.1**: 12.9% faster at 4 KiB (win); 9.7%
  faster at 64 B (non-inferior by the 10% rule); ~1% slower at 1 MiB
  (non-inferior/parity).
- **Redis/NATS**: no win/non-inferior verdict. Different semantics; listed
  separately. `mpmc_shm` throughput at 64 B exceeds NATS 1P1C by ~12× and
  Redis 1P1C by ~18×; at 4 KiB it exceeds NATS by ~8× and Redis by ~268×.
- **4P4C**: no shared-memory competitor. The broker 4P4C rows are separate
  and are not used to claim an MPMC win.

These are descriptive point estimates from 7 runs, not a confidence-bounded
preregistered verdict. The final 30-pair gate remains open.

## 5. Caveats and threats to validity

1. **Clean source, shared host.** The final run used clean commit `1cc1ee8`
   (`git_dirty=0`). The host was not otherwise idle; the kernel ablation's
   minimum (87.4 M/s) versus median (117.0 M/s) shows load variation. Each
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
