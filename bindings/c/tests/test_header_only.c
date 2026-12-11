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
#include "mpmc/detail/atomics.h"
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

static void check_two_items(mpmc_queue *queue) {
  CHECK(mpmc_push(queue, 11));
  CHECK(mpmc_push(queue, 22));
  CHECK(mpmc_size_approx_internal(queue) == 2);
}

static void check_drain_two(mpmc_queue *queue) {
  uint64_t value = 0;
  CHECK(mpmc_pop(queue, &value));
  CHECK(value == 11);
  CHECK(mpmc_pop(queue, &value));
  CHECK(value == 22);
  CHECK(!mpmc_pop(queue, &value));
}

static void check_wrap_fill(mpmc_queue *queue) {
  for (uint64_t i = 0; i < 4; ++i) {
    CHECK(mpmc_push(queue, 100 + i));
  }
  CHECK(!mpmc_push(queue, 999));
}

static void check_invalid_create_sizes(void) {
  CHECK(mpmc_create(0) == NULL);
  CHECK(mpmc_create(1) == NULL);
  CHECK(mpmc_create(3) == NULL);
  CHECK(mpmc_create(6) == NULL);
  CHECK(mpmc_create(MPMC_MAX_CAPACITY + 1U) == NULL);
  CHECK(mpmc_create(UINT64_MAX) == NULL);
}

static void check_invalid_null_ops(void) {
  CHECK(!mpmc_push(NULL, 1));
  uint64_t value = UNTOUCHED;
  CHECK(!mpmc_pop(NULL, &value));
  CHECK(value == UNTOUCHED);
}

static void check_size_approx_edges(void) {
  CHECK(mpmc_size_approx_internal(NULL) == 0);

  struct mpmc_queue fake = {0};
  fake.magic = MPMC_MAGIC;
  fake.version = MPMC_VERSION;
  fake.abi_tag = MPMC_ABI_TAG;
  fake.capacity = 4;
  fake.write_index = 1;
  fake.read_index = 3;
  CHECK(mpmc_size_approx_internal(&fake) == 0);

  fake.capacity = 2;
  fake.write_index = WRAPPED_WRITE_INDEX;
  fake.read_index = WRAPPED_READ_INDEX;
  CHECK(mpmc_size_approx_internal(&fake) == 2);

  fake.capacity = 4;
  fake.write_index = NORMAL_WRITE_INDEX;
  fake.read_index = NORMAL_READ_INDEX;
  CHECK(mpmc_size_approx_internal(&fake) == 1);

  fake.magic = 0;
  CHECK(mpmc_size_approx_internal(&fake) == 0);
}

#if defined(__APPLE__) && defined(__aarch64__) && defined(__ARM_FEATURE_ATOMICS)
static void check_lse_probe_modes(void) {
  *sysctl_atomics_state() = 1;
  CHECK(mpmc_arm64_lse_available() != 0);
  *sysctl_atomics_state() = 0;
  CHECK(mpmc_arm64_lse_available() == 0);
  *sysctl_atomics_state() = -1;
  CHECK(mpmc_arm64_lse_available() == 0);
  *sysctl_atomics_state() = 1;
}
#else
static void check_lse_probe_modes(void) {}
#endif

int main(void) {
  mpmc_queue *queue = mpmc_create(4);
  CHECK(queue != NULL);
  if (queue == NULL) {
    return 1;
  }

  check_two_items(queue);
  check_drain_two(queue);
  check_wrap_fill(queue);
  CHECK(!mpmc_pop(queue, NULL));

  check_invalid_create_sizes();
  check_invalid_null_ops();
  check_size_approx_edges();
  check_lse_probe_modes();

  mpmc_destroy(queue);
  mpmc_destroy(NULL);
  mpmc_publish_in_place(NULL);
  printf("header_only: %s\n", failures == 0 ? "ok" : "failed");
  return failures == 0 ? 0 : 1;
}
