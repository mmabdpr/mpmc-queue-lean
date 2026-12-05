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
 * Historical same-shape throughput comparison against the external C++
 * `mpmc-queue` reference checkout.
 *
 * The reference queue is not vendored.  A real comparison requires cloning
 * it and checking out the pinned commit:
 *
 *   git clone https://github.com/mmabdpr/mpmc-queue /path/to/mpmc-queue
 *   git -C /path/to/mpmc-queue checkout \
 *     0b980ff60ee9164252b3e4ff5a0c5f03a048ef84
 *   c++ -O3 -std=c++20 -I bindings/c/include \
 *     -I /path/to/mpmc-queue/include bench/compare.cpp \
 *     bazel-bin/bindings/c/libmpmc.a -lpthread -o mpmc_compare
 *   ./mpmc_compare 5 2000000
 *   ./mpmc_compare 20 1000000 1 1   # one topology
 *
 * LIMITATION: `bench/reference/mpmc_queue.hpp` is an ANALYSIS-ONLY,
 * UN-LINKABLE stub with declarations but no definitions, used solely so
 * clang-tidy and the manual `//bench:compare` CodeQL extraction library can
 * compile this file without the external checkout.  It refuses to compile
 * unless `MPMC_REFERENCE_ANALYSIS_ONLY` is defined, and only those analysis
 * profiles define it.  Because the members are never defined, a program built
 * against `-I bench/reference` cannot link.  It is not the reference
 * implementation, it is never part of a runnable benchmark build or the
 * documented compile line.  Do not cite such a run as comparison evidence.  A
 * real comparison requires the pinned external checkout above.
 *
 * Both queues run the same producer/consumer topology, the same value
 * sequence, and the same start barrier.  The numbers are medians of
 * `rounds` runs.  This is a parity check, not the calibrated comparison
 * profile of the C++ repository.
 */
#include "mpmc.h"

#include <mpmc/mpmc_queue.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <climits>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <format>
#include <functional>
#if defined(__x86_64__)
#include <immintrin.h>
#elif defined(__aarch64__)
#include <arm_acle.h>
#endif
#include <iterator>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace {

using u64 = std::uint64_t;
using clock_type = std::chrono::steady_clock;

template <typename... Args>
// NOLINTNEXTLINE(misc-include-cleaner): LLVM 18 include model does not map std::format_string to <format>
void print(std::FILE *stream, std::format_string<Args...> format,
           Args &&...args) noexcept {
  try {
    const std::string text = std::format(format, std::forward<Args>(args)...);
    (void)std::fwrite(text.data(), 1, text.size(), stream);
  } catch (...) {
    (void)std::fputs("compare: formatting failed\n", stream);
  }
}

constexpr int kDecimalBase = 10;
constexpr std::size_t kDefaultSlots = 4096;
constexpr double kMicrosecondsPerSecond = 1e6;
constexpr u64 kDefaultPerProducer = 2000000;

inline void spin_pause() {
#if defined(__x86_64__)
  _mm_pause();
#elif defined(__aarch64__)
  __yield();
#endif
}

auto parse_int(const char *text) -> int {
  char *end = nullptr;
  const std::int64_t value = std::strtol(text, &end, kDecimalBase);
  if (end == text || *end != '\0' || value < INT_MIN || value > INT_MAX) {
    print(stderr, "invalid integer argument: {}\n", text);
    std::_Exit(1);
  }
  return static_cast<int>(value);
}

/* Complete-decimal `uint64_t` parser: empty input, a sign, trailing junk,
 * and overflow are rejected instead of silently wrapping or truncating. */
auto parse_u64(const char *text, u64 *out) -> bool {
  if (text == nullptr || *text == '\0') {
    return false;
  }
  u64 value = 0;
  for (const char character : std::string_view(text)) {
    if (character < '0' || character > '9') {
      return false;
    }
    const u64 digit = static_cast<u64>(character - '0');
    if (value > (std::numeric_limits<u64>::max() - digit) / kDecimalBase) {
      return false;
    }
    value = value * kDecimalBase + digit;
  }
  *out = value;
  return true;
}

