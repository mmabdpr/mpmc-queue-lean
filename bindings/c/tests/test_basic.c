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

struct wraparound_results {
  bool push_failed;
  bool overflow_failed;
  bool pop_failed;
  bool value_mismatch;
  bool empty_failed;
};

/* Wraparound is a 1000-round stress loop: each round records its outcome and
 * test_wraparound asserts the accumulated result once the loop is done. */
static void run_wraparound_round(mpmc_queue *queue, uint64_t round,
                                 struct wraparound_results *results) {
  for (uint64_t i = 0; i < SLOTS; ++i) {
    if (!mpmc_push(queue, round * SLOTS + i)) {
      results->push_failed = true;
    }
  }
  if (mpmc_push(queue, 0)) {
    results->overflow_failed = true;
  }
  for (uint64_t i = 0; i < SLOTS; ++i) {
    uint64_t value = 0;
    const bool popped = mpmc_pop(queue, &value);
    if (!popped) {
      results->pop_failed = true;
    }
    if (value != round * SLOTS + i) {
      results->value_mismatch = true;
    }
  }
  uint64_t value = 0;
  if (mpmc_pop(queue, &value)) {
    results->empty_failed = true;
  }
}

static void check_mixed_pop(uint64_t value, uint64_t expected, bool popped) {
  CHECK(popped && value == expected);
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity): linear scenario composition; extracting helpers would hide the tested sequence
static void test_basic_fifo(void) {
  mpmc_queue *queue = mpmc_create(4);
  const bool created = queue != NULL;
  uint64_t empty_size = 0;
  bool filled[4] = {false, false, false, false};
  bool overflow_rejected = false;
  uint64_t full_size = 0;
  uint64_t filled_values[4] = {0, 0, 0, 0};
  bool drained[4] = {false, false, false, false};
  uint64_t empty_value = SENTINEL;
  bool empty_pop = true;
  uint64_t empty_size_after = 0;
  bool single_pushed = false;
  uint64_t single_value = 0;
  bool single_pop = false;
  bool single_second_pop = true;
  bool zero_pushed = false;
  bool max_pushed = false;
  bool high_bit_pushed = false;
  uint64_t zero_value = 1;
  uint64_t max_value = 1;
  uint64_t high_bit_value = 1;
  bool zero_pop = false;
  bool max_pop = false;
  bool high_bit_pop = false;
  if (created) {
    empty_size = mpmc_size_approx_internal(queue);
    for (uint64_t i = 0; i < 4; ++i) {
      // NOLINTNEXTLINE(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers): the literal is the value under test
      filled[i] = mpmc_push(queue, 100 + i);
    }
    // NOLINTNEXTLINE(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers): the literal is the value under test
    overflow_rejected = !mpmc_push(queue, 999);
    full_size = mpmc_size_approx_internal(queue);
    for (uint64_t i = 0; i < 4; ++i) {
      drained[i] = mpmc_pop(queue, &filled_values[i]);
    }

    empty_pop = mpmc_pop(queue, &empty_value);
    empty_size_after = mpmc_size_approx_internal(queue);

    // NOLINTNEXTLINE(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers): the literal is the value under test
    single_pushed = mpmc_push(queue, 7);
    single_pop = mpmc_pop(queue, &single_value);
    single_second_pop = mpmc_pop(queue, &single_value);

    zero_pushed = mpmc_push(queue, 0);
    max_pushed = mpmc_push(queue, UINT64_MAX);
    // NOLINTNEXTLINE(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers): the literal is the value under test
    high_bit_pushed = mpmc_push(queue, UINT64_C(1) << 63U);
    zero_pop = mpmc_pop(queue, &zero_value);
    max_pop = mpmc_pop(queue, &max_value);
    high_bit_pop = mpmc_pop(queue, &high_bit_value);
    mpmc_destroy(queue);
  }

  CHECK(created);
  CHECK(empty_size == 0);
  for (uint64_t i = 0; i < 4; ++i) {
    CHECK(filled[i]);
    CHECK(drained[i]);
    CHECK(filled_values[i] == 100 + i);
  }
  CHECK(overflow_rejected);
  CHECK(full_size == 4);
  CHECK(!empty_pop);
  CHECK(empty_value == SENTINEL);
  CHECK(empty_size_after == 0);
  CHECK(single_pushed);
  CHECK(single_pop);
  CHECK(single_value == 7);
  CHECK(!single_second_pop);
  CHECK(zero_pushed);
  CHECK(max_pushed);
  CHECK(high_bit_pushed);
  CHECK(zero_pop);
  CHECK(zero_value == 0);
  CHECK(max_pop);
  CHECK(max_value == UINT64_MAX);
  CHECK(high_bit_pop);
  CHECK(high_bit_value == (UINT64_C(1) << 63U));
}

