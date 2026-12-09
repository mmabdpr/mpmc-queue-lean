<!--
SPDX-FileCopyrightText: 2026 Mohammad Mahdi Abdollahpour
SPDX-License-Identifier: CPAL-1.0
-->

# Source-level verification harnesses

These CBMC harnesses are consumed by `tools/verify_cbmc.sh` and described in
[`docs/operations/verify.md`](../docs/operations/verify.md).

## Harnesses

| Harness              | Check                                                                                                                           |
| -------------------- | ------------------------------------------------------------------------------------------------------------------------------- |
| `cbmc/queue_bytes.c` | Full 64-bit input proof of `mpmc_queue_bytes`.                                                                                  |
| `cbmc/shm_layout.c`  | Full 64-bit input proof of the production shared-memory layout function, compiled through the existing `MPMC_SHM_TESTING` hook. |
| `cbmc/shm_name.c`    | Full public-name length-domain check of `mpmc_shm_validate_name`.                                                               |
| `cbmc/queue_init.c`  | Bounded check of `mpmc_init_in_place` at capacity 2, using the `MPMC_CBMC` profile.                                             |
| `cbmc/kernel_fifo.c` | Bounded check of the printed `kernel.inc` push/pop schedule at capacity 2, using the `MPMC_CBMC` profile.                       |

## What the profile models

The `MPMC_CBMC` profile models the platform capability probe and the four atomic
hooks as SC contracts; it checks the production algorithm, not the shipped
atomic implementation.

## Limits

None of these harnesses replaces a unit test. They are not a proof of the
compiler, the 16-byte atomic lowering, POSIX, or the CLR.
