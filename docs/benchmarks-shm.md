# Shared-memory channel benchmarks (pilot)

Status: **pilot**, not a release claim. The numbers below were produced on a
dirty worktree while other changes were in flight. The preregistered final gate
(30 paired runs, block bootstrap, Holm adjustment) has not been run.

- Protocol of record: `bench/shm/PROTOCOL.md`, SHA-256
  `03adcf459c27af2e39a5a5fd9f623d792758184b4178fa9b1cd3fa4fd5deeab1`.
- Result directory: `.bench/results/20261128T212502Z/` (untracked), with
  `manifest.txt`, `commands.txt`, per-run logs, `summary.csv`, and `summary.md`.
- Harness: `bench/shm/`, `bench/comparators/`, `tools/bench_shm.sh`.

## 1. Environment

| Item | Value |
|---|---|
| Machine | Apple M3 Max, 14 logical CPUs, 36 GiB, Mac15,10 |
| OS | macOS 27.2.1 (26B131), Darwin 27.2.0 |
| Compiler | Apple clang 21.0.0 (clang-2100.4.1.1) |
| Build | CMake 4.5.1, `-O3 -std=c++17`, LTO off |
| Worktree | `dev/shm-multiprocess`, commit `9f3093b`, 19 modified/untracked files at run time |
| Rust | rustc 1.100.0 |
| iceoryx2 | 0.10.1 (`=0.10.1`, crate SHA-256 `caeb21ff…d60ed9`) |
| Redis | 7.4.5, build `ab259816`, tarball SHA-256 `00bb2805…65633bb` |
| NATS | nats-server 2.15.3, git `2a9066e`, tarball SHA-256 `a7e25e32…fe5f810` |

The runner was invoked as `tools/bench_shm.sh` with `REPS=5`, `WARMUP=1`,
`PILOT_REPS=3` (Redis/NATS). The C++ harness uses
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
- Redis uses `LPUSH`/`BRPOP` (with pipelined `LPOP` while data is available)
  over a Unix socket; persistence is disabled. NATS uses core NATS with a
  queue group over loopback TCP and `max_payload: 8388608`. Both bound
  in-flight messages (Redis `LLEN` window; NATS shared publish/receive
  counters) so broker memory does not grow without bound.

## 3. Results

### 3.1 `mpmc_shm` throughput (per-byte verified)

Medians of 5 measured runs after 1 warmup; brackets are min–max.

| Topology | Payload | Median | Min–max | GiB/s | ns/msg |
|---|---|---|---|---|---|
| 1P1C | 64 B | 7.672 M msg/s | 7.288–8.553 M | 0.46 | 130.3 |
| 1P1C | 4 KiB | 3.943 M msg/s | 3.476–4.194 M | 15.04 | 253.6 |
| 1P1C | 1 MiB | 43.6 k msg/s | 43.2–43.8 k | 42.59 | 22 927 |
| 4P4C | 64 B | 4.369 M msg/s | 4.316–4.427 M | 0.26 | 228.9 |
| 4P4C | 4 KiB | 3.980 M msg/s | 3.961–4.002 M | 15.18 | 251.3 |
| 4P4C | 1 MiB | 63.0 k msg/s | 51.6–66.0 k | 61.48 | 15 885 |
| 1P1C control plane | 0 B | 8.352 M msg/s | 8.271–8.549 M | 0 | 119.7 |
| 4P4C control plane | 0 B | 4.344 M msg/s | 4.329–4.350 M | 0 | 230.2 |

Descriptor-only ablation (header written, body not touched; **not** credited
with delivered bytes):

| Topology | Payload | Median | Min–max |
|---|---|---|---|
| 1P1C | 64 B | 8.704 M msg/s | 8.357–8.923 M |
| 1P1C | 4 KiB | 8.953 M msg/s | 8.837–9.301 M |
| 1P1C | 1 MiB | 8.569 M msg/s | 8.516–8.621 M |

The 4 KiB full-versus-descriptor gap (3.94 vs 8.95 M msg/s) is the cost of
writing and checking 4 KiB per message, not a queue-path improvement. The
1 MiB descriptor row is not a throughput claim at all: no payload bytes moved.

### 3.2 `mpmc_shm` closed-loop latency

| Payload | Serial (batch 1) | Min–max | Batched | Min–max |
|---|---|---|---|---|
| 64 B | 255.1 ns half-RTT | 230.7–284.6 | 87.4 ns (batch 32) | 85.4–100.6 |
| 4 KiB | 621.2 ns | 481.4–676.2 | 238.5 ns (batch 32) | 237.8–250.2 |
| 1 MiB | 36 303 ns | 36 112–36 766 | 23 746 ns (batch 4) | 23 429–23 834 |

The batched column is pipelined: it amortizes several messages per round trip
and is expected to be lower. The serial column is the latency endpoint. On
this macOS, `clock_gettime` steps by 1000 ns, so per-batch 64 B samples are
mostly 0 or 1000 ns; only the whole-run aggregate is meaningful.

### 3.3 iceoryx2 0.10.1 (1P1C only)

| Endpoint | Payload | iceoryx2 | `mpmc_shm` | Ratio | Provisional verdict |
|---|---|---|---|---|---|
| Throughput | 64 B | 5.840 M msg/s (5.370–6.880) | 7.672 M | 1.31× | win |
| Throughput | 4 KiB | 2.770 M msg/s (2.490–3.340) | 3.943 M | 1.42× | win |
| Throughput | 1 MiB | 40.0 k msg/s (40.0–40.0) | 43.6 k | 1.09× | non-inferior only |
| Latency | 64 B | 359.5 ns (284.0–387.3) | 255.1 ns | 0.71× | win |
| Latency | 1 MiB | 51 730 ns (50 412–53 636) | 36 303 ns | 0.70× | win |
| Latency | 4 KiB | 766.4 ns (695.2–960.1) | 621.2 ns | 0.81× | win |

