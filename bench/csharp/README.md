# C# SafeHandle lease benchmark

The managed binding now uses the documented `SafeHandle.DangerousAddRef` /
`DangerousRelease` lease for every native call.  The former striped
admission-gate vs. AddRef comparison and its recorded 1.09x/2.05x gate margin
were retired together with the gate and are historical only.  This project now
measures the public `MpmcQueue` wrapper over the lease path with one and four
concurrent threads.

```sh
tools/bench_csharp.sh
```

The script builds the native queue in Release and runs three independent
samples per thread count after a one-second warmup.  It prints CSV with the
median, minimum, maximum, and sample count.  Results are host-specific; record
the host, compiler, and date with any quoted number.

A "pair" is one successful push and one successful pop, and each call receives
its own AddRef/Release pair, matching the public API.
