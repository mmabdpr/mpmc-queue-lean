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
 * Concurrent exhaustion test.  Several threads race to publish into a queue
 * whose horizon is small enough to reach; exactly `limit` pushes may succeed,
 * and every successful value must be drained exactly once.
 */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "mpmc.h"
#include "mpmc/detail/impl.h"

#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

enum { THREADS = 4, PER_THREAD = 100, LIMIT = 200, CAPACITY = 256 };

typedef struct {
  mpmc_queue *q;
  _Atomic uint32_t *counts;
  _Atomic uint64_t *successes;
  uint64_t base;
} push_arg;

static void *push_main(void *opaque) {
  push_arg *arg = (push_arg *)opaque;
  uint64_t index = 0;
  while (index < PER_THREAD) {
    const uint64_t value = arg->base + index;
    uint64_t sequence = 0;
    const uint64_t status =
        mpmc_kernel_push(arg->q, arg->q->capacity, arg->q->mask, arg->q->limit,
                         value, &sequence);
    if (status == MPMC_KERNEL_EXHAUSTED) {
      return NULL;
    }
    if (status == MPMC_KERNEL_OK) {
      atomic_fetch_add_explicit(arg->counts + value, 1, memory_order_relaxed);
      atomic_fetch_add_explicit(arg->successes, 1, memory_order_acq_rel);
      ++index;
    } else {
      sched_yield(); /* FULL */
    }
  }
  return NULL;
}

int main(void) {
  /* Stress test: fixture creation and thread startup are the Arrange phase;
   * the concurrent pushes, joins, and drain loop are the Act; the published
   * and drained-value assertions run once all operations have finished. */
  /* Capacity exceeds LIMIT, so only the horizon stops pushes. */
  const mpmc_new_geometry geometry = {CAPACITY, LIMIT};
  mpmc_queue *queue = mpmc_new(geometry);
  if (queue == NULL) {
    (void)fputs("exhaustion: create failed\n", stderr);
    return 1;
  }
  const uint64_t total_attempts = (uint64_t)THREADS * PER_THREAD;
  _Atomic uint32_t *counts =
      (_Atomic uint32_t *)calloc((size_t)total_attempts, sizeof(*counts));
  if (counts == NULL) {
    (void)fputs("exhaustion: allocation failed\n", stderr);
    mpmc_destroy(queue);
    return 1;
  }
  _Atomic uint64_t successes = 0;
  // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <pthread.h> to pthread_t
  pthread_t threads[THREADS];
  push_arg args[THREADS];
  for (uint64_t i = 0; i < THREADS; ++i) {
    args[i].q = queue;
    args[i].counts = counts;
    args[i].successes = &successes;
    args[i].base = i * PER_THREAD;
    if (pthread_create(&threads[i], NULL, push_main, &args[i]) != 0) {
      (void)fputs("exhaustion: pthread_create failed\n", stderr);
      /* `_Exit` is async-signal-safe; `exit` would run shared atexit/stdio
       * state while the already-started pushers are still running. */
      // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <stdlib.h> to _Exit
      _Exit(1);
    }
  }
  for (uint64_t i = 0; i < THREADS; ++i) {
    pthread_join(threads[i], NULL);
  }

  uint64_t popped = 0;
  bool bad_drained_value = false;
  for (;;) {
    uint64_t value = 0;
    if (!mpmc_pop(queue, &value)) {
      break;
    }
    if (value >= total_attempts ||
        atomic_load_explicit(counts + value, memory_order_relaxed) != 1) {
      bad_drained_value = true;
      break;
    }
    ++popped;
  }

  const uint64_t published =
      atomic_load_explicit(&successes, memory_order_acquire);
  free(counts);
  mpmc_destroy(queue);

  if (published != LIMIT) {
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): writes one fixed-format diagnostic to a stdio stream, not a caller buffer; Annex-K fprintf_s is unavailable on Linux and macOS
    (void)fprintf(stderr, "exhaustion: published %llu, expected %d\n",
                  (unsigned long long)published, LIMIT);
    return 1;
  }
  if (bad_drained_value) {
    (void)fputs("exhaustion: bad drained value\n", stderr);
    return 1;
  }
  printf("exhaustion: %llu published, %llu drained\n",
         (unsigned long long)published, (unsigned long long)popped);
  return popped == LIMIT ? 0 : 1;
}