struct ours {
  explicit ours(std::size_t capacity) : q(capacity) {}
  auto push(u64 value) -> bool { return q.push(value); }
  auto pop(u64 &value) -> bool { return q.pop(value); }
  mpmc::queue q;
};

struct reference {
  explicit reference(std::size_t capacity) : q(std::make_unique<Q>()) {
    (void)capacity;
  }
  [[nodiscard]] auto push(u64 value) const -> bool {
    return q->try_push(value);
  }
  [[nodiscard]] auto pop(u64 &value) const -> bool { return q->try_pop(value); }
  using Q = mpmc::mpmc_queue<u64, kDefaultSlots, std::uint32_t>;
  std::unique_ptr<Q> q;
};

template <class Q>
void producer_worker(Q &queue, std::atomic<bool> &start,
                     std::atomic<u64> &ready, u64 per_producer,
                     int producer_index) {
  ready.fetch_add(1, std::memory_order_release);
  while (!start.load(std::memory_order_acquire)) {
    spin_pause();
  }
  for (u64 i = 0; i < per_producer; ++i) {
    const u64 value = static_cast<u64>(producer_index) * per_producer + i;
    while (!queue.push(value)) {
      spin_pause();
    }
  }
}

template <class Q>
void consumer_worker(Q &queue, std::atomic<bool> &start,
                     std::atomic<u64> &ready, u64 count) {
  ready.fetch_add(1, std::memory_order_release);
  while (!start.load(std::memory_order_acquire)) {
    spin_pause();
  }
  u64 value = 0;
  for (u64 i = 0; i < count; ++i) {
    while (!queue.pop(value)) {
      spin_pause();
    }
  }
}

inline void validate_topology(int producers, int consumers, u64 per_producer) {
  if (producers <= 0 || consumers <= 0 ||
      per_producer > UINT64_MAX / static_cast<u64>(producers) ||
      producers > INT_MAX - consumers) {
    print(stderr, "invalid topology or work size\n");
    std::_Exit(1);
  }
}

template <class Q>
auto run_once(int producers, int consumers, u64 per_producer) -> double {
  validate_topology(producers, consumers, per_producer);
  Q queue(kDefaultSlots);
  const u64 total = per_producer * static_cast<u64>(producers);
  const u64 per_consumer = total / static_cast<u64>(consumers);
  const u64 remainder = total % static_cast<u64>(consumers);

  std::atomic<bool> start{false};
  std::atomic<u64> ready{0};
  std::vector<std::thread> threads;
  threads.reserve(producers + consumers);

  for (int producer_index = 0; producer_index < producers; ++producer_index) {
    threads.emplace_back(producer_worker<Q>, std::ref(queue), std::ref(start),
                         std::ref(ready), per_producer, producer_index);
  }
  for (int consumer_index = 0; consumer_index < consumers; ++consumer_index) {
    const u64 count =
        per_consumer + (consumer_index < static_cast<int>(remainder) ? 1 : 0);
    threads.emplace_back(consumer_worker<Q>, std::ref(queue), std::ref(start),
                         std::ref(ready), count);
  }

  const u64 expected =
      static_cast<u64>(producers) + static_cast<u64>(consumers);
  while (ready.load(std::memory_order_acquire) != expected) {
    spin_pause();
  }
  const auto begin = clock_type::now();
  start.store(true, std::memory_order_release);
  for (auto &thread : threads) {
    thread.join();
  }
  const auto end = clock_type::now();
  const double seconds = std::chrono::duration<double>(end - begin).count();
  return static_cast<double>(total) / seconds / kMicrosecondsPerSecond;
}

struct comparison_setup {
  int producers;
  int consumers;
  u64 per_producer;
  int rounds;
  bool print_rounds;
};

struct comparison_rates {
  double a;
  double b;
};

