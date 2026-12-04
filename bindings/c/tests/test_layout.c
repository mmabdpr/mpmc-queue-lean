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
 * Layout regression test.
 *
 * The slot stride is part of the performance contract.  A regression to a
 * packed cell array silently shares cache lines between adjacent slots, so
 * check the internal geometry explicitly.
 */
#include "mpmc.h"
#include "mpmc/detail/impl.h"

#include <stddef.h>
#include <stdint.h>

enum { SLOTS = 8, SENTINEL = 7 };

int main(void) {
  if (sizeof(mpmc_cell) != 2U * sizeof(uint64_t)) {
    return 1;
  }
  if (sizeof(mpmc_slot) != MPMC_SLOT_BYTES) {
    return 1;
  }
  if (MPMC_ALIGNOF(mpmc_slot) != MPMC_SLOT_BYTES) {
    return 1;
  }
  if (offsetof(struct mpmc_queue, write_index) != MPMC_SLOT_BYTES) {
    return 1;
  }
  if (offsetof(struct mpmc_queue, read_index) != 2U * sizeof(mpmc_slot)) {
    return 1;
  }
  if (sizeof(struct mpmc_queue) != MPMC_HEADER_BYTES) {
    return 1;
  }

  mpmc_queue *queue = mpmc_create(SLOTS);
  if (queue == NULL) {
    return 1;
  }
  const mpmc_slot *slots = mpmc_slots_const(queue);
  if (((uintptr_t)slots & (MPMC_SLOT_BYTES - 1)) != 0) {
    mpmc_destroy(queue);
    return 1;
  }
  if ((const char *)&slots[1] - (const char *)&slots[0] !=
      (ptrdiff_t)MPMC_SLOT_BYTES) {
    mpmc_destroy(queue);
    return 1;
  }
  if ((const char *)&slots[SLOTS - 1] - (const char *)&slots[0] !=
      (ptrdiff_t)(SLOTS - 1) * (ptrdiff_t)MPMC_SLOT_BYTES) {
    mpmc_destroy(queue);
    return 1;
  }
  mpmc_destroy(queue);

  /*
   * In-place initialisation: the queue is not valid until the caller
   * publishes its magic, and the storage helper reports the exact extent.
   */
  {
    const uint64_t capacity = 4;
    const size_t bytes = mpmc_queue_bytes(capacity);
    if (bytes != MPMC_HEADER_BYTES + capacity * MPMC_SLOT_BYTES) {
      return 1;
    }
    if (mpmc_queue_bytes(1) != 0 || mpmc_queue_bytes(3) != 0 ||
        mpmc_queue_bytes(MPMC_MAX_CAPACITY << 1U) != 0) {
      return 1;
    }
    void *memory = MPMC_ALIGNED_ALLOC(128, bytes);
    if (memory == NULL) {
      return 1;
    }
    mpmc_queue *in_place = (mpmc_queue *)memory;
    if (mpmc_init_in_place(in_place, capacity,
                           (UINT64_C(1) << MPMC_LIMIT_SHIFT) - capacity) != 1) {
      MPMC_FREE(memory);
      return 1;
    }
    if (mpmc_valid(in_place)) {
      MPMC_FREE(memory);
      return 1;
    }
    mpmc_publish_in_place(in_place);
    if (!mpmc_valid(in_place)) {
      MPMC_FREE(memory);
      return 1;
    }
    if (!mpmc_push(in_place, SENTINEL)) {
      MPMC_FREE(memory);
      return 1;
    }
    {
      uint64_t value = 0;
      if (!mpmc_pop(in_place, &value) || value != SENTINEL) {
        MPMC_FREE(memory);
        return 1;
      }
    }
    if (mpmc_init_in_place((mpmc_queue *)((char *)memory + 1), capacity,
                           (UINT64_C(1) << MPMC_LIMIT_SHIFT) - capacity) != 0) {
      MPMC_FREE(memory);
      return 1;
    }
    MPMC_FREE(memory);
  }
  return 0;
}
