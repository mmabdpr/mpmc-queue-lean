<!--
SPDX-FileCopyrightText: 2026 Mohammad Mahdi Abdollahpour
SPDX-License-Identifier: CPAL-1.0
-->

# Verification boundary

The three kinds of evidence this project uses and what each one covers.

## At a glance

- Lean checks a model; CBMC checks production C under stated bounds; tests and
  audits cover the rest.
- Do not collapse these kinds into one "verified" claim.
- The C printer, compiler and 16-byte atomic lowering, allocation, POSIX
  lifecycle, weak-memory refinement, and progress remain trusted or tested.
- The Rust FFI layer and the C# state machine, P/Invoke marshalling, and CLR
  `SafeHandle` implementation are safety-by-construction and audited, not
  formally verified.
- GenMC 0.20 was evaluated for the 16-byte cell and rejected; no weak-memory
  verification claim is made.

## Evidence

| Kind            | What it covers                                                                                                                                                   | Status                                                                                      |
| --------------- | ---------------------------------------------------------------------------------------------------------------------------------------------------------------- | ------------------------------------------------------------------------------------------- |
| Lean model      | FIFO and linearizability of the sequentially-consistent kernel-event core; layout arithmetic; an abstract shared-memory slot-ownership/FIFO model.               | Machine-checked model, not the printed C.                                                   |
| CBMC            | `mpmc_queue_bytes`, the shared-memory layout function, and name validation over their full input domains; bounded capacity-2 initializer and kernel FIFO checks. | Checks the production C source under the stated bounds and `MPMC_CBMC` atomic-hook profile. |
| Tests and audit | C, C++, Rust, C#, multi-process lifecycle, crash injection, packaging, and the C# lifetime argument.                                                             | Evidence, not proof.                                                                        |

The Lean model does not prove the C text users compile.

GenMC 0.20 was evaluated for the 16-byte cell and rejected: it models the pair
compare-exchange as mixed-size 64-bit accesses. No weak-memory verification
claim is made.

## What this means

- The queue's FIFO/linearizability claim is about the SC kernel-event model,
  plus audited source and tests for the shipped C.
- The shared-memory contract is same-UID and protocol-conforming. It is not a
  security boundary against a malicious peer.
- Treat the Rust and C# wrappers as safe-by-construction and extensively
  tested, not proved.

## See also

- [Proof design](../design/proof.md)
- [Verification operations](../operations/verify.md)
- [C# design](../design/csharp-design.md)
- [Shared-memory design](../design/shared-memory-design.md)
