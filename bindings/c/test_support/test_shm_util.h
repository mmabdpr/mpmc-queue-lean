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
#ifndef MPMC_TEST_SHM_UTIL_H
#define MPMC_TEST_SHM_UTIL_H

#include "mpmc/shm.h"

#include "test_util.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

/* One reporting call site keeps the Annex-K exemption auditable and local. */
static inline void mpmc_test_fail_status(const char *file, int line,
                                         const char *expression,
                                         mpmc_shm_status status,
                                         mpmc_shm_status expected) {
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): C11 Annex-K `_s` variants are unavailable on Linux and macOS
  mpmc_test_require_write(fprintf(
      stderr, "FAIL %s:%d: %s = %d (%s), expected %d\n", file, line, expression,
      (int)status, mpmc_shm_strerror(status), (int)expected));
}

#define CHECK_STATUS(expr, expected)                                           \
  do {                                                                         \
    mpmc_shm_status status_ = (expr);                                          \
    if (status_ != (expected)) {                                               \
      mpmc_test_fail_status(__FILE__, __LINE__, #expr, status_, (expected));   \
      ++failures;                                                              \
    }                                                                          \
  } while (0)

typedef struct mpmc_test_geometry {
  uint64_t slots;
  uint64_t slot_size;
} mpmc_test_geometry;

static inline mpmc_shm_config mpmc_test_config(mpmc_test_geometry geometry) {
  mpmc_shm_config cfg;
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): C11 Annex-K `_s` variants are unavailable on Linux and macOS
  memset(&cfg, 0, sizeof(cfg));
  cfg.size = (uint32_t)sizeof(cfg);
  cfg.peers = MPMC_SHM_PEERS_SAME_UID;
  cfg.slots = geometry.slots;
  cfg.slot_size = geometry.slot_size;
  return cfg;
}

static inline void mpmc_test_name(char *out, size_t cap, const char *prefix,
                                  const char *suffix) {
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): C11 Annex-K `_s` variants are unavailable on Linux and macOS
  (void)snprintf(out, cap, "%s-%ld-%s", prefix, (long)getpid(), suffix);
}

#endif /* MPMC_TEST_SHM_UTIL_H */
