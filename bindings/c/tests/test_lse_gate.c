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
#include "mpmc/shm.h"

#include <stdint.h>
#include <stdio.h>

typedef struct mpmc_queue mpmc_queue;

extern mpmc_queue *mpmc_create(uint64_t capacity);
extern void mpmc_destroy(mpmc_queue *queue);

int main(void) {
  mpmc_queue *queue = mpmc_create(4);
  mpmc_shm_config config = {
      .size = sizeof(config),
      .peers = MPMC_SHM_PEERS_SAME_UID,
      .slots = 2,
      .slot_size = 8,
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
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): C11 Annex-K `_s` variants are unavailable on Linux and macOS
    (void)fprintf(stderr, "LSE-unavailable seam did not fail closed\n");
    return 1;
  }
  return 0;
}
