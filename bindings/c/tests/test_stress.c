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
 * AAA exception: this is a stress test. Producer and consumer workers perform
 * the exercised operations and validate each value as it is observed. Setup,
 * thread startup, joining, and the final discrepancy checks stay outside the
 * worker loop.
 */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include <inttypes.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

#ifdef MPMC_TEST_USE_LIBRARY
typedef struct mpmc_queue mpmc_queue;
extern mpmc_queue *mpmc_create(uint64_t capacity);
extern void mpmc_destroy(mpmc_queue *queue);
extern bool mpmc_push(mpmc_queue *queue, uint64_t value);
extern bool mpmc_pop(mpmc_queue *queue, uint64_t *value);
#else
#include "mpmc.h"
#endif

typedef struct {
  mpmc_queue *q;
  uint64_t first;
  uint64_t per_producer;
  uint64_t *payload;
} producer_arg;

typedef struct {
  mpmc_queue *q;
  _Atomic uint32_t *counts;
  _Atomic uint64_t *consumed;
  uint64_t total;
  uint64_t producers;
  uint64_t consumers;
  uint64_t per_producer;
  uint64_t expected;
  uint64_t *payload;
  uint64_t *last; /* per-consumer last value seen for each producer */
} consumer_arg;

static void *producer_main(void *opaque) {
  producer_arg *arg = (producer_arg *)opaque;
  for (uint64_t i = 0; i < arg->per_producer; ++i) {
    const uint64_t value = arg->first + i;
    arg->payload[value] = value ^ UINT64_C(0x9e3779b97f4a7c15);
    while (!mpmc_push(arg->q, value)) {
      sched_yield();
    }
  }
  return NULL;
}

static void check_consumed_value(const consumer_arg *arg, uint64_t value) {
  if (value >= arg->total) {
    (void)fputs("consumer: value out of range\n", stderr);
    // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <stdlib.h> to abort
    abort();
  }
  if (arg->payload[value] != (value ^ UINT64_C(0x9e3779b97f4a7c15))) {
    (void)fputs("consumer: payload publication violation\n", stderr);
    abort();
  }
}

static void check_producer_order(consumer_arg *arg, uint64_t value) {
  const uint64_t producer = value / arg->per_producer;
  if (producer >= arg->producers ||
      (arg->last[producer] != UINT64_MAX && value <= arg->last[producer])) {
    (void)fputs("consumer: per-producer order violation\n", stderr);
    abort();
  }
  arg->last[producer] = value;
}

static void check_single_fifo(consumer_arg *arg, uint64_t value) {
  if (arg->producers == 1 && arg->consumers == 1) {
    if (value != arg->expected) {
      // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): writes one fixed-format diagnostic to a stdio stream, not a caller buffer; Annex-K fprintf_s is unavailable on Linux and macOS
      (void)fprintf(stderr,
                    "consumer: FIFO violation: got %" PRIu64
                    ", expected %" PRIu64 "\n",
                    value, arg->expected);
      abort();
    }
    ++arg->expected;
  }
}

static int consume_value(consumer_arg *arg, uint64_t value) {
  check_consumed_value(arg, value);
  check_producer_order(arg, value);
  check_single_fifo(arg, value);
  atomic_fetch_add_explicit(&arg->counts[value], 1, memory_order_relaxed);
  const uint64_t done =
      atomic_fetch_add_explicit(arg->consumed, 1, memory_order_acq_rel) + 1;
  return done == arg->total;
}

static void *consumer_main(void *opaque) {
  consumer_arg *arg = (consumer_arg *)opaque;
  for (;;) {
    uint64_t value = 0;
    if (mpmc_pop(arg->q, &value)) {
      if (consume_value(arg, value)) {
        return NULL;
      }
    } else if (atomic_load_explicit(arg->consumed, memory_order_acquire) >=
               arg->total) {
      return NULL;
    } else {
      sched_yield();
    }
  }
}

static const double kNanosecondsToSeconds = 1e-9;

