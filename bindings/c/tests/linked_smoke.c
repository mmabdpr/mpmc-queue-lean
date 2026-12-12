/*
 * Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
 * SPDX-License-Identifier: CPAL-1.0
 *
 * Public-API-only smoke for linked Bazel consumers: no private layout,
 * kernel, or atomic access is visible in this translation unit.
 */
#include "mpmc.h"

#include <stddef.h>
#include <stdint.h>

enum { SENTINEL = 7 };

int main(void) {
  mpmc_queue *queue = mpmc_create(4);
  uint64_t value = 0;
  const bool pushed = queue != NULL && mpmc_push(queue, SENTINEL);
  const bool popped = pushed && mpmc_pop(queue, &value) && value == SENTINEL;
  // NOLINTNEXTLINE(readability-avoid-nested-conditional-operator): single return expression keeps the child status mapping explicit
  const int status = queue == NULL ? 1 : (!pushed ? 2 : (!popped ? 3 : 0));
  if (queue != NULL) {
    mpmc_destroy(queue);
  }
  return status;
}