static void test_wraparound(void) {
  mpmc_queue *queue = mpmc_create(SLOTS);
  const bool created = queue != NULL;
  struct wraparound_results results = {false, false, false, false, false};
  if (created) {
    for (uint64_t round = 0; round < ROUNDS; ++round) {
      run_wraparound_round(queue, round, &results);
    }
    mpmc_destroy(queue);
  }

  CHECK(created);
  CHECK(!results.push_failed);
  CHECK(!results.overflow_failed);
  CHECK(!results.pop_failed);
  CHECK(!results.value_mismatch);
  CHECK(!results.empty_failed);
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity): linear scenario composition; extracting helpers would hide the tested sequence
static void test_exhaustion(void) {
  const mpmc_new_geometry geometry = {SLOTS, LIMIT};
  mpmc_queue *queue = mpmc_new(geometry);
  const bool created = queue != NULL;
  bool pushed[LIMIT] = {false, false, false, false, false, false};
  bool overflow_rejected = false;
  uint64_t values[LIMIT] = {0, 0, 0, 0, 0, 0};
  bool popped[LIMIT] = {false, false, false, false, false, false};
  uint64_t empty_value = 0;
  bool empty_pop = true;
  if (created) {
    for (uint64_t i = 0; i < LIMIT; ++i) {
      pushed[i] = mpmc_push(queue, i);
    }
    // NOLINTNEXTLINE(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers): the literal is the value under test
    overflow_rejected = !mpmc_push(queue, 6);
    for (uint64_t i = 0; i < LIMIT; ++i) {
      popped[i] = mpmc_pop(queue, &values[i]);
    }
    empty_pop = mpmc_pop(queue, &empty_value);
    mpmc_destroy(queue);
  }

  CHECK(created);
  for (uint64_t i = 0; i < LIMIT; ++i) {
    CHECK(pushed[i]);
    CHECK(popped[i]);
    CHECK(values[i] == i);
  }
  CHECK(overflow_rejected);
  CHECK(!empty_pop);
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity): linear scenario composition; extracting helpers would hide the tested sequence
static void test_min_capacity(void) {
  mpmc_queue *queue = mpmc_create(2);
  const bool created = queue != NULL;
  bool first_pushed = false;
  bool second_pushed = false;
  bool overflow_rejected = false;
  uint64_t first_value = 0;
  uint64_t second_value = 0;
  uint64_t empty_value = 0;
  bool first_pop = false;
  bool second_pop = false;
  bool empty_pop = true;
  if (created) {
    first_pushed = mpmc_push(queue, 1);
    second_pushed = mpmc_push(queue, 2);
    overflow_rejected = !mpmc_push(queue, 3);
    first_pop = mpmc_pop(queue, &first_value);
    second_pop = mpmc_pop(queue, &second_value);
    empty_pop = mpmc_pop(queue, &empty_value);
    mpmc_destroy(queue);
  }

  CHECK(created);
  CHECK(first_pushed);
  CHECK(second_pushed);
  CHECK(overflow_rejected);
  CHECK(first_pop);
  CHECK(first_value == 1);
  CHECK(second_pop);
  CHECK(second_value == 2);
  CHECK(!empty_pop);
}

