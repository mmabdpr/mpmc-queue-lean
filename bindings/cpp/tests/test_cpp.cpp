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
  bool pushed[4] = {false, false, false, false};
  for (std::uint64_t i = 0; i < 4; ++i) {
    pushed[i] = queue.push(1000 + i);
  }
  const bool overflow_rejected = !queue.push(9999);
  std::uint64_t values[4] = {0, 0, 0, 0};
  bool popped[4] = {false, false, false, false};
  for (std::uint64_t i = 0; i < 4; ++i) {
    popped[i] = queue.pop(values[i]);
  }
  std::uint64_t empty_value = 0;
  const bool empty_pop = queue.pop(empty_value);

  for (std::uint64_t i = 0; i < 4; ++i) {
    CHECK(pushed[i]);
  }
  CHECK(overflow_rejected);
  for (std::uint64_t i = 0; i < 4; ++i) {
    CHECK(popped[i]);
    CHECK(values[i] == 1000 + i);
  }
  CHECK(!empty_pop);
}

void check_move_construct(mpmc::queue &queue) {
  mpmc::queue moved(std::move(queue));
  const bool pushed = moved.push(42);
  std::uint64_t out = 0;
  const bool popped = moved.pop(out);
  // NOLINTNEXTLINE(bugprone-use-after-move, hicpp-invalid-access-moved, clang-analyzer-cplusplus.Move): documented moved-from state
  const bool moved_from_push = queue.push(1);
  std::uint64_t empty_out = 0;
  const bool moved_from_pop = queue.pop(empty_out);

  CHECK(pushed);
  CHECK(popped);
  CHECK(out == 42);
  CHECK(!moved_from_push);
  CHECK(!moved_from_pop);
}

void check_move_assign() {
  mpmc::queue queue_a(4);
  mpmc::queue queue_b(4);
  const bool a_pushed = queue_a.push(11);
  const bool b_pushed = queue_b.push(22);
  queue_a = std::move(queue_b); // destroys a's nonempty queue, takes b's
  std::uint64_t out = 0;
  const bool assigned_pop = queue_a.pop(out);
  const std::uint64_t assigned_value = out;
  // NOLINTNEXTLINE(bugprone-use-after-move, hicpp-invalid-access-moved, clang-analyzer-cplusplus.Move): documented moved-from state
  const bool moved_from_push = queue_b.push(33); // moved-from
  /* Move through an alias so the deliberate self-move is not mistaken for a
   * typo by -Wself-move. */
  mpmc::queue &self = queue_a;
  queue_a = std::move(self); // self-move must leave a usable
  const bool self_pushed = queue_a.push(44);
  std::uint64_t self_out = 0;
  const bool self_pop = queue_a.pop(self_out);

  CHECK(a_pushed);
  CHECK(b_pushed);
  CHECK(assigned_pop);
  CHECK(assigned_value == 22);
  CHECK(!moved_from_push);
  CHECK(self_pushed);
  CHECK(self_pop);
  CHECK(self_out == 44);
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