static double now_seconds(void) {
  struct timespec wait_time;
  // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <time.h> to CLOCK_MONOTONIC
  clock_gettime(CLOCK_MONOTONIC, &wait_time);
  return (double)wait_time.tv_sec +
         (double)wait_time.tv_nsec * kNanosecondsToSeconds;
}

enum { MAX_TOTAL_SHIFT = 32 };

struct stress_config {
  uint64_t producers;
  uint64_t consumers;
  uint64_t per_producer;
  uint64_t capacity;
};

static int validate_config(const struct stress_config *cfg, uint64_t *total) {
  if (cfg->producers == 0 || cfg->consumers == 0 || cfg->per_producer == 0) {
    (void)fputs("stress: producers, consumers, and work must be positive\n",
                stderr);
    return 1;
  }
  if (cfg->producers > UINT64_MAX / cfg->per_producer) {
    (void)fputs("stress: work size overflows\n", stderr);
    return 1;
  }
  // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <pthread.h> to pthread_t
  if (cfg->producers > SIZE_MAX / sizeof(pthread_t) ||
      cfg->consumers > SIZE_MAX / sizeof(pthread_t) ||
      cfg->producers > SIZE_MAX / sizeof(producer_arg) ||
      cfg->consumers > SIZE_MAX / sizeof(consumer_arg) ||
      (cfg->consumers != 0 &&
       cfg->producers > SIZE_MAX / cfg->consumers / sizeof(uint64_t))) {
    (void)fputs("stress: thread count too large\n", stderr);
    return 1;
  }
  *total = cfg->producers * cfg->per_producer;
  if (*total > (UINT64_C(1) << (unsigned)MAX_TOTAL_SHIFT)) {
    (void)fputs("stress: total too large\n", stderr);
    return 1;
  }
  return 0;
}

static void join_workers(pthread_t *prod, uint64_t producers, pthread_t *cons,
                         uint64_t consumers) {
  for (uint64_t producer_index = 0; producer_index < producers;
       ++producer_index) {
    pthread_join(prod[producer_index], NULL);
  }
  for (uint64_t consumer_index = 0; consumer_index < consumers;
       ++consumer_index) {
    pthread_join(cons[consumer_index], NULL);
  }
}

struct discrepancy {
  uint64_t missing;
  uint64_t duplicates;
};

static struct discrepancy count_discrepancies(const _Atomic uint32_t *counts,
                                              uint64_t total) {
  struct discrepancy result = {0, 0};
  for (uint64_t i = 0; i < total; ++i) {
    const uint32_t count =
        atomic_load_explicit(&counts[i], memory_order_relaxed);
    if (count == 0) {
      ++result.missing;
    } else if (count != 1) {
      result.duplicates += count - 1;
    }
  }
  return result;
}

