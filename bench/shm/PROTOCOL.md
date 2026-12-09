<!--
SPDX-FileCopyrightText: 2026 Mohammad Mahdi Abdollahpour
SPDX-License-Identifier: CPAL-1.0
-->

# Shared-memory benchmark protocol (pilot revision)

This file is the preregistration for the shared-memory benchmark family.

## Status

Status: fixed before the pilot in `.bench/results/` was run; not a release
claim. It is tracked so its hash can be recorded in the run manifest.

The pilot is underpowered by design (fewer than 30 paired runs); only the final
gate may use the win/non-inferior verdicts as a release claim.

## Endpoints

| Endpoint                                 | Topology      | Payloads           | Metric                        |
| ---------------------------------------- | ------------- | ------------------ | ----------------------------- |
| Throughput, per-byte verified            | 1P1C and 4P4C | 64 B, 4 KiB, 1 MiB | delivered msg/s, GiB/s        |
| Throughput, descriptor-only ablation     | 1P1C          | 64 B, 4 KiB, 1 MiB | msg/s only (0 GiB/s credited) |
| Control plane only                       | 1P1C and 4P4C | 0 B                | msg/s                         |
| Serial closed-loop half-RTT              | 1P1C          | 64 B, 4 KiB, 1 MiB | ns/half-RTT                   |
| Batched pipelined half-RTT (sensitivity) | 1P1C          | 64 B, 4 KiB, 1 MiB | ns/half-RTT                   |

Comparators: iceoryx2 0.10.1 (1P1C only), Redis 7.4.5 (`LPUSH`/`BRPOP`, 1P1C
and 4P4C, separate family), NATS 2.15.3 (core, queue group, 1P1C and 4P4C,
separate family). Aeron IPC is out of scope for this pilot.

## Fixed parameters

- `mpmc_shm` slots: 4096 for 64 B and 4 KiB, 256 for 1 MiB.
- iceoryx2 subscriber buffer: 4096 (64 B, 4 KiB), 256 (1 MiB); one publisher,
  one subscriber, `RetryUntilDelivered`, safe overflow disabled.
- Every payload byte is written and compared. A run is valid only if every
  per-producer sequence is present exactly once (per-consumer bitmaps ORed by
  the orchestrator) and every body byte matches.
- Latency: two unidirectional channels; serial endpoint uses batch 1, the
  sensitivity endpoint uses batch 32 (64 B, 4 KiB) or 4 (1 MiB), warmup 100
  batches. Timestamps use `clock_gettime(CLOCK_MONOTONIC)`; on this macOS the
  clock reports 1 us steps, so serial half-RTT is computed over the whole run
  and per-batch tails are quantized.
- Placement: macOS per-thread `QOS_CLASS_USER_INTERACTIVE` (best effort, no
  affinity); Linux `sched_setaffinity` by participant index. Process count and
  placement string are recorded.
- Each sample is a fresh set of processes and a fresh channel/broker list.

A separate `large_object_bench` measures streamed logical objects (4/8 GiB
opt-in) and is documented in [`README.md`](README.md). It is not part of this
preregistered small-message matrix.

## Samples and decision rule

- Final gate: at least 7 warmup and 30 measured paired runs per endpoint,
  alternating implementations, block bootstrap on paired ratios, Holm across
  the declared family.
- Pilot: 1 warmup and 5 measured (3 for Redis/NATS) per endpoint. Values are
  medians with min/max; no confidence interval is claimed.
- `delta = 0.10` on the ratio. A throughput win requires a one-sided 95 % lower
  bound on `mpmc / contender > 1.10`; a latency win requires an upper bound on
  `mpmc / contender < 0.90`.
- Non-inferiority (only if win fails): throughput lower bound `>= 0.97`
  (64 B), `>= 0.98` (4 KiB), `>= 0.97` (1 MiB); latency upper bound `<= 1.03`.
- Verdict order is win, then non-inferior, otherwise neither. The pilot summary
  applies the same rule to point estimates and labels it provisional.
- Failed/timed-out runs are recorded, never replaced. A failed pair makes a
  win/non-inferiority claim conditional at best; the failure rate is reported.
  A summary row that reports failed runs is itself an evidence failure and exits
  nonzero.
- Every declared artifact must exist, be nonempty, and yield at least one
  validated summary row. Malformed JSON/JSONL, whitespace-only JSONL, and an
  empty `summary` object are evidence failures, not zero-failure rows.
- Derived work products (producer count times per-producer work, bitmap
  rounding, and latency warmup plus measured batches times the batch size) are
  range-checked before allocation or worker launch; an overflow or zero-work
  kernel message count is rejected.
- Descriptor-only runs are an ablation; they never count as delivered bytes.
- Redis and NATS are separate broker families. Their results are reported but
  are not the 1P1C headline, and a win over a socket broker is not presented as
  evidence about shared-memory systems.

## Commands

The full matrix and exact command lines are emitted by `tools/bench_shm.sh`
into `commands.txt` under the run directory. The harness sources are:

- `bench/shm/shm_bench.cpp`, `bench/shm/kernel_bench.cpp`
- `bench/comparators/iceoryx2/`
- `bench/comparators/resp_bench.cpp`
- `bench/comparators/nats_bench.cpp`

## Manifest hash

Hash this file with `sha256sum bench/shm/PROTOCOL.md` and record it in the
manifest before the final run.
