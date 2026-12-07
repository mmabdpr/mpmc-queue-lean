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
#ifndef MPMC_TEST_UTIL_H // NOLINT(llvm-header-guard): the preferred guard embeds the checkout path
#define MPMC_TEST_UTIL_H

#include <stdio.h>
#include <stdlib.h>

/*
 * Shared assertion helper for the C tests. Each translation unit gets its own
 * failure counter.
 */
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables): per-translation-unit test failure counter is intentionally mutable
static int failures = 0;

/* A failed diagnostic write would hide the failure itself; stop instead. */
static inline void mpmc_test_require_write(int result) {
  if (result < 0) {
    abort();
  }
}

/* Format a test name or path, but never accept silent truncation.  The macro
 * keeps the format literal at the call site so -Wformat checks still apply. */
#define mpmc_test_format(out, cap, ...)                                        \
  do {                                                                         \
    size_t mpmc_cap = (cap);                                                   \
    int mpmc_written = snprintf((out), mpmc_cap, __VA_ARGS__);                 \
    if (mpmc_written < 0 || (size_t)mpmc_written >= mpmc_cap) {                \
      mpmc_test_require_write(fputs("FAIL: test format truncated\n", stderr)); \
      abort();                                                                 \
    }                                                                          \
  } while (0)

/* One reporting call site keeps the Annex-K exemption auditable and local. */
static inline void mpmc_test_fail(const char *file, int line,
                                  const char *condition) {
  mpmc_test_require_write(
      // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): mpmc_test_require_write checks the return; the destination is stderr; Annex-K fprintf_s is unavailable on Linux and macOS
      fprintf(stderr, "FAIL %s:%d: %s\n", file, line, condition));
}

#define CHECK(cond)                                                            \
  do {                                                                         \
    if (!(cond)) {                                                             \
      mpmc_test_fail(__FILE__, __LINE__, #cond);                               \
      ++failures;                                                              \
    }                                                                          \
  } while (0)

#endif // MPMC_TEST_UTIL_H
