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

#include <atomic>
#include <chrono>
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
#include <thread>
#include <utility>
#include <vector>

namespace {

template <typename... Args>
// NOLINTNEXTLINE(misc-include-cleaner): LLVM 18 include model does not map std::format_string to <format>
void print(std::FILE *stream, std::format_string<Args...> format,
           Args &&...args) noexcept {
  try {
    const std::string text = std::format(format, std::forward<Args>(args)...);
    (void)std::fwrite(text.data(), 1, text.size(), stream);
  } catch (...) {
    (void)std::fputs("bench: formatting failed\n", stream);
  }
}

constexpr int kDecimalBase = 10;
constexpr std::uint64_t kDefaultValues = 5000000;
constexpr std::uint64_t kDefaultCapacity = 4096;
constexpr double kMicrosecondsPerSecond = 1e6;
constexpr double kNanosecondsPerSecond = 1e9;

inline void spin_pause() {
#if defined(__x86_64__)
  _mm_pause();
#elif defined(__aarch64__)
  __yield();
#endif
}

struct bench_config {
  std::uint64_t producers;
  std::uint64_t consumers;
  std::uint64_t per_producer;
  std::uint64_t capacity;
};

struct bench_state {
  bench_state(mpmc::queue *target, std::size_t consumers)
      : queue(target), consumer_sums(consumers, 0) {}

  mpmc::queue *queue;
  std::atomic<bool> start{false};
  std::atomic<std::uint64_t> ready{0};
  std::vector<std::uint64_t> consumer_sums;
};

auto parse_config(int argc, char **argv) -> bench_config {
  bench_config config{
      argc > 1 ? std::strtoull(*std::next(argv, 1), nullptr, kDecimalBase) : 1,
      argc > 2 ? std::strtoull(*std::next(argv, 2), nullptr, kDecimalBase) : 1,
      argc > 3 ? std::strtoull(*std::next(argv, 3), nullptr, kDecimalBase)
               : kDefaultValues,
      argc > 4 ? std::strtoull(*std::next(argv, 4), nullptr, kDecimalBase)
               : kDefaultCapacity,
  };
  if (config.producers == 0 || config.consumers == 0 ||
      config.per_producer == 0) {
    print(stderr, "producers, consumers, and work must be positive\n");
    std::_Exit(1);
  }
  if (config.producers > UINT64_MAX / config.per_producer) {
    print(stderr, "work size overflows\n");
    std::_Exit(1);
  }
  if (config.producers > UINT64_MAX - config.consumers) {
    print(stderr, "thread count overflows\n");
    std::_Exit(1);
  }
  if (config.producers + config.consumers >
      std::numeric_limits<std::size_t>::max() / sizeof(std::thread)) {
    print(stderr, "thread count too large\n");
    std::_Exit(1);
  }
  return config;
}

auto create_queue(std::uint64_t capacity) -> std::unique_ptr<mpmc::queue> {
  try {
    return std::make_unique<mpmc::queue>(capacity);
  } catch (const std::exception &error) {
    print(stderr, "create failed: {}\n", error.what());
    std::_Exit(1);
  }
}

struct producer_task {
  std::uint64_t index;
  std::uint64_t count;
};

struct consumer_task {
  std::uint64_t index;
  std::uint64_t count;
};

void await_start(bench_state &state) {
  state.ready.fetch_add(1, std::memory_order_release);
  while (!state.start.load(std::memory_order_acquire)) {
    spin_pause();
  }
}

void run_producer(bench_state &state, producer_task task) {
  await_start(state);
  for (std::uint64_t i = 0; i < task.count; ++i) {
    const std::uint64_t value = task.index * task.count + i;
    while (!state.queue->push(value)) {
      spin_pause();
    }
  }
}

void run_consumer(bench_state &state, consumer_task task) {
  await_start(state);
  std::uint64_t value = 0;
  std::uint64_t sum = 0;
  for (std::uint64_t i = 0; i < task.count; ++i) {
    while (!state.queue->pop(value)) {
      spin_pause();
    }
    sum += value;
  }
  state.consumer_sums[static_cast<std::size_t>(task.index)] = sum;
}

[[nodiscard]] auto expected_sum(std::uint64_t total) -> std::uint64_t {
  return (total % 2 == 0) ? (total / 2) * (total - 1)
                          : total * ((total - 1) / 2);
}

[[nodiscard]] auto sum_consumers(const bench_state &state) -> std::uint64_t {
  std::uint64_t observed = 0;
  for (const std::uint64_t sum : state.consumer_sums) {
    observed += sum;
  }
  return observed;
}

void print_result(const bench_config &config, std::uint64_t total,
                  double seconds) {
  print(stdout,
        "{}P/{}C cap {}: {} values in {:.3f} s, {:.1f} M transfers/s, {:.2f} "
        "ns/transfer\n",
        config.producers, config.consumers, config.capacity, total, seconds,
        static_cast<double>(total) / seconds / kMicrosecondsPerSecond,
        seconds * kNanosecondsPerSecond / static_cast<double>(total));
}

} // namespace

auto main(int argc, char **argv) -> int try {
  const bench_config config = parse_config(argc, argv);
  std::unique_ptr<mpmc::queue> queue = create_queue(config.capacity);

  const std::uint64_t total = config.producers * config.per_producer;
  const std::uint64_t per_consumer = total / config.consumers;
  const std::uint64_t consumer_remainder = total % config.consumers;

  bench_state state(queue.get(), static_cast<std::size_t>(config.consumers));
  std::vector<std::thread> threads;
  threads.reserve(
      static_cast<std::size_t>(config.producers + config.consumers));

  for (std::uint64_t producer_index = 0; producer_index < config.producers;
       ++producer_index) {
    threads.emplace_back(run_producer, std::ref(state),
                         producer_task{producer_index, config.per_producer});
  }
  for (std::uint64_t consumer_index = 0; consumer_index < config.consumers;
       ++consumer_index) {
    const std::uint64_t count =
        per_consumer +
        (consumer_index < consumer_remainder ? std::uint64_t{1} : 0);
    threads.emplace_back(run_consumer, std::ref(state),
                         consumer_task{consumer_index, count});
  }

  while (state.ready.load(std::memory_order_acquire) !=
         config.producers + config.consumers) {
    spin_pause();
  }

  const auto begin = std::chrono::steady_clock::now();
  state.start.store(true, std::memory_order_release);
  for (auto &thread : threads) {
    thread.join();
  }
  const auto end = std::chrono::steady_clock::now();
  const double seconds = std::chrono::duration<double>(end - begin).count();

  const std::uint64_t observed = sum_consumers(state);
  const std::uint64_t expected = expected_sum(total);
  if (observed != expected) {
    print(stderr, "value check failed: got {}, expected {}\n", observed,
          expected);
    return 1;
  }

  print_result(config, total, seconds);
  return 0;
} catch (const std::exception &e) {
  print(stderr, "bench: uncaught exception: {}\n", e.what());
  return 1;
} catch (...) {
  print(stderr, "bench: uncaught unknown exception\n");
  return 1;
}
