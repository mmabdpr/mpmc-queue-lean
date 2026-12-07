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
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#define CAPACITY UINT64_C(1024)
enum { EXTRA_ROUNDS = 4U };

__attribute__((format(printf, 2, 3))) static int fail(mpmc_queue *queue,
                                                      const char *format, ...) {
  // NOLINTNEXTLINE(cppcoreguidelines-init-variables): va_start initializes the list; C has no portable initializer for va_list
  va_list args;
  va_start(args, format);
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): writes a fixed prefix to a stdio stream, not a caller buffer; Annex-K fprintf_s is unavailable on Linux and macOS
  const int prefix_failed = fprintf(stderr, "01_job_queue: ") < 0;
  const int message_failed =
      !prefix_failed && vfprintf(stderr, format, args) < 0;
  va_end(args);
  if (prefix_failed || message_failed || fputc('\n', stderr) == EOF) {
    abort(); // NOLINT(misc-include-cleaner): macOS SDK model does not map <stdlib.h> to abort
  }
  mpmc_destroy(queue);
  return 1;
}

#define FAIL(...) return fail(queue, __VA_ARGS__)

static int fill_initial(mpmc_queue *queue) {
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
  return 0;
}

static int drain_initial(mpmc_queue *queue) {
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
  return 0;
}

static int check_empty(mpmc_queue *queue) {
  /* Empty: pop must fail and must not modify the output value. */
  uint64_t value = UINT64_MAX;
  if (mpmc_pop(queue, &value)) {
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): the FAIL macro checks fprintf's return; the destination is stderr; Annex-K fprintf_s is unavailable on Linux and macOS
    FAIL("pop from an empty queue succeeded");
  }
  if (value != UINT64_MAX) {
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): the FAIL macro checks fprintf's return; the destination is stderr; Annex-K fprintf_s is unavailable on Linux and macOS
    FAIL("failed pop modified the output value");
  }
  return 0;
}

static int run_wrap_round(mpmc_queue *queue, unsigned round) {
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
  return 0;
}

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

  if (fill_initial(queue) != 0 || drain_initial(queue) != 0 ||
      check_empty(queue) != 0) {
    return 1;
  }

  /* Wrap the ring several times in full-capacity batches. */
  for (unsigned round = 0; round < EXTRA_ROUNDS; ++round) {
    if (run_wrap_round(queue, round) != 0) {
      return 1;
    }
  }

  const uint64_t total = CAPACITY + (uint64_t)EXTRA_ROUNDS * CAPACITY;
  mpmc_destroy(queue);
  printf("01_job_queue: ok (%" PRIu64 " jobs, FIFO/full/empty verified)\n",
         total);
  return 0;
}
