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
/* Installed-package smoke test: this translation unit only sees the
 * installed `mpmc.h` and links `mpmc::mpmc` from the installed CMake package. */
#include <mpmc.h>

#include <stdint.h>
#include <stdio.h>

enum { CAPACITY = 8 };

int main(void) {
  mpmc_queue *queue = mpmc_create(CAPACITY);
  if (queue == NULL) {
    (void)fputs("consumer: create failed\n", stderr);
    return 1;
  }
  for (uint64_t i = 0; i < CAPACITY; ++i) {
    if (!mpmc_push(queue, i)) {
      (void)fputs("consumer: push failed\n", stderr);
      mpmc_destroy(queue);
      return 2;
    }
  }
  for (uint64_t i = 0; i < CAPACITY; ++i) {
    uint64_t value = 0;
    if (!mpmc_pop(queue, &value) || value != i) {
      (void)fputs("consumer: pop mismatch\n", stderr);
      mpmc_destroy(queue);
      return 3;
    }
  }
  mpmc_destroy(queue);
  puts("consumer: ok");
  return 0;
}
