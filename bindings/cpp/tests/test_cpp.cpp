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
#include "mpmc.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <stdexcept>
#include <string>
#include <utility>

namespace {

struct test_counters {
  static inline int failures = 0;
};

/* A failed diagnostic write would hide the failure itself; stop instead. */
void require_write(int result) {
  if (result < 0) {
    std::abort();
  }
}

void report_failure(const char *file, int line, const char *expression) {
  std::string message = "FAIL ";
  message += file;
  message += ':';
  message += std::to_string(line);
  message += ": ";
  message += expression;
  message += '\n';
  require_write(std::fputs(message.c_str(), stderr));
}

} // namespace

/* Report and stop: a failed check invalidates every later prerequisite, and
 * `std::abort()` makes that path visibly non-continuing to static analysis. */
// NOLINTNEXTLINE(cppcoreguidelines-macro-usage): assertion macro preserves __FILE__, __LINE__, and expression text; C++17 has no source_location
#define CHECK(cond)                                                            \
  [&] {                                                                        \
    if (!(cond)) {                                                             \
      report_failure(__FILE__, __LINE__, #cond);                               \
      ++test_counters::failures;                                               \
      std::abort();                                                            \
    }                                                                          \
  }()

void check_fifo(mpmc::queue &queue) {
  for (std::uint64_t i = 0; i < 4; ++i) {
    CHECK(queue.push(1000 + i));
  }
  CHECK(!queue.push(9999));

  for (std::uint64_t i = 0; i < 4; ++i) {
    std::uint64_t value = 0;
    CHECK(queue.pop(value));
    CHECK(value == 1000 + i);
  }
  std::uint64_t value = 0;
  CHECK(!queue.pop(value));
}

void check_move_construct(mpmc::queue &queue) {
  mpmc::queue moved(std::move(queue));
  CHECK(moved.push(42));
  std::uint64_t out = 0;
  CHECK(moved.pop(out));
  CHECK(out == 42);
  // NOLINTNEXTLINE(bugprone-use-after-move, hicpp-invalid-access-moved, clang-analyzer-cplusplus.Move): documented moved-from state
  CHECK(!queue.push(1));
  std::uint64_t empty_out = 0;
  CHECK(!queue.pop(empty_out));
}

void check_move_assign() {
  mpmc::queue queue_a(4);
  mpmc::queue queue_b(4);
  CHECK(queue_a.push(11));
  CHECK(queue_b.push(22));
  queue_a = std::move(queue_b); // destroys a's nonempty queue, takes b's
  std::uint64_t out = 0;
  CHECK(queue_a.pop(out));
  CHECK(out == 22);
  // NOLINTNEXTLINE(bugprone-use-after-move, hicpp-invalid-access-moved, clang-analyzer-cplusplus.Move): documented moved-from state
  CHECK(!queue_b.push(33)); // moved-from
  /* Move through an alias so the deliberate self-move is not mistaken for a
   * typo by -Wself-move. */
  mpmc::queue &self = queue_a;
  queue_a = std::move(self); // self-move must leave a usable
  CHECK(queue_a.push(44));
  CHECK(queue_a.pop(out));
  CHECK(out == 44);
}

void check_invalid_geometry() {
  bool invalid_threw = false;
  try {
    const mpmc::queue invalid(3);
  } catch (const std::invalid_argument &) {
    invalid_threw = true;
  }
  CHECK(invalid_threw);
}

auto main() -> int try {
  mpmc::queue queue(4);
  check_fifo(queue);
  check_move_construct(queue);
  check_move_assign();
  check_invalid_geometry();

  if (test_counters::failures != 0) {
    std::string summary =
        std::to_string(test_counters::failures) + " failure(s)\n";
    require_write(std::fputs(summary.c_str(), stderr));
    return 1;
  }
  std::puts("cpp: ok");
  return 0;
} catch (const std::exception &e) {
  (void)std::fputs("cpp: unexpected exception: ", stderr);
  (void)std::fputs(e.what(), stderr);
  (void)std::fputs("\n", stderr);
  return 1;
}
