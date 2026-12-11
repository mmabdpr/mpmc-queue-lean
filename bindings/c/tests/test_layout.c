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
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>

/* Test-only seams: control the capability probe and the aligned allocator so
 * the fail-closed constructor paths are reachable on a capable host. */
enum allocation_mode {
  ALLOCATION_NORMAL,
  ALLOCATION_FAIL,
  ALLOCATION_MISALIGNED,
};

struct seam_state {
  int cell_lock_free;
  enum allocation_mode allocation;
  void *misaligned;
};

static struct seam_state *seam_state(void);
static int cell_lock_free_seam(void);
#define MPMC_TEST_CELL_LOCK_FREE cell_lock_free_seam

static void *test_aligned_alloc(size_t alignment, size_t size);
static void test_free(void *pointer);
#define MPMC_TEST_ALIGNED_ALLOC test_aligned_alloc
#define MPMC_TEST_FREE test_free

#include "mpmc.h"
#include "mpmc/detail/impl.h"

enum {
  SLOTS = 8,
  SENTINEL = 7,
  /* Independent persisted ABI geometry.  These literals are intentionally
   * not derived from the production macros/types they validate: a coordinated
   * change to both would otherwise pass silently. */
  LAYOUT_CELL_BYTES = 16,
  LAYOUT_SLOT_BYTES = 128,
  LAYOUT_WRITE_INDEX_OFFSET = 128,
  LAYOUT_READ_INDEX_OFFSET = 256,
  LAYOUT_QUEUE_BYTES = 384,
  GEOMETRY_LIMIT = 8
};

static struct seam_state *seam_state(void) {
  static struct seam_state state = {1, ALLOCATION_NORMAL, NULL};
  return &state;
}

static int cell_lock_free_seam(void) { return seam_state()->cell_lock_free; }

static void *test_aligned_alloc(size_t alignment, size_t size) {
  if (seam_state()->allocation == ALLOCATION_FAIL) {
    return NULL;
  }
  void *memory = aligned_alloc(alignment, size);
  if (memory == NULL) {
    return NULL;
  }
  if (seam_state()->allocation == ALLOCATION_MISALIGNED) {
    seam_state()->misaligned = memory;
    return (char *)memory + 1;
  }
  return memory;
}

static void test_free(void *pointer) {
  if (pointer == NULL) {
    return;
  }
  if (seam_state()->misaligned != NULL &&
      (void *)((char *)seam_state()->misaligned + 1) == pointer) {
    void *base = seam_state()->misaligned;
    seam_state()->misaligned = NULL;
    free(base);
    return;
  }
  free(pointer);
}

static int check_init_geometry_rejections(void) {
  MPMC_ALIGNAS(MPMC_SLOT_BYTES) unsigned char scratch[MPMC_HEADER_BYTES];
  mpmc_queue *queue = (mpmc_queue *)scratch;
  const uint64_t max_capacity = MPMC_MAX_CAPACITY;
  const uint64_t too_high_limit = (UINT64_C(1) << MPMC_LIMIT_SHIFT) - 3U;
  const int null_rejected =
      mpmc_init_in_place(NULL, (mpmc_init_geometry){4, 3, GEOMETRY_LIMIT});
  const int zero_mask_rejected =
      mpmc_init_in_place(queue, (mpmc_init_geometry){1, 0, GEOMETRY_LIMIT});
  const int high_capacity_rejected = mpmc_init_in_place(
      queue,
      (mpmc_init_geometry){max_capacity + 1U, max_capacity, GEOMETRY_LIMIT});
  const int unaligned_capacity_rejected =
      mpmc_init_in_place(queue, (mpmc_init_geometry){3, 2, GEOMETRY_LIMIT});
  const int short_capacity_rejected =
      mpmc_init_in_place(queue, (mpmc_init_geometry){4, 2, GEOMETRY_LIMIT});
  const int zero_limit_rejected =
      mpmc_init_in_place(queue, (mpmc_init_geometry){4, 3, 0});
  const int high_limit_rejected =
      mpmc_init_in_place(queue, (mpmc_init_geometry){4, 3, too_high_limit});
  if (null_rejected != 0) {
    return 1;
  }
  if (zero_mask_rejected != 0) {
    return 1;
  }
  if (high_capacity_rejected != 0) {
    return 1;
  }
  if (unaligned_capacity_rejected != 0) {
    return 1;
  }
  if (short_capacity_rejected != 0) {
    return 1;
  }
  if (zero_limit_rejected != 0) {
    return 1;
  }
  if (high_limit_rejected != 0) {
    return 1;
  }
  return 0;
}

