# Source-level verification

This document records what is checked against the **shipped source**, what is
still a model, and what remains outside the verification boundary. It exists
because a proof of a separate abstract model is not a proof of the C, C++, Rust,
or C# code that users compile.

## Labels

Every claim uses one of these labels:

- **Source proof, full input domain**: an SMT/model checker consumes the
  production source and exhausts the stated input domain without a loop or
  input bound. This is still subject to the verifier's C semantics and solver.
- **Source proof, bounded**: an exhaustive check of the production source for
  every execution within the stated thread, operation, capacity, and unwind
  bounds. It is not an unbounded theorem.
- **Bounded concrete source check**: a verifier consumes the production source
  for one stated concrete schedule or input and stated bounds. It is not
  exhaustive over other values or schedules.
- **Translation check**: two artifacts are related mechanically, but the
  translation itself is trusted.
- **Audited**: reviewed and tested, with no machine-checked theorem.
- **Platform assumption**: CPU, compiler, OS, CLR, or filesystem behavior that
  is outside the repository source.

No row may be summarized as "the implementation is verified."

## Current source-level obligations

Run `tools/verify_cbmc.sh` with CBMC 6.11.0 or newer. The repository also runs
the production test suites through Bazel:

```sh
bazel test -c opt //bindings/c/... //bindings/cpp/... //bindings/rust/... //bindings/csharp/...
```
 The script uses
`--bounds-check --pointer-check --conversion-check --signed-overflow-check
--undefined-shift-check`.

| Artifact | Property | Method | Input/execution scope |
|---|---|---|---|
| `bindings/c/include/mpmc/detail/impl.h` `mpmc_queue_bytes` | Accepts exactly the power-of-two capacity range; accepted byte count is `384 + 128*capacity` and fits `size_t` | CBMC `verification/cbmc/queue_bytes.c` | Full 64-bit capacity input; no loop |
| `bindings/c/src/mpmc_shm.c` `mpmc_shm_compute_layout` | Accepted geometry is power-of-two `[2,2^24]` with slot size `[1,2^30]`; offsets, guards, queue extents, alignment, non-overlap, total-size bound, and `INT64_MAX`/`SIZE_MAX` containment | CBMC `verification/cbmc/shm_layout.c` against the production translation unit via the test-only layout hook | Full 64-bit `slots`/`slot_size` input; no loop |
| `bindings/c/src/mpmc_shm.c` `mpmc_shm_validate_name` | Accepted names are 1..200 bytes, contain no `/`, and are not `.` or `..`; rejected names return `INVALID_NAME` | CBMC `verification/cbmc/shm_name.c` against the production translation unit via the test-only name hook | Full public-name length domain (202-byte buffer, unwind 202) |
| `bindings/c/include/mpmc/detail/impl.h` `mpmc_init_in_place` | Header fields and every cell marker/payload are initialized as specified | CBMC `verification/cbmc/queue_init.c` | One concrete capacity-2 initializer execution, unwind 4; `MPMC_CBMC` SC hook profile |
| `bindings/c/include/mpmc/detail/kernel.inc` push/pop | Two pushes, full rejection, two FIFO pops, empty rejection; concrete payload values; no pointer/overflow error | CBMC `verification/cbmc/kernel_fifo.c` | One concrete capacity-2 FIFO schedule, unwind 6; `MPMC_CBMC` SC hook profile |
| C# `MpmcQueue`/`ShmChannel` native access | After construction, no native pointer is dereferenced unless a `SafeHandle` lease is held; no session finalizer exists. Constructor probes use exclusive ownership before publication. | Construction argument over the source, with the documented `SafeHandle.DangerousAddRef`/`DangerousRelease` contract | All admitted operations and callbacks |

The managed test seams (`SessionWord.TestStateChanged`,
`SessionTestHooks.Hit`) are compiled only when `MpmcCSharpTesting=true`; the
production package audit rejects their managed symbols. The C name hook is
compiled only under `MPMC_SHM_TESTING`; the production package audit rejects
`mpmc_shm_test_*` exports.