template <class A, class B>
void compare_pair(const comparison_setup &setup, comparison_rates &rates) {
  std::vector<double> a_rates;
  std::vector<double> b_rates;
  a_rates.reserve(static_cast<std::size_t>(setup.rounds));
  b_rates.reserve(static_cast<std::size_t>(setup.rounds));
  for (int round = 0; round < setup.rounds; ++round) {
    // Alternate which queue runs first so slow drift in host load affects
    // both sides roughly equally.
    double rate_a = 0.0;
    double rate_b = 0.0;
    if (round % 2 == 0) {
      rate_a =
          run_once<A>(setup.producers, setup.consumers, setup.per_producer);
      rate_b =
          run_once<B>(setup.producers, setup.consumers, setup.per_producer);
    } else {
      rate_b =
          run_once<B>(setup.producers, setup.consumers, setup.per_producer);
      rate_a =
          run_once<A>(setup.producers, setup.consumers, setup.per_producer);
    }
    if (setup.print_rounds) {
      print(stdout, "  round {:2}: ours {:7.1f}  reference {:7.1f}\n", round,
            rate_a, rate_b);
    }
    a_rates.push_back(rate_a);
    b_rates.push_back(rate_b);
  }
  std::sort(a_rates.begin(), a_rates.end());
  std::sort(b_rates.begin(), b_rates.end());
  rates.a = a_rates[a_rates.size() / 2];
  rates.b = b_rates[b_rates.size() / 2];
  if (setup.print_rounds) {
    print(stdout, "  ours min/med/max {:.1f} / {:.1f} / {:.1f}\n",
          a_rates.front(), rates.a, a_rates.back());
    print(stdout, "  ref  min/med/max {:.1f} / {:.1f} / {:.1f}\n",
          b_rates.front(), rates.b, b_rates.back());
  }
}

} // namespace

auto main(int argc, char **argv) -> int try {
  const int rounds = argc > 1 ? parse_int(*std::next(argv, 1)) : 5;
  u64 per = kDefaultPerProducer;
  if (argc > 2 && !parse_u64(*std::next(argv, 2), &per)) {
    print(stderr, "invalid per-producer work value: {}\n", *std::next(argv, 2));
    return 1;
  }
  const int only_p = argc > 3 ? parse_int(*std::next(argv, 3)) : 0;
  const int only_c = argc > 4 ? parse_int(*std::next(argv, 4)) : 0;
  const bool print_rounds = argc > 5 && parse_int(*std::next(argv, 5)) != 0;
  if (rounds <= 0 || per == 0) {
    print(stderr, "rounds and work must be positive\n");
    return 1;
  }
  print(stdout, "rounds={} per_producer={}\n", rounds, per);

  auto compare_one = [&](const comparison_setup &setup,
                         comparison_rates &rates) {
    compare_pair<ours, reference>(setup, rates);
  };
  if (only_p > 0 && only_c > 0) {
    comparison_rates rates{};
    compare_one({only_p, only_c, per, rounds, print_rounds}, rates);
    print(stdout,
          "{}P/{}C  ours {:7.1f} M/s   reference {:7.1f} M/s   ratio {:.2f}\n",
          only_p, only_c, rates.a, rates.b, rates.a / rates.b);
    return 0;
  }
  for (auto [p, c] : {std::pair{1, 1}, {2, 2}, {4, 4}, {4, 1}, {1, 4}}) {
    comparison_rates rates{};
    compare_one({p, c, per, rounds, print_rounds}, rates);
    print(stdout,
          "{}P/{}C  ours {:7.1f} M/s   reference {:7.1f} M/s   ratio {:.2f}\n",
          p, c, rates.a, rates.b, rates.a / rates.b);
  }
  return 0;
} catch (const std::exception &e) {
  print(stderr, "compare: uncaught exception: {}\n", e.what());
  return 1;
} catch (...) {
  print(stderr, "compare: uncaught unknown exception\n");
  return 1;
}
