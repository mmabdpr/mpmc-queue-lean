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
 * 01_job_queue -- single-threaded bounded FIFO.
 *
 * Scenario: a dispatcher hands out numeric job IDs through an in-process
 * mpmc queue of capacity 1024 and a worker drains them in order.
 *
 * The queue is filled exactly to capacity, the next push is shown to be
 * rejected (full), then it is drained with FIFO checks and an empty check.
 * Several additional full-capacity rounds make the ring wrap.
 *
 * Run:  bazel test //examples/c:01_job_queue --test_output=all
 *   or: bazel run //examples/c:01_job_queue
 */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "mpmc.h"

#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#define CAPACITY UINT64_C(1024)
enum { EXTRA_ROUNDS = 4U };

#define FAIL(...)                                                                                   \
  do {                                                                                              \
    if (fprintf(stderr, "01_job_queue: " __VA_ARGS__) < 0) {                                        \
      abort(); /* NOLINT(misc-include-cleaner): macOS SDK model does not map <stdlib.h> to abort */ \
    }                                                                                               \
    if (fputc('\n', stderr) == EOF) {                                                               \
      abort();                                                                                      \
    }                                                                                               \
    mpmc_destroy(queue);                                                                            \
    return 1;                                                                                       \
  } while (0)

int main(void) {
  mpmc_queue *queue = mpmc_create(CAPACITY);
  if (queue == NULL) {
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): writes one fixed-format diagnostic to a stdio stream, not a caller buffer; Annex-K fprintf_s is unavailable on Linux and macOS
    (void)fprintf(stderr,
                  "01_job_queue: mpmc_create(%" PRIu64
                  ") failed (invalid capacity or out of memory)\n",
                  CAPACITY);
    return 1;
  }

  /* Fill exactly to capacity. */
  for (uint64_t i = 0; i < CAPACITY; ++i) {
    if (!mpmc_push(queue, i)) {
      // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): the FAIL macro checks fprintf's return; the destination is stderr; Annex-K fprintf_s is unavailable on Linux and macOS
      FAIL("push failed before capacity %" PRIu64 " was reached", CAPACITY);
    }
  }
  if (mpmc_push(queue, CAPACITY)) {
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): the FAIL macro checks fprintf's return; the destination is stderr; Annex-K fprintf_s is unavailable on Linux and macOS
    FAIL("push into a full queue succeeded");
  }

  /* Drain and verify FIFO order. */
  for (uint64_t i = 0; i < CAPACITY; ++i) {
    uint64_t value = UINT64_MAX;
    if (!mpmc_pop(queue, &value)) {
      // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): the FAIL macro checks fprintf's return; the destination is stderr; Annex-K fprintf_s is unavailable on Linux and macOS
      FAIL("pop failed at index %" PRIu64, i);
    }
    if (value != i) {
      // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): the FAIL macro checks fprintf's return; the destination is stderr; Annex-K fprintf_s is unavailable on Linux and macOS
      FAIL("FIFO mismatch: expected %" PRIu64 ", got %" PRIu64, i, value);
    }
  }

  /* Empty: pop must fail and must not modify the output value. */
  {
    uint64_t value = UINT64_MAX;
    if (mpmc_pop(queue, &value)) {
      // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): the FAIL macro checks fprintf's return; the destination is stderr; Annex-K fprintf_s is unavailable on Linux and macOS
      FAIL("pop from an empty queue succeeded");
    }
    if (value != UINT64_MAX) {
      // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): the FAIL macro checks fprintf's return; the destination is stderr; Annex-K fprintf_s is unavailable on Linux and macOS
      FAIL("failed pop modified the output value");
    }
  }

  /* Wrap the ring several times in full-capacity batches. */
  uint64_t total = CAPACITY;
  for (unsigned round = 0; round < EXTRA_ROUNDS; ++round) {
    const uint64_t base = (uint64_t)round * CAPACITY;
    for (uint64_t i = 0; i < CAPACITY; ++i) {
      if (!mpmc_push(queue, base + i)) {
        // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): the FAIL macro checks fprintf's return; the destination is stderr; Annex-K fprintf_s is unavailable on Linux and macOS
        FAIL("round %u: push failed at index %" PRIu64, round, i);
      }
    }
    for (uint64_t i = 0; i < CAPACITY; ++i) {
      uint64_t value = UINT64_MAX;
      if (!mpmc_pop(queue, &value)) {
        // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): the FAIL macro checks fprintf's return; the destination is stderr; Annex-K fprintf_s is unavailable on Linux and macOS
        FAIL("round %u: pop failed at index %" PRIu64, round, i);
      }
      if (value != base + i) {
        // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): the FAIL macro checks fprintf's return; the destination is stderr; Annex-K fprintf_s is unavailable on Linux and macOS
        FAIL("round %u: expected %" PRIu64 ", got %" PRIu64, round, base + i,
             value);
      }
    }
    total += CAPACITY;
  }

  mpmc_destroy(queue);
  printf("01_job_queue: ok (%" PRIu64 " jobs, FIFO/full/empty verified)\n",
         total);
  return 0;
}