The full-domain checks (queue bytes, shared-memory layout, and the public-name
validator) are the only rows here that are not bounded by an operation or
capacity parameter. The bounded initializer/kernel rows compile the
`MPMC_CBMC` verification profile: it models the platform capability probe as
true and the four atomic hooks as sequentially consistent contracts. They
verify the production initializer and kernel algorithm, not the shipped
atomic hooks or their memory ordering.

## What is not source-verified

- **The generated kernel remains a Lean model plus a printed C file.** The
  Lean theorems are about `Mpmc/Kernel.lean`'s CFG, not about the C text.
  `lake exe mpmc-codegen` and the CI drift check only establish
  reproducibility. The CBMC kernel harness checks the printed C for one small
  schedule; it does not prove the printer or an unbounded queue theorem.
- **16-byte atomicity and weak memory.** GenMC 0.20.0 was evaluated against
  the 16-byte cell. It reported mixed-size accesses for the struct CAS and
  did not provide a sound model of the pair operation, so no GenMC result is
  claimed. The inline `cmpxchg16b`/`caspal`/`ldaxp` sequences and their
  memory-order lowering remain a platform assumption. The Lean proof is
  sequentially consistent.
- **Shared-memory lifecycle.** `connect`, `close`, `remove`, `recover`,
  namespace locks, `mmap`, `flock`, crash recovery, and `SIGBUS` behavior are
  not proved. They are covered by tests and audits; POSIX and the filesystem
  remain outside the source.
- **C# state machine.** The packed session state machine, exception cleanup,
  callback-scoped spans, and P/Invoke marshalling are tested, not proved.
  The lifetime argument above removes the finalizer-ordering dependency; it
  does not prove the CLR, JIT, GC, or every state transition.
- **Rust wrapper.** `bindings/rust/src/lib.rs` and `bindings/rust/src/shm.rs` are a hand-written safe FFI
  layer. They are not part of a machine-checked proof.
- **Compiler and hardware.** The C/C++ compiler, assembler, linker, CPU
  implementation, cache coherence, and page-fault behavior are trusted.

## C# lifetime argument

After the lifetime change, the binding has these properties:

1. `ReservationSession` and `ReceiveSession` have no finalizers.
2. A session strongly references its `ShmChannel`; the channel strongly
   references its `ShmHandle`.
3. `MpmcQueue` and `ShmChannel` keep a one-way logical `_disposed` flag.
   `Dispose` sets it before `_handle.Dispose`; `AcquireLease` checks it before
   and after `DangerousAddRef`, so a new operation cannot start after logical
   disposal even while an outer lease keeps the native mapping alive.
4. Every operation that can touch native memory acquires a `SafeHandle` lease
   with `DangerousAddRef` and releases it in `finally`.
5. `SafeHandle.Dispose` does not call `ReleaseHandle` while a lease is held;
   it defers release until the last `DangerousRelease`.
6. If the channel is disposed while a token is held, the next operation fails
   with `ObjectDisposedException` before any native memory is read or written.
   The token may leak; it cannot cause a use-after-unmap. Session callback
   cleanup uses the already-held lease, not a new admission.

Items 1-6 are a safety-by-construction argument over the source, not a
machine-checked proof of the CLR implementation. The callback span is
`scoped`; `tools/test_csharp_negative.sh` pins the CS8352 escape rejection and
`NativeContractTests` checks the `ScopedRefAttribute` metadata. The CLR's
`SafeHandle` contract is the trusted platform boundary.

## Reproduce

```sh
# macOS or Linux
tools/verify_cbmc.sh

# with an explicit binary
CBMC=/path/to/cbmc tools/verify_cbmc.sh
```

The repository CI runs the same script on Ubuntu 24.04 with CBMC 6.11.0, and
the Bazel matrix runs the C, C++, Rust, and NUnit C# suites.

## Negative result: GenMC and the 16-byte cell

The attempted harness compiled the production kernel and a 16-byte
`__atomic_compare_exchange` probe with GenMC 0.20.0/LLVM 22. The probe produced
mixed-size 64-bit events rather than a single pair-atomic event, and the
kernel harness exited after transformation without a verification result. A
mixed-size event is not the shipped operation, so the run was discarded. This
is a tool limitation, not evidence for or against the queue. Do not cite
GenMC as verification of the 16-byte cell without a model that represents the
pair atomic and its field reads faithfully.