int main(int argc, char **argv) {
  const struct stress_config cfg = {
      argc > 1 ? strtoull(argv[1], NULL, 10) : 2,
      argc > 2 ? strtoull(argv[2], NULL, 10) : 2,
      argc > 3 ? strtoull(argv[3], NULL, 10) : 250000,
      argc > 4 ? strtoull(argv[4], NULL, 10) : 1024,
  };
  const uint64_t producers = cfg.producers;
  const uint64_t consumers = cfg.consumers;
  const uint64_t per_producer = cfg.per_producer;
  const uint64_t capacity = cfg.capacity;
  uint64_t total = 0;
  if (validate_config(&cfg, &total) != 0) {
    return 1;
  }

  mpmc_queue *queue = mpmc_create(capacity);
  if (queue == NULL) {
    (void)fputs("stress: create failed\n", stderr);
    return 1;
  }

  _Atomic uint32_t *counts =
      // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <stddef.h> to size_t
      (_Atomic uint32_t *)calloc((size_t)total, sizeof(*counts));
  if (counts == NULL) {
    (void)fputs("stress: allocation failed\n", stderr);
    mpmc_destroy(queue);
    return 1;
  }

  _Atomic uint64_t consumed = 0;
  uint64_t *payload = (uint64_t *)calloc((size_t)total, sizeof(uint64_t));
  if (payload == NULL) {
    (void)fputs("stress: payload allocation failed\n", stderr);
    free(counts);
    mpmc_destroy(queue);
    return 1;
  }
  const size_t last_count = (size_t)(consumers * producers);
  uint64_t *last = (uint64_t *)malloc(last_count * sizeof(uint64_t));
  if (last == NULL) {
    (void)fputs("stress: last-value allocation failed\n", stderr);
    free(payload);
    free(counts);
    mpmc_destroy(queue);
    return 1;
  }
  for (size_t i = 0; i < last_count; ++i) {
    last[i] = UINT64_MAX;
  }
  pthread_t *prod = (pthread_t *)calloc((size_t)producers, sizeof(pthread_t));
  pthread_t *cons = (pthread_t *)calloc((size_t)consumers, sizeof(pthread_t));
  producer_arg *pargs =
      (producer_arg *)calloc((size_t)producers, sizeof(producer_arg));
  consumer_arg *cargs =
      (consumer_arg *)calloc((size_t)consumers, sizeof(consumer_arg));
  if (prod == NULL || cons == NULL || pargs == NULL || cargs == NULL) {
    (void)fputs("stress: thread allocation failed\n", stderr);
    free((void *)prod);
    free((void *)cons);
    free(pargs);
    free(cargs);
    free(counts);
    free(payload);
    free(last);
    mpmc_destroy(queue);
    return 1;
  }

  for (uint64_t producer_index = 0; producer_index < producers;
       ++producer_index) {
    pargs[producer_index].q = queue;
    pargs[producer_index].first = producer_index * per_producer;
    pargs[producer_index].per_producer = per_producer;
    pargs[producer_index].payload = payload;
    if (pthread_create(&prod[producer_index], NULL, producer_main,
                       &pargs[producer_index]) != 0) {
      (void)fputs("stress: pthread_create failed\n", stderr);
      /* `_Exit` is async-signal-safe; `exit` would run shared atexit/stdio
       * state while the already-started producers are still running. */
      // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <stdlib.h> to _Exit
      _Exit(1);
    }
  }
  for (uint64_t consumer_index = 0; consumer_index < consumers;
       ++consumer_index) {
    cargs[consumer_index].q = queue;
    cargs[consumer_index].counts = counts;
    cargs[consumer_index].consumed = &consumed;
    cargs[consumer_index].total = total;
    cargs[consumer_index].producers = producers;
    cargs[consumer_index].consumers = consumers;
    cargs[consumer_index].per_producer = per_producer;
    cargs[consumer_index].expected = 0;
    cargs[consumer_index].payload = payload;
    cargs[consumer_index].last = last + (size_t)(consumer_index * producers);
    if (pthread_create(&cons[consumer_index], NULL, consumer_main,
                       &cargs[consumer_index]) != 0) {
      (void)fputs("stress: pthread_create failed\n", stderr);
      /* `_Exit` is async-signal-safe; `exit` would run shared atexit/stdio
       * state while the already-started threads are still running. */
      _Exit(1);
    }
  }

  const double start = now_seconds();
  join_workers(prod, producers, cons, consumers);
  const double elapsed = now_seconds() - start;

  const struct discrepancy difference = count_discrepancies(counts, total);
  const uint64_t missing = difference.missing;
  const uint64_t duplicates = difference.duplicates;

  const double rate = (double)total / elapsed / 1e6;
  printf("stress: %" PRIu64 "P/%" PRIu64 "C, %" PRIu64 " values, cap %" PRIu64
         ", %.3f s, %.1f Mops/s, missing %" PRIu64 ", duplicate %" PRIu64 "\n",
         producers, consumers, total, capacity, elapsed, rate, missing,
         duplicates);

  free(pargs);
  free(cargs);
  free((void *)prod);
  free((void *)cons);
  free(counts);
  free(payload);
  free(last);
  mpmc_destroy(queue);
  return (missing == 0 && duplicates == 0) ? 0 : 1;
}
