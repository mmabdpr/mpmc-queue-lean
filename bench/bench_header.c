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
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

/*
 * C header-only benchmark.
 *
 * `mpmc.h` is self-contained: the four public functions are `static inline`
 * and include the generated kernel, so this benchmark is the non-LTO
 * deployment path.
 */
#include "mpmc.h"

#include <inttypes.h>
#if defined(__x86_64__)
#include <immintrin.h>
#elif defined(__aarch64__)
#include <arm_acle.h>
#endif
#include <limits.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

typedef struct worker {
  mpmc_queue *q;
  uint64_t count;
  uint64_t base;
  atomic_int *ready;
  atomic_bool *start;
  int is_producer;
} worker;

static inline void spin_pause(void) {
#if defined(__x86_64__)
  _mm_pause();
#elif defined(__aarch64__)
  __yield();
#endif
}

static void *run_worker(void *arg) {
  worker *worker_context = (worker *)arg;
  atomic_fetch_add_explicit(worker_context->ready, 1, memory_order_release);
  while (!atomic_load_explicit(worker_context->start, memory_order_acquire)) {
    spin_pause();
  }

  if (worker_context->is_producer) {
    for (uint64_t i = 0; i < worker_context->count; ++i) {
      while (!mpmc_push(worker_context->q, worker_context->base + i)) {
        spin_pause();
      }
    }
  } else {
    uint64_t value = 0;
    for (uint64_t i = 0; i < worker_context->count; ++i) {
      while (!mpmc_pop(worker_context->q, &value)) {
        spin_pause();
      }
    }
  }
  return NULL;
}

static const double kNanosecondsPerSecond = 1e9;
static const double kMicrosecondsPerSecond = 1e6;

static double now_seconds(void) {
  struct timespec wait_time;
  // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <time.h> to CLOCK_MONOTONIC
  clock_gettime(CLOCK_MONOTONIC, &wait_time);
  return (double)wait_time.tv_sec +
         (double)wait_time.tv_nsec / kNanosecondsPerSecond;
}

int main(int argc, char **argv) {
  const uint64_t producers = argc > 1 ? strtoull(argv[1], NULL, 10) : 1;
  const uint64_t consumers = argc > 2 ? strtoull(argv[2], NULL, 10) : 1;
  const uint64_t per_producer =
      argc > 3 ? strtoull(argv[3], NULL, 10) : 5000000;
  const uint64_t capacity = argc > 4 ? strtoull(argv[4], NULL, 10) : 4096;

  if (producers == 0 || consumers == 0 || per_producer == 0) {
    (void)fputs("producers, consumers, and work must be positive\n", stderr);
    return 1;
  }
  if (producers > UINT64_MAX / per_producer) {
    (void)fputs("work size overflows\n", stderr);
    return 1;
  }
  if (producers > UINT64_MAX - consumers) {
    (void)fputs("thread count overflows\n", stderr);
    return 1;
  }
  const uint64_t thread_count = producers + consumers;
  if (thread_count > (uint64_t)INT_MAX ||
      // 32-bit size_t overflow guard for the pthread_t-sized worker table.
      // NOLINTNEXTLINE(misc-redundant-expression, misc-include-cleaner): 32-bit size_t overflow guard; macOS SDK header model does not map <pthread.h> to pthread_t
      thread_count > SIZE_MAX / sizeof(pthread_t) ||
      thread_count > SIZE_MAX / sizeof(worker)) {
    (void)fputs("thread count too large\n", stderr);
    return 1;
  }

  mpmc_queue *queue = mpmc_create(capacity);
  if (queue == NULL) {
    (void)fputs("create failed\n", stderr);
    return 1;
  }

  const uint64_t total = producers * per_producer;
  const uint64_t per_consumer = total / consumers;
  const uint64_t remainder = total % consumers;

  atomic_int ready = 0;
  atomic_bool start = false;
  pthread_t *threads =
      (pthread_t *)calloc((size_t)thread_count, sizeof(pthread_t));
  worker *args = (worker *)calloc((size_t)thread_count, sizeof(worker));
  if (threads == NULL || args == NULL) {
    (void)fputs("allocation failed\n", stderr);
    free((void *)threads);
    free(args);
    mpmc_destroy(queue);
    return 1;
  }

  uint64_t count = 0;
  for (uint64_t producer_index = 0; producer_index < producers;
       ++producer_index) {
    args[count].q = queue;
    args[count].count = per_producer;
    args[count].base = producer_index * per_producer;
    args[count].ready = &ready;
    args[count].start = &start;
    args[count].is_producer = 1;
    if (pthread_create(&threads[count], NULL, run_worker, &args[count]) != 0) {
      (void)fputs("pthread_create failed\n", stderr);
      /* `_Exit` is async-signal-safe; `exit` would run shared atexit/stdio
       * state while the already-started workers are still running. */
      // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <stdlib.h> to _Exit
      _Exit(1);
    }
    ++count;
  }
  for (uint64_t consumer_index = 0; consumer_index < consumers;
       ++consumer_index) {
    args[count].q = queue;
    args[count].count = per_consumer + (consumer_index < remainder ? 1 : 0);
    args[count].base = 0;
    args[count].ready = &ready;
    args[count].start = &start;
    args[count].is_producer = 0;
    if (pthread_create(&threads[count], NULL, run_worker, &args[count]) != 0) {
      (void)fputs("pthread_create failed\n", stderr);
      /* `_Exit` is async-signal-safe; `exit` would run shared atexit/stdio
       * state while the already-started workers are still running. */
      _Exit(1);
    }
    ++count;
  }

  while (atomic_load_explicit(&ready, memory_order_acquire) !=
         (int)thread_count) {
    spin_pause();
  }

  const double begin = now_seconds();
  atomic_store_explicit(&start, true, memory_order_release);
  for (uint64_t i = 0; i < count; ++i) {
    pthread_join(threads[i], NULL);
  }
  const double seconds = now_seconds() - begin;

  printf("%" PRIu64 "P/%" PRIu64 "C cap %" PRIu64 ": %" PRIu64
         " values in %.3f s, %.1f M transfers/s, %.2f ns/transfer\n",
         producers, consumers, capacity, total, seconds,
         (double)total / seconds / kMicrosecondsPerSecond,
         seconds * kNanosecondsPerSecond / (double)total);

  free((void *)threads);
  free(args);
  mpmc_destroy(queue);
  return 0;
}
