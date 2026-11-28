/*
 * Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
 * The contents of this file are subject to the Common Public Attribution
 * License Version 1.0 (the "License"); you may not use this file except in
 * compliance with the License. You may obtain a copy of the License at
 * https://opensource.org/license/cpal-1-0.
 * The Original Code is mpmc-lean. The Initial Developer is Mohammad Mahdi
 * Abdollahpour. See LICENSE and NOTICE.
 */
#ifndef MPMC_SHM_TEST_HOOKS_H
#define MPMC_SHM_TEST_HOOKS_H

/*
 * Internal hooks for the dedicated shared-memory core test.  They are
 * compiled only when src/mpmc_shm.c is built with MPMC_SHM_TESTING and are
 * not part of the library ABI.
 */
#include "mpmc/shm.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Push a raw descriptor through the real data-queue kernel.  Returns 0 on
 * success, -1 if the data queue is full/exhausted or the handle is invalid. */
int mpmc_shm_test_inject_descriptor(mpmc_shm *channel, uint64_t descriptor);

uint64_t mpmc_shm_test_mapping_base(const mpmc_shm *channel);
uint64_t mpmc_shm_test_mapping_bytes(const mpmc_shm *channel);

/* Zero the frozen ownership-prefix magic, simulating a creator death before
 * the prefix commit.  The object becomes a manual-recovery case. */
void mpmc_shm_test_corrupt_prefix(mpmc_shm *channel);

/* Overwrite the versioned header's kernel_abi field, for attach-gate tests.
 * Call with the value from mpmc_shm_kernel_abi() to restore. */
void mpmc_shm_test_set_kernel_abi(mpmc_shm *channel, uint32_t value);

/* Compute the internal POSIX shm name used for a public name.  `out` must
 * have room for the 40-byte internal name buffer. */
mpmc_shm_status mpmc_shm_test_internal_name(const char *name, char *out,
                                             size_t cap);

/* Copy the anchor sidecar directory and file names for inspection. */
mpmc_shm_status mpmc_shm_test_sidecar_paths(const mpmc_shm *channel, char *dir,
                                             size_t dir_cap, char *lock,
                                             size_t lock_cap, char *live,
                                             size_t live_cap);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* MPMC_SHM_TEST_HOOKS_H */
