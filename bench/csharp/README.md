<!--
SPDX-FileCopyrightText: 2026 Mohammad Mahdi Abdollahpour
SPDX-License-Identifier: CPAL-1.0
-->

# C# `SafeHandle` lease benchmark

This benchmark measures the public `MpmcQueue` wrapper through the per-call
`SafeHandle.DangerousAddRef`/`DangerousRelease` lease.

## What it measures

- One “pair” is one successful push and one successful pop.
- Each call takes its own AddRef/Release pair, matching the public API.
- The script builds the native queue in Release and runs three independent
  samples per thread count after a one-second warmup.
- It prints CSV with median, minimum, maximum, and sample count.

## What it does not measure

- Results are host-specific; record the host, compiler, and date with any
  quoted number.
- The removed striped admission gate and its historical margins are not
  comparable.

## Run

```sh
tools/bench_csharp.sh
```
