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
 * C ABI build of mpmc.
 *
 * C and C++ callers normally get the same four functions as `static inline`
 * definitions from `mpmc.h` and do not need this translation unit.  It
 * exists so the library can also be loaded through a stable C ABI (FFI,
 * dynamic loading, or a consumer that deliberately wants an out-of-line
 * call).
 */

#include "mpmc/detail/impl.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* `mpmc.h` declares these only when MPMC_LINKED is set; this translation unit
 * is also compiled into the shared objects without that define, so repeat the
 * public declarations here.  The definitions below must match them. */
mpmc_queue *mpmc_create(uint64_t capacity);
void mpmc_destroy(mpmc_queue *queue);
bool mpmc_push(mpmc_queue *queue, uint64_t value);
bool mpmc_pop(mpmc_queue *queue, uint64_t *value);

mpmc_queue *mpmc_create(uint64_t capacity) {
  if (capacity < 2 || capacity > MPMC_MAX_CAPACITY ||
      (capacity & (capacity - 1)) != 0) {
    return NULL;
  }
  const mpmc_new_geometry geometry = {
      capacity, (UINT64_C(1) << MPMC_LIMIT_SHIFT) - capacity};
  return mpmc_new(geometry);
}

void mpmc_destroy(mpmc_queue *queue) { mpmc_free(queue); }

bool mpmc_push(mpmc_queue *queue, uint64_t value) {
  if (!mpmc_valid(queue)) {
    return false;
  }
  uint64_t sequence = 0;
  return mpmc_kernel_push(queue, queue->capacity, queue->mask, queue->limit,
                          value, &sequence) == 0;
}

bool mpmc_pop(mpmc_queue *queue, uint64_t *value) {
  if (!mpmc_valid(queue) || value == NULL) {
    return false;
  }
  uint64_t out = 0;
  uint64_t sequence = 0;
  if (mpmc_kernel_pop(queue, queue->capacity, queue->mask, queue->limit, &out,
                      &sequence) != 0) {
    return false;
  }
  *value = out;
  return true;
}
