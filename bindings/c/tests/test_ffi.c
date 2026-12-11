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
 * C ABI / FFI regression test.
 *
 * This translation unit does not include the public header;
 * it declares the four exported symbols directly and links the static
 * library, exactly as an FFI consumer would.  The header-only API and the
 * library therefore share one ABI and one layout.
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

typedef struct mpmc_queue mpmc_queue;

extern mpmc_queue *mpmc_create(uint64_t capacity);
extern void mpmc_destroy(mpmc_queue *queue);
extern bool mpmc_push(mpmc_queue *queue, uint64_t value);
extern bool mpmc_pop(mpmc_queue *queue, uint64_t *value);

enum { CAPACITY = 4, VALUE_BASE = 100, SENTINEL = 999 };

int main(void) {
  mpmc_queue *queue = mpmc_create(CAPACITY);
  if (queue == NULL) {
    (void)fputs("ffi: create failed\n", stderr);
    return 1;
  }

  bool pushed[CAPACITY] = {false, false, false, false};
  for (uint64_t i = 0; i < CAPACITY; ++i) {
    pushed[i] = mpmc_push(queue, VALUE_BASE + i);
  }
  const bool overflow_accepted = mpmc_push(queue, SENTINEL);
  uint64_t values[CAPACITY] = {0, 0, 0, 0};
  bool popped[CAPACITY] = {false, false, false, false};
  for (uint64_t i = 0; i < CAPACITY; ++i) {
    popped[i] = mpmc_pop(queue, &values[i]);
  }
  uint64_t empty_value = 0;
  const bool empty_pop = mpmc_pop(queue, &empty_value);
  mpmc_destroy(queue);

  for (uint64_t i = 0; i < CAPACITY; ++i) {
    if (!pushed[i]) {
      (void)fputs("ffi: push failed\n", stderr);
      return 1;
    }
  }
  if (overflow_accepted) {
    (void)fputs("ffi: full push succeeded\n", stderr);
    return 1;
  }
  for (uint64_t i = 0; i < CAPACITY; ++i) {
    if (!popped[i] || values[i] != VALUE_BASE + i) {
      (void)fputs("ffi: pop mismatch\n", stderr);
      return 1;
    }
  }
  if (empty_pop) {
    (void)fputs("ffi: empty pop succeeded\n", stderr);
    return 1;
  }
  puts("ffi: ok");
  return 0;
}
