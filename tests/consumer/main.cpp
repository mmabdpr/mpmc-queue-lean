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
#include <mpmc.h>
#include <mpmc/shm.hpp>

#include <cstdint>
#include <cstdio>
#include <exception>
#include <type_traits>

static_assert(std::is_nothrow_move_constructible_v<mpmc::shm::channel>,
              "mpmc/shm.hpp must expose a nothrow-movable channel");

constexpr std::uint64_t kCapacity = 8;

auto main() -> int try {
  mpmc::queue queue(kCapacity);
  for (std::uint64_t i = 0; i < kCapacity; ++i) {
    if (!queue.push(i)) {
      (void)std::fputs("consumer-cpp: push failed\n", stderr);
      return 1;
    }
  }
  for (std::uint64_t i = 0; i < kCapacity; ++i) {
    std::uint64_t value = 0;
    if (!queue.pop(value) || value != i) {
      (void)std::fputs("consumer-cpp: pop mismatch\n", stderr);
      return 2;
    }
  }
  std::puts("consumer-cpp: ok");
  return 0;
} catch (const std::exception &e) {
  (void)std::fputs("consumer-cpp: uncaught exception: ", stderr);
  (void)std::fputs(e.what(), stderr);
  (void)std::fputs("\n", stderr);
  return 1;
} catch (...) {
  (void)std::fputs("consumer-cpp: uncaught unknown exception\n", stderr);
  return 1;
}
