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
#ifndef MPMC_TEST_UTIL_H
#define MPMC_TEST_UTIL_H

#include <stdio.h>
#include <stdlib.h>

/*
 * Shared assertion helper for the C tests. Each translation unit gets its own
 * failure counter.
 */
static int failures = 0;

/* A failed diagnostic write would hide the failure itself; stop instead. */
static inline void mpmc_test_require_write(int result) {
  if (result < 0) {
    abort();
  }
}

/* One reporting call site keeps the Annex-K exemption auditable and local. */
static inline void mpmc_test_fail(const char *file, int line,
                                  const char *condition) {
  mpmc_test_require_write(
      // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): C11 Annex-K `_s` variants are unavailable on Linux and macOS
      fprintf(stderr, "FAIL %s:%d: %s\n", file, line, condition));
}

#define CHECK(cond)                                                            \
  do {                                                                         \
    if (!(cond)) {                                                             \
      mpmc_test_fail(__FILE__, __LINE__, #cond);                               \
      ++failures;                                                              \
    }                                                                          \
  } while (0)

#endif /* MPMC_TEST_UTIL_H */