static int check_lock_free_rejection(void) {
  const size_t bytes = mpmc_queue_bytes(4);
  void *memory = MPMC_ALIGNED_ALLOC(128, bytes);
  if (memory == NULL) {
    return 1;
  }
  seam_state()->cell_lock_free = 0;
  const int initialized = mpmc_init_in_place(
      (mpmc_queue *)memory, (mpmc_init_geometry){4, 3, GEOMETRY_LIMIT});
  mpmc_queue *created = mpmc_new((mpmc_new_geometry){4, GEOMETRY_LIMIT});
  seam_state()->cell_lock_free = 1;
  MPMC_FREE(memory);
  if (initialized != 0 || created != NULL) {
    return 1;
  }
  return 0;
}

static int check_allocation_failure(void) {
  seam_state()->allocation = ALLOCATION_FAIL;
  mpmc_queue *queue = mpmc_new((mpmc_new_geometry){4, GEOMETRY_LIMIT});
  seam_state()->allocation = ALLOCATION_NORMAL;
  return queue == NULL ? 0 : 1;
}

static int check_misaligned_allocation(void) {
  seam_state()->allocation = ALLOCATION_MISALIGNED;
  mpmc_queue *queue = mpmc_new((mpmc_new_geometry){4, GEOMETRY_LIMIT});
  seam_state()->allocation = ALLOCATION_NORMAL;
  if (queue != NULL || seam_state()->misaligned != NULL) {
    return 1;
  }
  return 0;
}

static int check_static_layout(void) {
  if (sizeof(mpmc_cell) != (size_t)LAYOUT_CELL_BYTES) {
    return 1;
  }
  if (sizeof(mpmc_slot) != (size_t)LAYOUT_SLOT_BYTES) {
    return 1;
  }
  if (MPMC_ALIGNOF(mpmc_slot) != (size_t)LAYOUT_SLOT_BYTES) {
    return 1;
  }
  if (offsetof(struct mpmc_queue, write_index) !=
      (size_t)LAYOUT_WRITE_INDEX_OFFSET) {
    return 1;
  }
  if (offsetof(struct mpmc_queue, read_index) !=
      (size_t)LAYOUT_READ_INDEX_OFFSET) {
    return 1;
  }
  if (sizeof(struct mpmc_queue) != (size_t)LAYOUT_QUEUE_BYTES) {
    return 1;
  }
  if (MPMC_HEADER_BYTES != (size_t)LAYOUT_QUEUE_BYTES) {
    return 1;
  }
  return 0;
}

static int check_queue_layout(void) {
  mpmc_queue *queue = mpmc_create(SLOTS);
  if (queue == NULL) {
    return 1;
  }
  const mpmc_slot *slots = mpmc_slots_const(queue);
  if ((const char *)mpmc_slots_const(queue) - (const char *)queue !=
      (ptrdiff_t)LAYOUT_QUEUE_BYTES) {
    mpmc_destroy(queue);
    return 1;
  }
  if (((uintptr_t)slots & (uintptr_t)(LAYOUT_SLOT_BYTES - 1)) != 0) {
    mpmc_destroy(queue);
    return 1;
  }
  if ((const char *)&slots[1] - (const char *)&slots[0] !=
      (ptrdiff_t)LAYOUT_SLOT_BYTES) {
    mpmc_destroy(queue);
    return 1;
  }
  if ((const char *)&slots[SLOTS - 1] - (const char *)&slots[0] !=
      (ptrdiff_t)(SLOTS - 1) * (ptrdiff_t)LAYOUT_SLOT_BYTES) {
    mpmc_destroy(queue);
    return 1;
  }
  mpmc_destroy(queue);
  return 0;
}

/*
 * In-place initialisation: the queue is not valid until the caller
 * publishes its magic, and the storage helper reports the exact extent.
 */
static int check_in_place_layout(void) {
  const uint64_t capacity = 4;
  const mpmc_init_geometry geometry = {
      .capacity = capacity,
      .mask = capacity - 1,
      .limit = (UINT64_C(1) << MPMC_LIMIT_SHIFT) - capacity,
  };
  const size_t bytes = mpmc_queue_bytes(capacity);
  if (bytes !=
      (size_t)LAYOUT_QUEUE_BYTES + capacity * (size_t)LAYOUT_SLOT_BYTES) {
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
  if (mpmc_init_in_place(in_place, geometry) != 1) {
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
  uint64_t value = 0;
  if (!mpmc_pop(in_place, &value) || value != SENTINEL) {
    MPMC_FREE(memory);
    return 1;
  }
  if (mpmc_init_in_place((mpmc_queue *)((char *)memory + 1), geometry) != 0) {
    MPMC_FREE(memory);
    return 1;
  }
  MPMC_FREE(memory);
  return 0;
}

int main(void) {
  if (check_static_layout() != 0 || check_queue_layout() != 0 ||
      check_in_place_layout() != 0) {
    return 1;
  }
  if (check_init_geometry_rejections() != 0) {
    return 1;
  }
  if (check_lock_free_rejection() != 0) {
    return 1;
  }
  if (check_allocation_failure() != 0) {
    return 1;
  }
  if (check_misaligned_allocation() != 0) {
    return 1;
  }
  mpmc_publish_in_place(NULL);
  return 0;
}
