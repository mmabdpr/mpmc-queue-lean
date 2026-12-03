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
 * 02_worker_pool -- two producers and three consumers.
 *
 * Scenario: two producer threads submit unique job IDs (producer 0 owns
 * 0..9999, producer 1 owns 10000..19999) into a shared 256-slot queue.
 * Three consumer threads pop jobs, record the ID, and stop once every job
 * has been claimed.  After joining, every ID must have been seen exactly
 * once: no loss, no duplication, no invented IDs.
 *
 * Shutdown is cooperative but needs no sentinel messages: `remaining` is
 * decremented for each successful pop, so when it reaches zero every job
 * has been delivered.  A consumer that sees an empty queue and a zero
 * `remaining` exits.  `stop` is only used to unwind a thread-creation
 * failure without leaving the already-started threads spinning.
 *
 * Run:  bazel test //examples/c:02_worker_pool --test_output=all
 *   or: bazel run //examples/c:02_worker_pool
 */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "mpmc.h"

#include <inttypes.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PRODUCERS 2u
#define CONSUMERS 3u
#define ITEMS_PER_PRODUCER UINT64_C(10000)
#define TOTAL_ITEMS (PRODUCERS * ITEMS_PER_PRODUCER)
#define CAPACITY UINT64_C(256)

/* `strerror` returns a pointer into a process-global buffer, so concurrent
 * diagnostic paths can overwrite each other's text.  `strerror_r` fills the
 * caller's buffer; glibc returns char* under _GNU_SOURCE and int otherwise. */
static const char *error_text(int error, char *buffer, size_t size) {
#if defined(__GLIBC__) && defined(_GNU_SOURCE)
  const char *text = strerror_r(error, buffer, size);
  if (text != buffer) {
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): C11 Annex-K `_s` variants are unavailable on Linux and macOS
    (void)snprintf(buffer, size, "%s", text);
  }
  return buffer;
#else
  // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <string.h> to strerror_r
  if (strerror_r(error, buffer, size) != 0) {
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): C11 Annex-K `_s` variants are unavailable on Linux and macOS
    (void)snprintf(buffer, size, "errno %d", error);
  }
  return buffer;
#endif
}

typedef struct shared_state {
  mpmc_queue *queue;
  atomic_uint remaining; /* jobs not yet claimed */
  atomic_bool stop;      /* abort flag for thread-creation failure */
  atomic_bool invalid;   /* a consumer popped an out-of-range ID */
  uint32_t *seen;        /* TOTAL_ITEMS entries; one writer per ID */
  uint64_t consumed[CONSUMERS];
} shared_state;

typedef struct producer_arg {
  shared_state *shared;
  uint64_t first_id;
} producer_arg;

typedef struct consumer_arg {
  shared_state *shared;
  unsigned index;
} consumer_arg;

static void *producer_main(void *opaque) {
  producer_arg *arg = opaque;
  shared_state *shared = arg->shared;

  for (uint64_t i = 0; i < ITEMS_PER_PRODUCER; ++i) {
    if (atomic_load_explicit(&shared->stop, memory_order_relaxed)) {
      return NULL;
    }
    const uint64_t job = arg->first_id + i;
    while (!mpmc_push(shared->queue, job)) {
      if (atomic_load_explicit(&shared->stop, memory_order_relaxed)) {
        return NULL;
      }
      sched_yield(); /* queue full: let a consumer run */
    }
  }
  return NULL;
}

static void *consumer_main(void *opaque) {
  consumer_arg *arg = opaque;
  shared_state *shared = arg->shared;

  for (;;) {
    uint64_t job = 0;
    if (mpmc_pop(shared->queue, &job)) {
      if (job < TOTAL_ITEMS) {
        shared->seen[job] += 1U;
      } else {
        atomic_store_explicit(&shared->invalid, true, memory_order_relaxed);
      }
      shared->consumed[arg->index] += 1U;
      atomic_fetch_sub_explicit(&shared->remaining, 1U, memory_order_acq_rel);
      continue;
    }
    if (atomic_load_explicit(&shared->stop, memory_order_relaxed)) {
      return NULL;
    }
    if (atomic_load_explicit(&shared->remaining, memory_order_acquire) == 0) {
      return NULL; /* every job has been popped and recorded */
    }
    sched_yield(); /* empty but producers still have work */
  }
}

// NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <pthread.h> to pthread_t
static void join_all(pthread_t *threads, unsigned count) {
  for (unsigned i = 0; i < count; ++i) {
    (void)pthread_join(threads[i], NULL);
  }
}

