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
  for (uint64_t i = 0; i < CAPACITY; ++i) {
    if (!mpmc_push(queue, VALUE_BASE + i)) {
      (void)fputs("ffi: push failed\n", stderr);
      mpmc_destroy(queue);
      return 1;
    }
  }
  if (mpmc_push(queue, SENTINEL)) {
    (void)fputs("ffi: full push succeeded\n", stderr);
    mpmc_destroy(queue);
    return 1;
  }
  for (uint64_t i = 0; i < CAPACITY; ++i) {
    uint64_t value = 0;
    if (!mpmc_pop(queue, &value) || value != VALUE_BASE + i) {
      (void)fputs("ffi: pop mismatch\n", stderr);
      mpmc_destroy(queue);
      return 1;
    }
  }
  {
    uint64_t value = 0;
    if (mpmc_pop(queue, &value)) {
      (void)fputs("ffi: empty pop succeeded\n", stderr);
      mpmc_destroy(queue);
      return 1;
    }
  }
  mpmc_destroy(queue);
  puts("ffi: ok");
  return 0;
}
