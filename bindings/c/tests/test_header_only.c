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
 * Header-only regression test.
 *
 * This test includes only public C headers and never links the static
 * library; it proves that the four public functions are self-contained.
 */
#include "mpmc.h"
#include "mpmc/detail/impl.h"

#include "test_util.h"
#include <stdint.h>

#include <stdio.h>

enum {
  UNTOUCHED = 42,
  WRAPPED_WRITE_INDEX = 10,
  WRAPPED_READ_INDEX = 5,
  NORMAL_WRITE_INDEX = 5,
  NORMAL_READ_INDEX = 4,
};

#if defined(__APPLE__) && defined(__aarch64__) && defined(__ARM_FEATURE_ATOMICS)
/*
 * Test-only interposer for the Apple LSE capability probe.  The header calls
 * sysctlbyname directly, so overriding it here lets the header-only binary
 * exercise the probe's success, unavailable, and syscall-failure outcomes on
 * the same machine.  Production code never defines this function.
 */
static int *sysctl_atomics_state(void) {
  static int value = 1;
  return &value;
}

int sysctlbyname(const char *name, void *oldp, size_t *oldlenp, void *newp,
                 size_t newlen) {
  (void)name;
  (void)newp;
  (void)newlen;
  const int value = *sysctl_atomics_state();
  if (value < 0) {
    return -1;
  }
  if (oldp != NULL && oldlenp != NULL) {
    *(int *)oldp = value;
    *oldlenp = sizeof(value);
  }
  return 0;
}
#endif

// NOLINTNEXTLINE(readability-function-cognitive-complexity): linear scenario composition; extracting helpers would hide the tested sequence
static void test_queue_paths(void) {
  mpmc_queue *queue = mpmc_create(4);
  const bool created = queue != NULL;
  bool first_pushed = false;
  bool second_pushed = false;
  uint64_t size_after_two = 0;
  uint64_t first_value = 0;
  uint64_t second_value = 0;
  uint64_t empty_value = 0;
  bool first_pop = false;
  bool second_pop = false;
  bool empty_pop = true;
  bool wrap_pushed[4] = {false, false, false, false};
  bool wrap_overflow_rejected = false;
  bool null_message_rejected = false;
  if (created) {
    // NOLINTNEXTLINE(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers): the literal is the value under test
    first_pushed = mpmc_push(queue, 11);
    // NOLINTNEXTLINE(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers): the literal is the value under test
    second_pushed = mpmc_push(queue, 22);
    size_after_two = mpmc_size_approx_internal(queue);
    first_pop = mpmc_pop(queue, &first_value);
    second_pop = mpmc_pop(queue, &second_value);
    empty_pop = mpmc_pop(queue, &empty_value);
    for (uint64_t i = 0; i < 4; ++i) {
      // NOLINTNEXTLINE(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers): the literal is the value under test
      wrap_pushed[i] = mpmc_push(queue, 100 + i);
    }
    // NOLINTNEXTLINE(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers): the literal is the value under test
    wrap_overflow_rejected = !mpmc_push(queue, 999);
    null_message_rejected = !mpmc_pop(queue, NULL);
    mpmc_destroy(queue);
  }

  CHECK(created);
  CHECK(first_pushed);
  CHECK(second_pushed);
  CHECK(size_after_two == 2);
  CHECK(first_pop);
  CHECK(first_value == 11);
  CHECK(second_pop);
  CHECK(second_value == 22);
  CHECK(!empty_pop);
  for (uint64_t i = 0; i < 4; ++i) {
    CHECK(wrap_pushed[i]);
  }
  CHECK(wrap_overflow_rejected);
  CHECK(null_message_rejected);
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity): linear scenario composition; extracting helpers would hide the tested sequence
static void test_invalid_inputs(void) {
  static const uint64_t sizes[] = {0,         1, 3, 6, MPMC_MAX_CAPACITY + 1U,
                                   UINT64_MAX};
  // NOLINTNEXTLINE(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers): the literal is the value under test
  bool rejected[6] = {false, false, false, false, false, false};
  for (size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); ++i) {
    rejected[i] = mpmc_create(sizes[i]) == NULL;
  }
  const bool null_push_rejected = !mpmc_push(NULL, 1);
  uint64_t null_value = UNTOUCHED;
  const bool null_pop_rejected = !mpmc_pop(NULL, &null_value);

  CHECK(rejected[0]);
  CHECK(rejected[1]);
  CHECK(rejected[2]);
  CHECK(rejected[3]);
  CHECK(rejected[4]);
  CHECK(rejected[5]);
  CHECK(null_push_rejected);
  CHECK(null_pop_rejected);
  CHECK(null_value == UNTOUCHED);
}

static void test_size_approx_edges(void) {
  const uint64_t null_size = mpmc_size_approx_internal(NULL);

  struct mpmc_queue fake = {0};
  fake.magic = MPMC_MAGIC;
  fake.version = MPMC_VERSION;
  fake.abi_tag = MPMC_ABI_TAG;
  fake.capacity = 4;
  fake.write_index = 1;
  fake.read_index = 3;
  const uint64_t mismatched_size = mpmc_size_approx_internal(&fake);

  fake.capacity = 2;
  fake.write_index = WRAPPED_WRITE_INDEX;
  fake.read_index = WRAPPED_READ_INDEX;
  const uint64_t wrapped_size = mpmc_size_approx_internal(&fake);

  fake.capacity = 4;
  fake.write_index = NORMAL_WRITE_INDEX;
  fake.read_index = NORMAL_READ_INDEX;
  const uint64_t normal_size = mpmc_size_approx_internal(&fake);

  fake.magic = 0;
  const uint64_t bad_magic_size = mpmc_size_approx_internal(&fake);

  CHECK(null_size == 0);
  CHECK(mismatched_size == 0);
  CHECK(wrapped_size == 2);
  CHECK(normal_size == 1);
  CHECK(bad_magic_size == 0);
}

#if defined(__APPLE__) && defined(__aarch64__) && defined(__ARM_FEATURE_ATOMICS)
static void test_lse_probe_modes(void) {
  *sysctl_atomics_state() = 1;
  const bool available = mpmc_arm64_lse_available() != 0;
  *sysctl_atomics_state() = 0;
  const bool unavailable = mpmc_arm64_lse_available() == 0;
  *sysctl_atomics_state() = -1;
  const bool syscall_failed = mpmc_arm64_lse_available() == 0;
  *sysctl_atomics_state() = 1;

  CHECK(available);
  CHECK(unavailable);
  CHECK(syscall_failed);
}
#else
static void test_lse_probe_modes(void) {}
#endif

int main(void) {
  test_queue_paths();
  test_invalid_inputs();
  test_size_approx_edges();
  test_lse_probe_modes();
  mpmc_destroy(NULL);
  mpmc_publish_in_place(NULL);
  printf("header_only: %s\n", failures == 0 ? "ok" : "failed");
  return failures == 0 ? 0 : 1;
}