int main(void) {
  shared_state shared;
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): C11 Annex-K `_s` variants are unavailable on Linux and macOS
  memset(&shared, 0, sizeof(shared));

  shared.queue = mpmc_create(CAPACITY);
  if (shared.queue == NULL) {
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): C11 Annex-K `_s` variants are unavailable on Linux and macOS
    (void)fprintf(stderr, "02_worker_pool: mpmc_create(%" PRIu64 ") failed\n",
                  CAPACITY);
    return 1;
  }
  shared.seen = calloc((size_t)TOTAL_ITEMS, sizeof(*shared.seen));
  if (shared.seen == NULL) {
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): C11 Annex-K `_s` variants are unavailable on Linux and macOS
    (void)fprintf(stderr, "02_worker_pool: out of memory for the seen table\n");
    mpmc_destroy(shared.queue);
    return 1;
  }
  atomic_init(&shared.remaining, (unsigned)TOTAL_ITEMS);
  atomic_init(&shared.stop, false);
  atomic_init(&shared.invalid, false);

  pthread_t producers[PRODUCERS];
  pthread_t consumers[CONSUMERS];
  producer_arg producer_args[PRODUCERS];
  consumer_arg consumer_args[CONSUMERS];
  unsigned producers_started = 0;
  unsigned consumers_started = 0;
  int rc = 0;

  /* Start consumers first so producers find a drain immediately. */
  for (unsigned i = 0; i < CONSUMERS; ++i) {
    consumer_args[i].shared = &shared;
    consumer_args[i].index = i;
    int err =
        pthread_create(&consumers[i], NULL, consumer_main, &consumer_args[i]);
    if (err != 0) {
      char error[128];
      // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): C11 Annex-K `_s` variants are unavailable on Linux and macOS
      (void)fprintf(stderr, "02_worker_pool: consumer %u: pthread_create: %s\n",
                    i, error_text(err, error, sizeof(error)));
      rc = 1;
      break;
    }
    ++consumers_started;
  }
  if (rc == 0) {
    for (unsigned i = 0; i < PRODUCERS; ++i) {
      producer_args[i].shared = &shared;
      producer_args[i].first_id = (uint64_t)i * ITEMS_PER_PRODUCER;
      int err =
          pthread_create(&producers[i], NULL, producer_main, &producer_args[i]);
      if (err != 0) {
        char error[128];
        // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): C11 Annex-K `_s` variants are unavailable on Linux and macOS
        (void)fprintf(stderr,
                      "02_worker_pool: producer %u: pthread_create: %s\n", i,
                      error_text(err, error, sizeof(error)));
        rc = 1;
        break;
      }
      ++producers_started;
    }
  }

  if (rc != 0) {
    /* Let the threads that do exist leave instead of waiting forever. */
    atomic_store_explicit(&shared.stop, true, memory_order_relaxed);
  }

  join_all(producers, producers_started);
  join_all(consumers, consumers_started);

  if (rc == 0) {
    uint64_t missing = 0;
    uint64_t duplicated = 0;
    for (uint64_t id = 0; id < TOTAL_ITEMS; ++id) {
      if (shared.seen[id] == 0) {
        ++missing;
      } else if (shared.seen[id] > 1) {
        ++duplicated;
      }
    }
    if (missing != 0 || duplicated != 0) {
      // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): C11 Annex-K `_s` variants are unavailable on Linux and macOS
      (void)fprintf(stderr,
                    "02_worker_pool: %" PRIu64 " missing, %" PRIu64
                    " duplicated job ID(s)\n",
                    missing, duplicated);
      rc = 1;
    }
    if (atomic_load_explicit(&shared.invalid, memory_order_relaxed)) {
      // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): C11 Annex-K `_s` variants are unavailable on Linux and macOS
      (void)fprintf(stderr,
                    "02_worker_pool: consumer saw an out-of-range job ID\n");
      rc = 1;
    }
    if (atomic_load_explicit(&shared.remaining, memory_order_relaxed) != 0) {
      // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): C11 Annex-K `_s` variants are unavailable on Linux and macOS
      (void)fprintf(
          stderr, "02_worker_pool: %u job(s) never claimed\n",
          atomic_load_explicit(&shared.remaining, memory_order_relaxed));
      rc = 1;
    }
    uint64_t delivered = 0;
    for (unsigned i = 0; i < CONSUMERS; ++i) {
      delivered += shared.consumed[i];
    }
    if (delivered != TOTAL_ITEMS) {
      // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): C11 Annex-K `_s` variants are unavailable on Linux and macOS
      (void)fprintf(stderr,
                    "02_worker_pool: consumers recorded %" PRIu64
                    " jobs, expected %" PRIu64 "\n",
                    delivered, (uint64_t)TOTAL_ITEMS);
      rc = 1;
    }
  }

  free(shared.seen);
  mpmc_destroy(shared.queue);

  if (rc == 0) {
    printf("02_worker_pool: ok (%u producers, %u consumers, %" PRIu64
           " jobs, exactly-once delivery)\n",
           PRODUCERS, CONSUMERS, (uint64_t)TOTAL_ITEMS);
  }
  return rc;
}
