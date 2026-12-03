/*
 * Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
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

#define CHECK_STATUS(expr, expected)                                           \
  do {                                                                         \
    mpmc_shm_status status_ = (expr);                                          \
    if (status_ != (expected)) {                                               \
      mpmc_test_require_write(                                                 \
          fprintf(stderr, "FAIL %s:%d: %s = %d (%s), expected %d\n", __FILE__, \
                  __LINE__, #expr, (int)status_, mpmc_shm_strerror(status_),   \
                  (int)(expected)));                                           \
      ++failures;                                                              \
    }                                                                          \
  } while (0)

typedef struct mpmc_test_geometry {
  uint64_t slots;
  uint64_t slot_size;
} mpmc_test_geometry;

static inline mpmc_shm_config mpmc_test_config(mpmc_test_geometry geometry) {
  mpmc_shm_config cfg;
  memset(&cfg, 0, sizeof(cfg));
  cfg.size = (uint32_t)sizeof(cfg);
  cfg.peers = MPMC_SHM_PEERS_SAME_UID;
  cfg.slots = geometry.slots;
  cfg.slot_size = geometry.slot_size;
  return cfg;
}

static inline void mpmc_test_name(char *out, size_t cap, const char *prefix,
                                  const char *suffix) {
  (void)snprintf(out, cap, "%s-%ld-%s", prefix, (long)getpid(), suffix);
}

#endif /* MPMC_TEST_SHM_UTIL_H */
