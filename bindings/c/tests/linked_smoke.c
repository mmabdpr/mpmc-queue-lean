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
  if (queue == NULL) {
    return 1;
  }
  if (!mpmc_push(queue, SENTINEL)) {
    mpmc_destroy(queue);
    return 2;
  }
  uint64_t value = 0;
  if (!mpmc_pop(queue, &value) || value != SENTINEL) {
    mpmc_destroy(queue);
    return 3;
  }
  mpmc_destroy(queue);
  return 0;
}
