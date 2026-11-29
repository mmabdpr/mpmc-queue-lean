# C# admission-gate benchmark

The design requires the striped admission gate to justify itself against the
simpler per-operation `SafeHandle.DangerousAddRef` baseline.  This project
measures both paths on the same native queue with one and four concurrent
threads.  Each measured operation is one native `push` followed by one native
`pop`; the gate/AddRef work is the only difference.

```sh
tools/bench_csharp.sh
```

The script builds the native queue in Release and runs three independent
samples per mode after a one-second warmup.  It prints CSV with the median,
minimum, maximum, and sample count.  Results are host-specific; record the
host, compiler, and date with any quoted number.

A "pair" is one push and one pop, and each call receives its own gate
admission or AddRef/Release pair, matching the public API.  The gate is
retained on the recorded 1.09x/2.05x margin; a ratio near 1 would favor the
simpler baseline.
