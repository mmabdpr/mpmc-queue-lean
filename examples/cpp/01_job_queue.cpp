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
 * 01_job_queue: bounded single-threaded job queue.
 *
 * Scenario: a dispatcher submits job IDs to a worker through a 1024-slot
 * mpmc::queue.  push and pop never block and never allocate: a full queue
 * rejects the push and an empty queue rejects the pop, so the caller owns
 * the retry or load-shedding policy.  The example fills the queue, checks
 * the overflow rejection, drains it in FIFO order, and checks underflow.
 *
 * Build and run:
 *   bazel test //examples/cpp:01_job_queue --test_output=errors
 */
#include "example_format.h"
#include "mpmc.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <exception>

namespace {

constexpr std::uint64_t kCapacity = 1024;
constexpr std::uint64_t kFirstJob = 1000;

struct test_counters {
  static inline int failures = 0;
};

/* A failed diagnostic write would hide the failure itself; stop instead. */
void require_write(int result) {
  if (result < 0) {
    std::abort();
  }
}

// NOLINTNEXTLINE(cppcoreguidelines-macro-usage): assertion macro preserves __FILE__, __LINE__, and expression text; C++17 has no source_location
#define CHECK(cond)                                                            \
  [&] {                                                                        \
    if (!(cond)) {                                                             \
      if (test_counters::failures < 10) {                                      \
        require_write(example::write(                                          \
            stderr, example::format("01_job_queue: FAIL {}:{}: {}\n",          \
                                    __FILE__, __LINE__, #cond)));              \
      }                                                                        \
      ++test_counters::failures;                                               \
    }                                                                          \
  }()

auto fill(mpmc::queue &jobs) -> bool {
  // Fill exactly to capacity with distinct, ordered job IDs.
  for (std::uint64_t i = 0; i < kCapacity; ++i) {
    const bool pushed = jobs.push(kFirstJob + i);
    CHECK(pushed);
    if (!pushed) {
      const auto job_id = static_cast<std::uint64_t>(kFirstJob + i);
      example::print(
          stderr, example::format("01_job_queue: push rejected before capacity "
                                  "at job {}\n",
                                  job_id));
      return false;
    }
  }
  return true;
}

void check_full(mpmc::queue &jobs) {
  // Full: this push must fail without blocking or disturbing the contents.
  CHECK(!jobs.push(kFirstJob + kCapacity));
}

auto drain(mpmc::queue &jobs) -> bool {
  // FIFO: the drained IDs must match the submission order exactly.
  for (std::uint64_t i = 0; i < kCapacity; ++i) {
    std::uint64_t job = 0;
    const bool popped = jobs.pop(job);
    CHECK(popped);
    CHECK(job == kFirstJob + i);
    if (!popped) {
      example::print(
          stderr,
          example::format("01_job_queue: pop failed at position {}\n", i));
      return false;
    }
  }
  return true;
}

void check_empty_and_reuse(mpmc::queue &jobs) {
  // Empty: the next pop is rejected by the same non-blocking contract.
  std::uint64_t job = 0;
  CHECK(!jobs.pop(job));

  // Draining freed all slots, so the queue accepts work again.
  CHECK(jobs.push(kFirstJob + kCapacity));
  CHECK(jobs.pop(job));
  CHECK(job == kFirstJob + kCapacity);
}

} // namespace

auto main() -> int {
  try {
    mpmc::queue jobs(kCapacity);
    if (!fill(jobs)) {
      return 1;
    }
    check_full(jobs);
    if (!drain(jobs)) {
      return 1;
    }
    check_empty_and_reuse(jobs);

    if (test_counters::failures != 0) {
      example::print(stderr, example::format("01_job_queue: {} failure(s)\n",
                                             test_counters::failures));
      return 1;
    }
  } catch (const std::exception &e) {
    example::print(stderr, example::format("01_job_queue: {}\n", e.what()));
    return 1;
  }

  std::puts("01_job_queue: ok (1024-slot FIFO; full and empty rejected)");
  return 0;
}
