<!--
SPDX-FileCopyrightText: 2026 Mohammad Mahdi Abdollahpour
SPDX-License-Identifier: CPAL-1.0
-->

# Source-level verification

This page records what is checked against the shipped source, what is still a
model, and what is outside the boundary. A proof of a separate model is not a
proof of the C, C++, Rust, or C# code users compile.

## At a glance

| Question                                    | Section                                                     |
| ------------------------------------------- | ----------------------------------------------------------- |
| What is checked against the shipped source? | [CBMC checks](#cbmc-checks)                                 |
| What is still a model or assumption?        | [What is not source-verified](#what-is-not-source-verified) |
| How do I reproduce the checks?              | [Reproduce](#reproduce)                                     |
| Why was GenMC rejected?                     | [Negative result: GenMC](#negative-result-genmc)            |

## Labels

| Label                           | Meaning                                                                                                                   |
| ------------------------------- | ------------------------------------------------------------------------------------------------------------------------- |
| Source proof, full input domain | CBMC consumes the production source and exhausts the stated input domain. Still subject to CBMC's C semantics and solver. |
| Source proof, bounded           | Exhaustive for every execution within the stated thread, operation, capacity, and unwind bounds.                          |
| Bounded concrete source check   | One stated concrete schedule or input, with stated bounds.                                                                |
| Translation check               | Two artifacts are related mechanically; the translation is trusted.                                                       |
| Audited                         | Reviewed and tested, with no machine-checked theorem.                                                                     |
| Platform assumption             | CPU, compiler, OS, CLR, or filesystem behavior outside the repository source.                                             |

No row may be summarized as “the implementation is verified.”

## CBMC checks

Run `tools/verify_cbmc.sh` with CBMC 6.11.0 or newer. The script uses
`--bounds-check --pointer-check --conversion-check --signed-overflow-check
--undefined-shift-check`.

| Artifact                  | Property                                                                                                     | Scope                                                            |
| ------------------------- | ------------------------------------------------------------------------------------------------------------ | ---------------------------------------------------------------- |
| `mpmc_queue_bytes`        | Accepts exactly the power-of-two capacity range; bytes are `384 + 128*capacity` and fit `size_t`.            | Full 64-bit capacity input; no loop.                             |
| `mpmc_shm_compute_layout` | Geometry, offsets, guards, alignment, non-overlap, total-size bound, and `INT64_MAX`/`SIZE_MAX` containment. | Full 64-bit `slots`/`slot_size` input; no loop.                  |
| `mpmc_shm_validate_name`  | Accepted names satisfy 1..200 bytes, no `/`, and not `.` or `..`; rejected inputs return `INVALID_NAME`.     | All input lengths in a 202-byte buffer, unwind 202.              |
| `mpmc_init_in_place`      | Header fields and every cell marker/payload are initialized.                                                 | One capacity-2 execution, unwind 3; `MPMC_CBMC` SC hook profile. |
| Printed kernel push/pop   | Two pushes, full rejection, two FIFO pops, empty rejection.                                                  | One capacity-2 schedule, unwind 5; `MPMC_CBMC` SC hook profile.  |

The bounded rows model the platform capability probe as true and the four
atomic hooks as sequentially consistent contracts. They verify the production
initializer and kernel algorithm, not the shipped atomic hooks or their memory
ordering.

## What is not source-verified

- **Generated kernel.** Lean proves theorems about `Mpmc/Kernel.lean`'s CFG,
  not the printed C. Codegen and the CI drift check establish reproducibility.
  The CBMC kernel row checks one small schedule, not the printer or an
  unbounded queue theorem.
- **16-byte atomicity and weak memory.** GenMC 0.20 was evaluated and rejected:
  it models the pair compare-exchange as mixed-size 64-bit accesses. The inline
  `cmpxchg16b`/`caspal`/`ldaxp` sequences remain a platform assumption. The Lean
  proof is sequentially consistent.
- **Shared-memory lifecycle and dispositions.** `connect`, `close`, `remove`,
  `remove_if_generation`, `recover`, the C `requeue` token path, locks, `mmap`,
  `flock`, crash recovery, and `SIGBUS` are tested and audited, not proved.
  Lean models the abstract requeue transition, not the C implementation. POSIX
  and the filesystem remain outside the source.
- **C# state machine.** The packed session state machine, exception cleanup,
  callback-scoped spans, and P/Invoke marshalling are tested, not proved. The
  lease argument removes the finalizer-ordering dependency; it does not prove
  the CLR, JIT, GC, or every transition. See the
  [C# design](../design/csharp-design.md).
- **Rust wrapper.** `bindings/rust/src/lib.rs` and `bindings/rust/src/shm.rs`
  are a hand-written safe FFI layer, not part of a machine-checked proof.
- **Compiler and hardware.** The compiler, assembler, linker, CPU, cache
  coherence, and page-fault behavior are trusted.

## Reproduce

```sh
# macOS or Linux
tools/verify_cbmc.sh

# with an explicit binary
CBMC=/path/to/cbmc tools/verify_cbmc.sh
```

CI runs the same script on Ubuntu 24.04 with CBMC 6.11.0, and the Bazel matrix
runs the C, C++, Rust, and NUnit C# suites.

## Negative result: GenMC

The attempted harness compiled the production kernel and a 16-byte
`__atomic_compare_exchange` probe with GenMC 0.20.0/LLVM 22. The probe produced
mixed-size 64-bit events instead of one pair-atomic event, and the kernel
harness exited after transformation without a result. A mixed-size event is not
the shipped operation, so the run was discarded. Do not cite GenMC as
verification of the 16-byte cell without a model that represents the pair
atomic and its field reads faithfully.

## See also

- [Verification boundary](../concepts/verification-boundary.md)
- [Proof design](../design/proof.md)
- [Tests](test.md)
