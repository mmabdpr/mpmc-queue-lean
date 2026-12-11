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
/* Test-only seam: shrink the representable size_t range so the otherwise
 * unreachable queue-bytes overflow path can be exercised on a 64-bit host. */
#define MPMC_TEST_MAX_CAPACITY (UINT64_C(1) << 60U)

#include "mpmc.h"
#include "mpmc/detail/impl.h"

#include "test_util.h"
#include <stdint.h>

#include <stdio.h>

enum {
  SLOTS = 8,
  LIMIT = 6,
  ROUNDS = 1000,
  SENTINEL = 77,
  UNTOUCHED = 123,
};

static void fill_fifo(mpmc_queue *queue) {
  for (uint64_t i = 0; i < 4; ++i) {
    CHECK(mpmc_push(queue, 100 + i));
  }
}

static void drain_fifo(mpmc_queue *queue) {
  for (uint64_t i = 0; i < 4; ++i) {
    uint64_t value = 0;
    CHECK(mpmc_pop(queue, &value));
    CHECK(value == 100 + i);
  }
}

static void check_fifo_fill_drain(mpmc_queue *queue) {
  CHECK(mpmc_size_approx_internal(queue) == 0);
  fill_fifo(queue);
  CHECK(!mpmc_push(queue, 999));
  CHECK(mpmc_size_approx_internal(queue) == 4);
  drain_fifo(queue);
}

static void check_fifo_empty_preserves(mpmc_queue *queue) {
  uint64_t value = SENTINEL;
  CHECK(!mpmc_pop(queue, &value));
  CHECK(value == SENTINEL);
  CHECK(mpmc_size_approx_internal(queue) == 0);
}

static void check_fifo_single_value(mpmc_queue *queue) {
  CHECK(mpmc_push(queue, 7));
  uint64_t value = 0;
  CHECK(mpmc_pop(queue, &value));
  CHECK(value == 7);
  CHECK(!mpmc_pop(queue, &value));
}

static void send_boundary_values(mpmc_queue *queue) {
  CHECK(mpmc_push(queue, 0));
  CHECK(mpmc_push(queue, UINT64_MAX));
  CHECK(mpmc_push(queue, UINT64_C(1) << 63U));
}

static void check_boundary_values(mpmc_queue *queue) {
  uint64_t value = 1;
  CHECK(mpmc_pop(queue, &value));
  CHECK(value == 0);
  CHECK(mpmc_pop(queue, &value));
  CHECK(value == UINT64_MAX);
  CHECK(mpmc_pop(queue, &value));
  CHECK(value == (UINT64_C(1) << 63U));
}

static void check_fifo_boundary_values(mpmc_queue *queue) {
  send_boundary_values(queue);
  check_boundary_values(queue);
}

static void test_basic_fifo(void) {
  mpmc_queue *queue = mpmc_create(4);
  CHECK(queue != NULL);
  if (queue == NULL) {
    return;
  }

  check_fifo_fill_drain(queue);
  check_fifo_empty_preserves(queue);
  check_fifo_single_value(queue);
  check_fifo_boundary_values(queue);
  mpmc_destroy(queue);
}

static void run_wraparound_round(mpmc_queue *queue, uint64_t round) {
  for (uint64_t i = 0; i < SLOTS; ++i) {
    CHECK(mpmc_push(queue, round * SLOTS + i));
  }
  CHECK(!mpmc_push(queue, 0));
  for (uint64_t i = 0; i < SLOTS; ++i) {
    uint64_t value = 0;
    CHECK(mpmc_pop(queue, &value));
    CHECK(value == round * SLOTS + i);
  }
  uint64_t value = 0;
  CHECK(!mpmc_pop(queue, &value));
}

static void test_wraparound(void) {
  mpmc_queue *queue = mpmc_create(SLOTS);
  CHECK(queue != NULL);
  if (queue == NULL) {
    return;
  }
  for (uint64_t round = 0; round < ROUNDS; ++round) {
    run_wraparound_round(queue, round);
  }
  mpmc_destroy(queue);
}

static void check_exhaustion_fill(mpmc_queue *queue) {
  for (uint64_t i = 0; i < LIMIT; ++i) {
    CHECK(mpmc_push(queue, i));
  }
  CHECK(!mpmc_push(queue, 6));
}

static void check_exhaustion_drain(mpmc_queue *queue) {
  for (uint64_t i = 0; i < LIMIT; ++i) {
    uint64_t value = 0;
    CHECK(mpmc_pop(queue, &value));
    CHECK(value == i);
  }
  uint64_t value = 0;
  CHECK(!mpmc_pop(queue, &value));
}

