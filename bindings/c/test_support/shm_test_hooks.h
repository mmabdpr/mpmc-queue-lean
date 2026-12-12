/*
 * Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
 * SPDX-License-Identifier: CPAL-1.0
 * The contents of this file are subject to the Common Public Attribution
 * License Version 1.0 (the "License"); you may not use this file except in
 * compliance with the License. You may obtain a copy of the License at
 * https://opensource.org/license/cpal-1-0.
 * The Original Code is mpmc-lean. The Initial Developer is Mohammad Mahdi
 * Abdollahpour. See LICENSE and NOTICE.
 */
#ifndef MPMC_SHM_TEST_HOOKS_H // NOLINT(llvm-header-guard): the preferred guard embeds the checkout path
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

/* Install a callback invoked in mpmc_shm_try_recv after the data queue
 * reports empty on a retired handle, immediately before its single re-probe.
 * A test uses it to publish a descriptor between the two probes. */
void mpmc_shm_test_set_retired_reprobe_hook(void (*hook)(mpmc_shm *));

uint64_t mpmc_shm_test_mapping_base(const mpmc_shm *channel);
uint64_t mpmc_shm_test_mapping_bytes(const mpmc_shm *channel);

/* Zero the frozen ownership-prefix magic, simulating a creator death before
 * the prefix commit.  The object becomes a manual-recovery case. */
void mpmc_shm_test_corrupt_prefix(mpmc_shm *channel);

/* Overwrite the versioned header's kernel_abi field, for attach-gate tests.
 * Call with the value from mpmc_shm_kernel_abi() to restore. */
void mpmc_shm_test_set_kernel_abi(mpmc_shm *channel, uint32_t value);

/* Overwrite the versioned header's kernel_abi64 field, for attach-gate tests.
 * Call with the value from mpmc_shm_kernel_abi64() to restore. */
void mpmc_shm_test_set_kernel_abi64(mpmc_shm *channel, uint64_t value);

/* Compute the internal POSIX shm name used for a public name.  `out` must
 * have room for the 40-byte internal name buffer. */
mpmc_shm_status mpmc_shm_test_internal_name(const char *name, char *out,
                                            size_t cap);

/* Copy the anchor sidecar directory and file names for inspection. */
mpmc_shm_status mpmc_shm_test_sidecar_paths(const mpmc_shm *channel, char *dir,
                                            size_t dir_cap, char *lock,
                                            size_t lock_cap, char *live,
                                            size_t live_cap);

/*
 * Deterministic creator-crash injection.  A process arms a point, then calls
 * mpmc_shm_connect; when the creator reaches that point it terminates with
 * _exit(MPMC_SHM_TEST_CRASH_EXIT_BASE + point).  The kernel releases every
 * descriptor and flock, which is exactly the abrupt-death model.  The default
 * is MPMC_SHM_TEST_CRASH_NONE, so unarmed test runs are unaffected.
 */
typedef enum mpmc_shm_test_crash_point {
  MPMC_SHM_TEST_CRASH_NONE = 0,
  MPMC_SHM_TEST_CRASH_AFTER_LIVE_WRITE = 1,
  MPMC_SHM_TEST_CRASH_AFTER_SHM_OPEN = 2,
  MPMC_SHM_TEST_CRASH_AFTER_FTRUNCATE = 3,
  /* Linux: after posix_fallocate of the prefix page.  Other platforms: the
   * equivalent pre-prefix reservation point (there is no fallocate). */
  MPMC_SHM_TEST_CRASH_AFTER_PREFIX_FALLOCATE = 4,
  MPMC_SHM_TEST_CRASH_AFTER_PREFIX_COMMIT = 5,
  MPMC_SHM_TEST_CRASH_AFTER_FREE_QUEUE_SEED = 6,
  MPMC_SHM_TEST_CRASH_AFTER_HEADER_MAGIC = 7,
  /* Abrupt death immediately after a successful requeue push returns.  The
   * push already advanced the data hint; this point is after the whole native
   * requeue call, not between its cell CAS and hint CAS. */
  MPMC_SHM_TEST_CRASH_AFTER_REQUEUE = 8
} mpmc_shm_test_crash_point;

enum { MPMC_SHM_TEST_CRASH_EXIT_BASE = 100 };

void mpmc_shm_test_set_crash_point(int point);

/* Force shm_open(O_CREAT|O_EXCL) to report EEXIST without creating an object. */
void mpmc_shm_test_arm_shm_open_eexist(int enabled);

/* Force the Linux prefix/remainder posix_fallocate calls to report ENOSPC. */
void mpmc_shm_test_arm_fallocate_failure(int enabled);

/* Force the data-queue publication horizon to zero for the next push.  The
 * channel must not be used for normal traffic afterward; this exists only to
 * exercise the accepted requeue EXHAUSTED path. */
void mpmc_shm_test_exhaust_data_queue(mpmc_shm *channel);

/* Restore channel, data-queue, and free-queue publication horizons to their
 * initial (1 << 63) - slots value after mpmc_shm_test_exhaust_data_queue. */
void mpmc_shm_test_restore_limits(mpmc_shm *channel);

/* Test-only count of mpmc_shm_release entries since the last reset.  This
 * distinguishes a skipped release from a release that failed. */
uint64_t mpmc_shm_test_release_attempts(void);
void mpmc_shm_test_reset_release_attempts(void);

/* Expose the production layout arithmetic for the golden layout table. */
typedef struct mpmc_shm_test_layout {
  uint64_t slots;
  uint64_t slot_size;
  uint64_t slot_stride;
  uint64_t data_off;
  uint64_t dataq_off;
  uint64_t freeq_off;
  uint64_t dataq_bytes;
  uint64_t freeq_bytes;
  uint64_t total_bytes;
} mpmc_shm_test_layout;

mpmc_shm_status mpmc_shm_test_compute_layout(uint64_t slots, uint64_t slot_size,
                                             mpmc_shm_test_layout *out);

/* Expose the production public-name validator for a source-level harness. */
mpmc_shm_status mpmc_shm_test_validate_name(const char *name);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif // MPMC_SHM_TEST_HOOKS_H
