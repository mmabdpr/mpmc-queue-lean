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

#include <stdint.h>
#include "test_util.h"

#include <stdio.h>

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

int main(void) {
  mpmc_queue *queue = mpmc_create(4);
  CHECK(queue != NULL);
  if (queue == NULL) {
    return 1;
  }

  check_two_items(queue);
  check_drain_two(queue);
  check_wrap_fill(queue);

  mpmc_destroy(queue);
  printf("header_only: %s\n", failures == 0 ? "ok" : "failed");
  return failures == 0 ? 0 : 1;
}
