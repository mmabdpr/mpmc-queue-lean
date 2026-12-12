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
/*
 * Test-only fail-closed check for the LSE runtime gate.  The target is
 * compiled for an LSE-capable arm64 and defines MPMC_TEST_LSE_UNAVAILABLE, so
 * the header's runtime query must refuse before any caspal/casal executes.
 *
 * `mpmc_create` is called through the exported C ABI, not the header's
 * `static inline` definition, so this exercises the same entry point as a
 * P/Invoke consumer.
 */
#define MPMC_SHM_ATOMICS 1
#include "mpmc/detail/impl.h"
#include "mpmc/detail/atomics.h"
#include "mpmc/shm.h"

#include <stdint.h>
#include <stdio.h>

extern mpmc_queue *mpmc_create(uint64_t capacity);
extern void mpmc_destroy(mpmc_queue *queue);

#if defined(__APPLE__) && defined(__aarch64__)
static int host_lse_available(void) {
  int value = 0;
  size_t length = sizeof(value);
  if (sysctlbyname("hw.optional.armv8_1_atomics", &value, &length, NULL, 0) !=
      0) {
    return 0;
  }
  return value != 0;
}
#elif defined(__linux__) && defined(__aarch64__)
#include <features.h>
#include <sys/auxv.h>
/* <features.h> provides __GLIBC_PREREQ.  The pinned glibc 2.36 header model
 * gets AT_HWCAP from <sys/auxv.h> without a direct <elf.h> include; the
 * hosted Ubuntu 24.04 model (glibc 2.39) requires <elf.h> directly.  Keep
 * the probe nested so a toolchain without __GLIBC_PREREQ skips it instead
 * of failing to preprocess. */
#if defined(__GLIBC__)
#if __GLIBC_PREREQ(2, 37)
#include <elf.h>
#endif
#endif
#ifndef HWCAP_ATOMICS
#define HWCAP_ATOMICS (1UL << 22)
#endif
static int host_lse_available(void) {
  return (getauxval(AT_HWCAP) & HWCAP_ATOMICS) != 0;
}
#else
static int host_lse_available(void) { return 0; }
#endif

/* Execute the shared-memory atomic hooks directly so their seq_cst fences are
 * exercised; the queue API only calls them with acquire/release orders. */
static int check_lse_seq_cst_hooks(void) {
  if (host_lse_available() == 0) {
    return 0;
  }
  uint64_t word = 0;
  const uint64_t initial = mpmc_load_u64(&word, __ATOMIC_SEQ_CST);
  const mpmc_cas_u64_expected zero = {0};
  const mpmc_cas_u64_desired one = {1};
  const uint64_t first_cas = mpmc_cas_u64(&word, zero, one, __ATOMIC_SEQ_CST);
  const int first_value_ok = word == 1;
  const uint64_t loaded = mpmc_load_u64(&word, __ATOMIC_SEQ_CST);
  const uint64_t second_cas = mpmc_cas_u64(&word, zero, one, __ATOMIC_SEQ_CST);
  const int second_value_ok = word == 1;
  if (initial != 0) {
    return 1;
  }
  if (first_cas != 1 || !first_value_ok) {
    return 1;
  }
  if (loaded != 1) {
    return 1;
  }
  if (second_cas != 0 || !second_value_ok) {
    return 1;
  }
  return 0;
}

int main(void) {
  mpmc_queue *queue = mpmc_create(4);
  mpmc_shm_config config = {
      .size = sizeof(config),
      .peers = MPMC_SHM_PEERS_SAME_UID,
      .slots = 2,
      .slot_size = sizeof(uint64_t),
  };
  mpmc_shm_status status = MPMC_SHM_OK;
  mpmc_shm *channel = mpmc_shm_connect("lse-gate-test", &config, &status);

  printf("queue=%p channel=%p status=%d (%s)\n", (void *)queue, (void *)channel,
         (int)status, mpmc_shm_strerror(status));

  mpmc_destroy(queue);
  if (channel != NULL) {
    mpmc_shm_close(channel);
  }

  if (queue != NULL || channel != NULL || status != MPMC_SHM_UNSUPPORTED) {
    (void)fputs("LSE-unavailable seam did not fail closed\n", stderr);
    return 1;
  }
  if (check_lse_seq_cst_hooks() != 0) {
    (void)fputs("LSE seq_cst atomic hooks failed\n", stderr);
    return 1;
  }
  return 0;
}