static void test_exhaustion(void) {
  const mpmc_new_geometry geometry = {SLOTS, LIMIT};
  mpmc_queue *queue = mpmc_new(geometry);
  CHECK(queue != NULL);
  if (queue == NULL) {
    return;
  }
  check_exhaustion_fill(queue);
  check_exhaustion_drain(queue);
  mpmc_destroy(queue);
}

static void check_min_capacity_drain(mpmc_queue *queue) {
  uint64_t value = 0;
  CHECK(mpmc_pop(queue, &value));
  CHECK(value == 1);
  CHECK(mpmc_pop(queue, &value));
  CHECK(value == 2);
  CHECK(!mpmc_pop(queue, &value));
}

static void test_min_capacity(void) {
  mpmc_queue *queue = mpmc_create(2);
  CHECK(queue != NULL);
  if (queue == NULL) {
    return;
  }
  CHECK(mpmc_push(queue, 1));
  CHECK(mpmc_push(queue, 2));
  CHECK(!mpmc_push(queue, 3));
  check_min_capacity_drain(queue);
  mpmc_destroy(queue);
}

static void check_mixed_pop(mpmc_queue *queue, uint64_t expected) {
  uint64_t value = 0;
  CHECK(mpmc_pop(queue, &value) && value == expected);
}

static void test_mixed_calls(void) {
  mpmc_queue *queue = mpmc_create(4);
  CHECK(queue != NULL);
  if (queue == NULL) {
    return;
  }
  CHECK(mpmc_push(queue, 1));
  check_mixed_pop(queue, 1);
  CHECK(mpmc_push(queue, 2));
  CHECK(mpmc_push(queue, 3));
  check_mixed_pop(queue, 2);
  CHECK(mpmc_push(queue, 4));
  check_mixed_pop(queue, 3);
  check_mixed_pop(queue, 4);
  uint64_t value = 0;
  CHECK(!mpmc_pop(queue, &value));
  mpmc_destroy(queue);
}

static void check_help_stale_write(mpmc_queue *queue) {
  CHECK(mpmc_push(queue, 10)); /* write_index = 1 */
  __atomic_store_n(&queue->write_index, 0, __ATOMIC_RELAXED); /* stale hint */
  CHECK(
      mpmc_push(queue, 11)); /* the helper advances 0 -> 1, then pushes at 1 */
  uint64_t value = 0;
  CHECK(mpmc_pop(queue, &value));
  CHECK(value == 10); /* read_index = 1, cell 0 reset */
}

static void check_help_stale_read(mpmc_queue *queue) {
  __atomic_store_n(&queue->read_index, 0, __ATOMIC_RELAXED); /* stale hint */
  uint64_t value = 0;
  CHECK(mpmc_pop(queue, &value)); /* the helper advances 0 -> 1 */
  CHECK(value == 11);
}

static void check_help_marker_ahead(mpmc_queue *queue) {
  /* Move the write hint back by one full ring: slot 1 now carries position
   * 5, which is ahead of hint 1.  This forces the marker-ahead help path. */
  __atomic_store_n(&queue->write_index, 1, __ATOMIC_RELAXED);
  CHECK(mpmc_push(queue, 12));
  uint64_t value = 0;
  CHECK(mpmc_pop(queue, &value));
  CHECK(value == 12);
}

static void test_helping(void) {
  mpmc_queue *queue = mpmc_create(4);
  CHECK(queue != NULL);
  if (queue == NULL) {
    return;
  }
  check_help_stale_write(queue);
  check_help_stale_read(queue);
  check_help_marker_ahead(queue);
  mpmc_destroy(queue);
}

static void test_horizon(void) {
  const uint64_t limit = (UINT64_C(1) << 63U) - 2;
  const mpmc_new_geometry geometry = {2, limit};
  mpmc_queue *queue = mpmc_new(geometry);
  CHECK(queue != NULL);
  if (queue == NULL) {
    return;
  }
  const uint64_t highest_position =
      limit - 1; /* highest publishable position */
  mpmc_cell cell = {highest_position << 1U, 0};
  __atomic_store(&mpmc_slots(queue)[highest_position & queue->mask].value,
                 &cell, __ATOMIC_RELAXED);
  __atomic_store_n(&queue->write_index, highest_position, __ATOMIC_RELAXED);
  CHECK(mpmc_push(queue, 123));  /* marker 2*w+1 must not overflow */
  CHECK(!mpmc_push(queue, 124)); /* horizon reached */
  __atomic_store_n(&queue->read_index, highest_position, __ATOMIC_RELAXED);
  {
    uint64_t value = 0;
    CHECK(mpmc_pop(queue, &value));
    CHECK(value == UNTOUCHED); /* reset marker 2*(w+C) must not overflow */
  }
  mpmc_destroy(queue);
}