static void test_mixed_calls(void) {
  mpmc_queue *queue = mpmc_create(4);
  const bool created = queue != NULL;
  bool first_pushed = false;
  bool second_pushed = false;
  bool third_pushed = false;
  bool fourth_pushed = false;
  uint64_t values[4] = {0, 0, 0, 0};
  bool popped[4] = {false, false, false, false};
  uint64_t empty_value = 0;
  bool empty_pop = true;
  if (created) {
    first_pushed = mpmc_push(queue, 1);
    popped[0] = mpmc_pop(queue, &values[0]);
    second_pushed = mpmc_push(queue, 2);
    third_pushed = mpmc_push(queue, 3);
    popped[1] = mpmc_pop(queue, &values[1]);
    fourth_pushed = mpmc_push(queue, 4);
    popped[2] = mpmc_pop(queue, &values[2]);
    popped[3] = mpmc_pop(queue, &values[3]);
    empty_pop = mpmc_pop(queue, &empty_value);
    mpmc_destroy(queue);
  }

  CHECK(created);
  CHECK(first_pushed);
  check_mixed_pop(values[0], 1, popped[0]);
  CHECK(second_pushed);
  CHECK(third_pushed);
  check_mixed_pop(values[1], 2, popped[1]);
  CHECK(fourth_pushed);
  check_mixed_pop(values[2], 3, popped[2]);
  check_mixed_pop(values[3], 4, popped[3]);
  CHECK(!empty_pop);
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity): linear scenario composition; extracting helpers would hide the tested sequence
static void test_helping(void) {
  mpmc_queue *queue = mpmc_create(4);
  const bool created = queue != NULL;
  bool first_pushed = false;
  bool second_pushed = false;
  uint64_t first_value = 0;
  bool first_pop = false;
  uint64_t second_value = 0;
  bool second_pop = false;
  bool marker_pushed = false;
  uint64_t marker_value = 0;
  bool marker_pop = false;
  if (created) {
    // NOLINTNEXTLINE(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers): the literal is the value under test
    first_pushed = mpmc_push(queue, 10); /* write_index = 1 */
    __atomic_store_n(&queue->write_index, 0, __ATOMIC_RELAXED); /* stale hint */
    second_pushed =
        // NOLINTNEXTLINE(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers): the literal is the value under test
        mpmc_push(queue, 11); /* the helper advances 0 -> 1, then pushes at 1 */
    first_pop = mpmc_pop(queue, &first_value);

    __atomic_store_n(&queue->read_index, 0, __ATOMIC_RELAXED); /* stale hint */
    second_pop =
        mpmc_pop(queue, &second_value); /* the helper advances 0 -> 1 */

    /* Move the write hint back by one full ring: slot 1 now carries position
     * 5, which is ahead of hint 1.  This forces the marker-ahead help path. */
    __atomic_store_n(&queue->write_index, 1, __ATOMIC_RELAXED);
    // NOLINTNEXTLINE(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers): the literal is the value under test
    marker_pushed = mpmc_push(queue, 12);
    marker_pop = mpmc_pop(queue, &marker_value);
    mpmc_destroy(queue);
  }

  CHECK(created);
  CHECK(first_pushed);
  CHECK(second_pushed);
  CHECK(first_pop);
  CHECK(first_value == 10); /* read_index = 1, cell 0 reset */
  CHECK(second_pop);
  CHECK(second_value == 11);
  CHECK(marker_pushed);
  CHECK(marker_pop);
  CHECK(marker_value == 12);
}

