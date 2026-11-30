# Verification boundary

This project separates three kinds of evidence. Do not collapse them into a
single "verified" claim.

## 1. Machine-checked model

The Lean development in `Mpmc/` proves FIFO and linearizability for the
sequentially-consistent kernel-event core. It includes the abstract machine,
the slot arithmetic, the cell protocol, the concurrent refinement, the
client-trace bridge, and the shared-memory slot-ownership/FIFO model. The
axiom audit allows only `propext`, `Quot.sound`, and `Classical.choice`.

The model is not the printed C. The C printer (`Mpmc/Codegen.lean`) is trusted;
the generated `bindings/c/include/mpmc/detail/kernel.inc` is checked in and
regenerated in CI.

## 2. Source-level checks

The CBMC harnesses in `verification/cbmc/` consume the production headers and
translation units:

- full 64-bit input domain: `mpmc_queue_bytes`, the production shared-memory
  layout function, and `mpmc_shm_validate_name`;
- bounded concrete checks: capacity-2 initialization and one printed-kernel
  FIFO schedule.

The bounded rows use a guarded `MPMC_CBMC` profile that models the platform
capability probe and atomic hooks as sequentially-consistent contracts. They
verify the production algorithm, not the shipped atomic lowering. CBMC's C
semantics and solver are part of the trusted base.

`bazel test` exercises the production C, C++, Rust, and C# surfaces, including
the multi-process, lifetime, and crash-injection suites. Tests are evidence,
not proof.

## 3. Trusted or audited boundary

The following are not proved by Lean or CBMC:

- the compiler, the 16-byte atomic lowering, and weak-memory refinement;
- allocation, initialization, the C printer, and the C11/C++ lowering;
- POSIX `mmap`, `flock`, `shm_open`, crash recovery, and filesystem behavior;
- kernel-level progress/liveness and fairness;
- the Rust ownership/FFI wrapper;
- the C# state machine, P/Invoke marshalling, and the CLR `SafeHandle`
  implementation;
- package tooling (Cargo, NuGet, Bazel) and the test harnesses.

GenMC 0.20 was evaluated for the 16-byte cell and rejected because it models
the pair compare-exchange as mixed-size 64-bit accesses. No weak-memory
verification claim is made.

## What that means in practice

- The queue's FIFO/linearizability claim is a claim about the SC kernel-event
  model, plus audited source and tests for the shipped C.
- The shared-memory contract is a same-UID, protocol-conforming-peer contract.
  It is not a security boundary against a malicious peer.
- Treat the C# and Rust wrappers as safety-by-construction and extensively
  tested, not formally verified.

## Related

- [Proof design](../design/proof.md)
- [Verification operations](../operations/verify.md)
- [C# design](../design/csharp-design.md)
- [Shared-memory design](../design/shared-memory-design.md)