static void check_fake_abi_validation(void) {
  CHECK(!mpmc_valid(NULL));

  struct mpmc_queue fake = {0};
  CHECK(!mpmc_valid(&fake));
  fake.magic = MPMC_MAGIC;
  CHECK(!mpmc_valid(&fake));
  fake.version = MPMC_VERSION;
  CHECK(!mpmc_valid(&fake));
  fake.abi_tag = MPMC_ABI_TAG;
  CHECK(mpmc_valid(&fake));
}

static void check_real_abi_validation(void) {
  mpmc_queue *queue = mpmc_create(2);
  CHECK(queue != NULL && mpmc_valid(queue));
  if (queue == NULL) {
    return;
  }
  queue->version = 0;
  CHECK(!mpmc_valid(queue));
  queue->version = MPMC_VERSION;
  queue->abi_tag = 0;
  CHECK(!mpmc_valid(queue));
  queue->abi_tag = MPMC_ABI_TAG;
  CHECK(mpmc_valid(queue));
  mpmc_destroy(queue);
}

static void test_abi_validation(void) {
  check_fake_abi_validation();
  check_real_abi_validation();
}

static void check_invalid_create_sizes(void) {
  CHECK(mpmc_create(0) == NULL);
  CHECK(mpmc_create(1) == NULL);
  CHECK(mpmc_create(3) == NULL);
  CHECK(mpmc_create(6) == NULL);
  CHECK(mpmc_create(UINT64_C(1) << 25U) == NULL);
  CHECK(mpmc_create(UINT64_MAX) == NULL);
}

static void check_invalid_new_limits(void) {
  const mpmc_new_geometry zero_limit = {4, 0};
  CHECK(mpmc_new(zero_limit) == NULL);
  const mpmc_new_geometry huge_limit = {4, UINT64_C(1) << 63U};
  CHECK(mpmc_new(huge_limit) == NULL);
}

static void check_invalid_new_capacity(void) {
  CHECK(mpmc_new((mpmc_new_geometry){0, 1}) == NULL);
  CHECK(mpmc_new((mpmc_new_geometry){1, 1}) == NULL);
  CHECK(mpmc_new((mpmc_new_geometry){MPMC_MAX_CAPACITY + 1U, 1}) == NULL);
  CHECK(mpmc_new((mpmc_new_geometry){3, 1}) == NULL);
  CHECK(mpmc_new((mpmc_new_geometry){6, 1}) == NULL);
}

static void check_queue_bytes_overflow(void) {
  CHECK(mpmc_queue_bytes(MPMC_MAX_CAPACITY) == 0);
  const mpmc_new_geometry overflow = {UINT64_C(1) << 58U, 1};
  CHECK(mpmc_new(overflow) == NULL);
}

static void check_invalid_null_ops(void) {
  CHECK(!mpmc_push(NULL, 1));
  uint64_t value = UNTOUCHED;
  CHECK(!mpmc_pop(NULL, &value));
  CHECK(value == UNTOUCHED);
}

static void check_invalid_pop_message(void) {
  mpmc_queue *queue = mpmc_create(4);
  CHECK(queue != NULL);
  if (queue != NULL) {
    CHECK(!mpmc_pop(queue, NULL));
    mpmc_destroy(queue);
  }
}

static void test_invalid(void) {
  check_invalid_create_sizes();
  check_invalid_new_limits();
  check_invalid_new_capacity();
  check_queue_bytes_overflow();
  check_invalid_null_ops();
  check_invalid_pop_message();
  mpmc_destroy(NULL);
}

int main(void) {
  test_basic_fifo();
  test_min_capacity();
  test_mixed_calls();
  test_helping();
  test_horizon();
  test_abi_validation();
  test_wraparound();
  test_exhaustion();
  test_invalid();
  if (failures != 0) {
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): writes one fixed-format diagnostic to a stdio stream, not a caller buffer; Annex-K fprintf_s is unavailable on Linux and macOS
    (void)fprintf(stderr, "%d failure(s)\n", failures);
    return 1;
  }
  puts("basic: ok");
  return 0;
}