static void test_horizon(void) {
  const uint64_t limit = (UINT64_C(1) << 63U) - 2;
  const mpmc_new_geometry geometry = {2, limit};
  mpmc_queue *queue = mpmc_new(geometry);
  const bool created = queue != NULL;
  bool pushed = false;
  bool horizon_rejected = false;
  uint64_t value = 0;
  bool popped = false;
  if (created) {
    const uint64_t highest_position =
        limit - 1; /* highest publishable position */
    mpmc_cell cell = {highest_position << 1U, 0};
    __atomic_store(&mpmc_slots(queue)[highest_position & queue->mask].value,
                   &cell, __ATOMIC_RELAXED);
    __atomic_store_n(&queue->write_index, highest_position, __ATOMIC_RELAXED);
    // NOLINTNEXTLINE(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers): the literal is the value under test
    pushed = mpmc_push(queue, 123); /* marker 2*w+1 must not overflow */
    // NOLINTNEXTLINE(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers): the horizon literal is the value under test
    horizon_rejected = !mpmc_push(queue, 124); /* horizon reached */
    __atomic_store_n(&queue->read_index, highest_position, __ATOMIC_RELAXED);
    popped = mpmc_pop(queue, &value);
    mpmc_destroy(queue);
  }

  CHECK(created);
  CHECK(pushed);
  CHECK(horizon_rejected);
  CHECK(popped);
  CHECK(value == UNTOUCHED); /* reset marker 2*(w+C) must not overflow */
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity): linear scenario composition; extracting helpers would hide the tested sequence
static void test_abi_validation(void) {
  const bool null_rejected = !mpmc_valid(NULL);

  struct mpmc_queue fake = {0};
  const bool zero_rejected = !mpmc_valid(&fake);
  fake.magic = MPMC_MAGIC;
  const bool magic_only_rejected = !mpmc_valid(&fake);
  fake.version = MPMC_VERSION;
  const bool version_rejected = !mpmc_valid(&fake);
  fake.abi_tag = MPMC_ABI_TAG;
  const bool complete_accepted = mpmc_valid(&fake);

  mpmc_queue *queue = mpmc_create(2);
  const bool created = queue != NULL;
  bool valid_queue = false;
  bool bad_version_rejected = false;
  bool bad_tag_rejected = false;
  bool restored_accepted = false;
  if (created) {
    valid_queue = mpmc_valid(queue);
    queue->version = 0;
    bad_version_rejected = !mpmc_valid(queue);
    queue->version = MPMC_VERSION;
    queue->abi_tag = 0;
    bad_tag_rejected = !mpmc_valid(queue);
    queue->abi_tag = MPMC_ABI_TAG;
    restored_accepted = mpmc_valid(queue);
    mpmc_destroy(queue);
  }

  CHECK(null_rejected);
  CHECK(zero_rejected);
  CHECK(magic_only_rejected);
  CHECK(version_rejected);
  CHECK(complete_accepted);
  CHECK(created && valid_queue);
  CHECK(bad_version_rejected);
  CHECK(bad_tag_rejected);
  CHECK(restored_accepted);
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity): linear scenario composition; extracting helpers would hide the tested sequence
static void test_invalid(void) {
  static const uint64_t sizes[] = {0, 1, 3, 6, UINT64_C(1) << 25U, UINT64_MAX};
  // NOLINTNEXTLINE(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers): the element count is the table size under test
  bool rejected[6] = {false, false, false, false, false, false};
  for (size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); ++i) {
    rejected[i] = mpmc_create(sizes[i]) == NULL;
  }

  const mpmc_new_geometry zero_limit = {4, 0};
  const mpmc_new_geometry huge_limit = {4, UINT64_C(1) << 63U};
  const bool zero_limit_rejected = mpmc_new(zero_limit) == NULL;
  const bool huge_limit_rejected = mpmc_new(huge_limit) == NULL;

  const bool zero_rejected = mpmc_new((mpmc_new_geometry){0, 1}) == NULL;
  const bool one_rejected = mpmc_new((mpmc_new_geometry){1, 1}) == NULL;
  const bool huge_rejected =
      mpmc_new((mpmc_new_geometry){MPMC_MAX_CAPACITY + 1U, 1}) == NULL;
  const bool three_rejected = mpmc_new((mpmc_new_geometry){3, 1}) == NULL;
  const bool six_rejected = mpmc_new((mpmc_new_geometry){6, 1}) == NULL;

  const uint64_t max_capacity_bytes = mpmc_queue_bytes(MPMC_MAX_CAPACITY);
  const mpmc_new_geometry overflow = {UINT64_C(1) << 58U, 1};
  const bool overflow_rejected = mpmc_new(overflow) == NULL;

  const bool null_push_rejected = !mpmc_push(NULL, 1);
  uint64_t null_value = UNTOUCHED;
  const bool null_pop_rejected = !mpmc_pop(NULL, &null_value);

  mpmc_queue *queue = mpmc_create(4);
  const bool created = queue != NULL;
  bool null_message_rejected = false;
  if (created) {
    null_message_rejected = !mpmc_pop(queue, NULL);
    mpmc_destroy(queue);
  }
  mpmc_destroy(NULL);

  CHECK(rejected[0]);
  CHECK(rejected[1]);
  CHECK(rejected[2]);
  CHECK(rejected[3]);
  CHECK(rejected[4]);
  CHECK(rejected[5]);
  CHECK(zero_limit_rejected);
  CHECK(huge_limit_rejected);
  CHECK(zero_rejected);
  CHECK(one_rejected);
  CHECK(huge_rejected);
  CHECK(three_rejected);
  CHECK(six_rejected);
  CHECK(max_capacity_bytes == 0);
  CHECK(overflow_rejected);
  CHECK(null_push_rejected);
  CHECK(null_pop_rejected);
  CHECK(null_value == UNTOUCHED);
  CHECK(created);
  CHECK(null_message_rejected);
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
