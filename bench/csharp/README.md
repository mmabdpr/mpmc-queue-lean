<!--
SPDX-FileCopyrightText: 2026 Mohammad Mahdi Abdollahpour
SPDX-License-Identifier: CPAL-1.0
-->

# C# `SafeHandle` lease benchmark

Measures the public `MpmcQueue` wrapper through the per-call
`SafeHandle.DangerousAddRef`/`DangerousRelease` lease.

```sh
tools/bench_csharp.sh
```

The script builds the native queue in Release and runs three independent
samples per thread count after a one-second warmup. It prints CSV with median,
minimum, maximum, and sample count. Results are host-specific; record the host,
compiler, and date with any quoted number.

A “pair” is one successful push and one successful pop. Each call takes its own
AddRef/Release pair, matching the public API. The removed striped admission gate
and its historical margins are not comparable.