iceoryx2 is a pub/sub fan-out API; at 1P1C it is effectively one publisher
and one subscriber. It has no competing-consumer 4P4C mode, so no 4P4C row
exists. The 1 MiB throughput difference is inside the declared 10 % win
margin, so it is **non-inferior only**, not a win.

### 3.4 Redis and NATS (separate broker family, no win verdict)

| Broker | Topology | 64 B | 4 KiB | 1 MiB |
|---|---|---|---|---|
| Redis 7.4.5 | 1P1C | 467.1 k msg/s | 16.2 k msg/s (0.06 GiB/s) | 70 msg/s (0.07 GiB/s) |
| Redis 7.4.5 | 4P4C | 859.2 k msg/s | 63.3 k msg/s (0.24 GiB/s) | 294 msg/s (0.29 GiB/s) |
| NATS 2.15.3 | 1P1C | 725.7 k msg/s | 534.0 k msg/s (2.04 GiB/s) | 3.2 k msg/s (3.15 GiB/s) |
| NATS 2.15.3 | 4P4C | 2.977 M msg/s | 337.9 k msg/s (1.29 GiB/s) | 2.4 k msg/s (2.35 GiB/s) |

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
| 1P1C | 109.625 M transfer/s | 62.387–113.869 M |
| 4P4C | 4.885 M transfer/s | 4.825–4.935 M |

The kernel is the same Lean-checked queue with threads, no shared-memory
object, no descriptor copy, and no payload. The 1P1C floor is ~9.1 ns per
transfer; the 4P4C floor is ~205 ns because of CAS contention. This is an
ablation, not a competitor.

## 4. Provisional verdicts

Using the design's mutually exclusive order (win, then non-inferior,
otherwise neither) on point estimates:

- **1P1C throughput vs iceoryx2 0.10.1**: win at 64 B and 4 KiB;
  non-inferior (not a win) at 1 MiB.
- **1P1C latency vs iceoryx2 0.10.1**: win at all three payloads.
- **Redis/NATS**: no win/non-inferior verdict. Different semantics; listed
  separately.
- **4P4C**: no shared-memory competitor. The broker 4P4C rows are separate
  and are not used to claim an MPMC win.

These are pilot point estimates with 5 runs (3 for brokers). They are not
confidence-bounded and do not satisfy the preregistered gate.

## 5. Caveats and threats to validity

1. **Dirty worktree.** The run used commit `9f3093b` plus 19 modified/untracked
   files, including 504 changed lines in `src/mpmc_shm.c` owned by another
   task. Re-linking the same harness against the earlier
   `build-shm-final2/libmpmc.a` gave 9.83 M msg/s at 64 B 1P1C versus 8.17 M
   for the fresh library in the same session (7.67 M in the final pilot under
   different load). Treat the current numbers as a snapshot, not a
   clean-commit result.
2. **Host load.** Load average was ~10 on 14 logical CPUs during the pilot.
   The kernel ablation reached 109.6 M transfer/s (median) versus the design's
   122.7 M control-plane probe, evidence that the machine was not quiet.
3. **Apple timer.** `clock_gettime(CLOCK_MONOTONIC)` reports 1 µs steps on
   this machine, not the 41.7 ns hardware timebase. Serial half-RTT uses a
   whole-run elapsed time; per-batch 64 B samples are quantized. Batched
   latency is a pipelined sensitivity, not a latency improvement.
4. **Working sets are matched approximately.** Slots and iceoryx2 buffers are
   both 4096 (64 B/4 KiB) and 256 (1 MiB), but allocator layout, page faults,
   and discovery differ. Cache residency was not measured.
5. **Different APIs.** iceoryx2 is loan-based pub/sub, not MPMC. Redis/NATS are
   brokers. A win over a broker is not evidence about shared-memory systems.
6. **No CPU accounting.** CPU-seconds per message, broker/driver CPU, and
   full placement distributions were not captured. Only participant count and
   QoS/affinity text are recorded.
7. **Redis semantics.** Consumers use pipelined `LPOP` while the list has data
   and `BRPOP` when it is empty. This is still FIFO `LPUSH`/`BRPOP`, but it is
   not the same as a single blocking `BRPOP` per message; the pipeline is what
   pushes a single connection above its ~12 k/s unpipelined round-trip rate.
8. **NATS semantics.** Core NATS is at-most-once and has no queue-depth
   signal; the shared counter is an application-level in-flight bound. The
   completion condition and slow-consumer behavior differ from MPMC.
9. **macOS only.** No native Linux hardware result is claimed. The harness is
   portable (guarded affinity/QoS, POSIX sockets, no macOS-only APIs in the hot
   path) and is intended for the Linux VM/QEMU rerun.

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
REPS=5 WARMUP=1 PILOT_REPS=3 tools/bench_shm.sh
# or, for the final-gate size:
REPS=30 WARMUP=7 PILOT_REPS=30 tools/bench_shm.sh
```

The runner builds everything under `.bench/`, starts Redis on a private Unix
socket and NATS on a free loopback port, writes a manifest and raw logs, and
kills both on exit. No sudo, system package, or non-loopback listener is used.
