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
 * Bare in-process kernel comparator.
 *
 * This is the ablation floor for the shared-memory channel: the same Lean
 * checked queue kernel in one process with ordinary threads, no shared
 * memory object, no descriptor copy, no payload.  It answers "how much of
 * the cross-process result is the kernel versus the channel machinery?".
 *
 * Build:
 *   clang++ -O3 -std=c++17 -I include bench/shm/kernel_bench.cpp \
 *       build-shm-final2/libmpmc.a -lpthread -o .bench/build/kernel_bench
 */
#include "mpmc.h"

#include "bench_common.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cinttypes>
#include <climits>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <string>
#include <thread>
#include <vector>

namespace {

using u64 = std::uint64_t;

struct options {
  std::uint32_t producers = 1;
  std::uint32_t consumers = 1;
  u64 messages_per_producer = 2000000;
  std::uint32_t reps = 5;
  std::uint32_t warmup = 1;
  u64 slots = 4096;
  bool pin = true;
  std::string json;
  std::string label = "mpmc-kernel";
};

struct run_result {
  bool ok = false;
  bool warmup = false;
  double seconds = 0.0;
  u64 messages = 0;
  std::string error;
};

auto median(std::vector<double> values) -> double {
  if (values.empty()) {
    return 0.0;
  }
  std::sort(values.begin(), values.end());
  const std::size_t middle = values.size() / 2;
  if (values.size() % 2 == 0) {
    return 0.5 * (values[middle - 1] + values[middle]);
  }
  return values[middle];
}

auto run_once(const options &opts, bool warmup) -> run_result {
  run_result result;
  result.warmup = warmup;
  u64 total = 0;
  if (!mpmc_bench::checked_mul_u64(opts.producers, opts.messages_per_producer,
                                   &total)) {
    result.error = "message count overflows";
    return result;
  }
  result.messages = total;

  mpmc::queue queue(opts.slots);
  std::atomic<bool> start{false};
  std::atomic<std::uint64_t> ready{0};
  std::vector<std::thread> threads;
  threads.reserve(static_cast<std::size_t>(opts.producers) + opts.consumers);
  std::vector<std::uint64_t> sums(opts.consumers, 0);
  std::vector<std::uint64_t> counts(opts.consumers, 0);

  for (std::uint32_t producer_index = 0; producer_index < opts.producers;
       ++producer_index) {
    threads.emplace_back([&, producer_index] {
      mpmc_bench::apply_placement(opts.pin, static_cast<int>(producer_index));
      ready.fetch_add(1, std::memory_order_release);
      while (!start.load(std::memory_order_acquire)) {
        mpmc_bench::spin_pause();
      }
      for (u64 i = 0; i < opts.messages_per_producer; ++i) {
        const u64 value =
            static_cast<u64>(producer_index) * opts.messages_per_producer + i;
        while (!queue.push(value)) {
          mpmc_bench::spin_pause();
        }
      }
    });
  }
  for (std::uint32_t consumer_index = 0; consumer_index < opts.consumers;
       ++consumer_index) {
    const u64 quota = total / opts.consumers +
                      (consumer_index < total % opts.consumers ? 1 : 0);
    threads.emplace_back([&, consumer_index, quota] {
      mpmc_bench::apply_placement(
          opts.pin, static_cast<int>(opts.producers + consumer_index));
      ready.fetch_add(1, std::memory_order_release);
      while (!start.load(std::memory_order_acquire)) {
        mpmc_bench::spin_pause();
      }
      u64 value = 0;
      u64 sum = 0;
      for (u64 i = 0; i < quota; ++i) {
        while (!queue.pop(value)) {
          mpmc_bench::spin_pause();
        }
        sum += value;
      }
      sums[consumer_index] = sum;
      counts[consumer_index] = quota;
    });
  }

  while (ready.load(std::memory_order_acquire) !=
         static_cast<std::uint64_t>(opts.producers) + opts.consumers) {
    mpmc_bench::spin_pause();
  }
  const double begin = mpmc_bench::now_seconds();
  start.store(true, std::memory_order_release);
  for (std::thread &thread : threads) {
    thread.join();
  }
  result.seconds = mpmc_bench::now_seconds() - begin;

  u64 observed = 0;
  u64 observed_count = 0;
  for (std::uint32_t consumer_index = 0; consumer_index < opts.consumers;
       ++consumer_index) {
    observed += sums[consumer_index];
    observed_count += counts[consumer_index];
  }
  const u64 expected =
      (total % 2 == 0) ? (total / 2) * (total - 1) : total * ((total - 1) / 2);
  if (observed != expected || observed_count != total) {
    result.error = "value check failed";
  } else {
    result.ok = true;
  }
  return result;
}

} /* namespace */

auto main(int argc, char **argv) -> int try {
  options opts;
  for (int i = 1; i < argc; ++i) {
    std::string argument = argv[i];
    std::string value;
    const std::size_t equals = argument.find('=');
    if (equals != std::string::npos) {
      value = argument.substr(equals + 1);
      argument = argument.substr(0, equals);
    } else if (i + 1 < argc) {
      value = argv[++i];
    }
    const auto number = [&]() {
      u64 parsed = 0;
      if (!mpmc_bench::parse_u64(value.c_str(), &parsed)) {
        (void)std::fprintf(stderr, "kernel_bench: bad value for %s\n",
                           argument.c_str());
        /* `_Exit` keeps the fatal path free of `exit`'s process-global
         * cleanup; stderr is unbuffered. */
        std::_Exit(2);
      }
      return parsed;
    };
    const auto count32 = [&]() {
      std::uint32_t parsed = 0;
      if (!mpmc_bench::parse_u32(value.c_str(), &parsed)) {
        (void)std::fprintf(stderr, "kernel_bench: bad value for %s\n",
                           argument.c_str());
        std::_Exit(2);
      }
      return parsed;
    };
    if (argument == "--producers") {
      opts.producers = count32();
    } else if (argument == "--consumers") {
      opts.consumers = count32();
    } else if (argument == "--messages-per-producer" ||
               argument == "--messages") {
      opts.messages_per_producer = number();
    } else if (argument == "--reps") {
      opts.reps = count32();
    } else if (argument == "--warmup") {
      opts.warmup = count32();
    } else if (argument == "--slots") {
      opts.slots = number();
    } else if (argument == "--pin") {
      opts.pin = number() != 0;
    } else if (argument == "--json") {
      opts.json = value;
    } else if (argument == "--label") {
      opts.label = value;
    } else if (argument == "--help" || argument == "-h") {
      std::printf("usage: kernel_bench [--producers N --consumers N "
                  "--messages-per-producer N --slots N --reps N --warmup N "
                  "--pin 0|1 --json FILE --label NAME]\n");
      return 0;
    } else {
      (void)std::fprintf(stderr, "kernel_bench: unknown argument %s\n",
                         argument.c_str());
      return 2;
    }
  }
  if (opts.producers == 0 || opts.consumers == 0) {
    (void)std::fprintf(
        stderr, "kernel_bench: need at least one producer and consumer\n");
    return 2;
  }
  if (opts.messages_per_producer == 0) {
    (void)std::fprintf(
        stderr, "kernel_bench: messages-per-producer must be positive\n");
    return 2;
  }
  if (static_cast<u64>(opts.producers) + opts.consumers >
      static_cast<u64>(INT_MAX)) {
    (void)std::fprintf(stderr,
                       "kernel_bench: producer and consumer counts exceed the "
                       "placement range\n");
    return 2;
  }
  u64 total_messages = 0;
  if (!mpmc_bench::checked_mul_u64(opts.producers, opts.messages_per_producer,
                                   &total_messages)) {
    (void)std::fprintf(stderr,
                       "kernel_bench: message count overflows 64 bits\n");
    return 2;
  }
  /* The expected-value check sums 0..total-1; reject a product that would
   * wrap that triangular sum. */
  u64 expected_sum = 0;
  if (!mpmc_bench::checked_mul_u64(total_messages, total_messages - 1,
                                   &expected_sum)) {
    (void)std::fprintf(stderr,
                       "kernel_bench: value-check sum overflows 64 bits\n");
    return 2;
  }
  (void)expected_sum;
  u64 total_runs = 0;
  if (!mpmc_bench::checked_add_u64(opts.warmup, opts.reps, &total_runs) ||
      total_runs <= opts.warmup) {
    (void)std::fprintf(
        stderr,
        "kernel_bench: warmup + reps must include at least one measured run\n");
    return 2;
  }

  std::printf("kernel_bench: %uP/%uC slots %llu messages/producer %llu\n",
              opts.producers, opts.consumers,
              static_cast<unsigned long long>(opts.slots),
              static_cast<unsigned long long>(opts.messages_per_producer));

  std::vector<run_result> runs;
  std::vector<double> rates;
  std::size_t failures = 0;
  for (u64 rep = 0; rep < total_runs; ++rep) {
    const bool warmup = rep < opts.warmup;
    run_result result = run_once(opts, warmup);
    runs.push_back(result);
    const double rate =
        result.seconds > 0.0
            ? static_cast<double>(result.messages) / result.seconds
            : 0.0;
    std::printf(
        "run %llu%s: %s %.6f s  %.2f M transfer/s  %.1f ns/transfer%s%s\n",
        static_cast<unsigned long long>(rep), warmup ? " (warmup)" : "",
        result.ok ? "ok" : "FAIL", result.seconds, rate / 1e6,
        rate > 0.0 ? 1e9 / rate : 0.0, result.error.empty() ? "" : "  ",
        result.error.c_str());
    if (!warmup) {
      if (result.ok) {
        rates.push_back(rate);
      } else {
        ++failures;
      }
    }
  }

  const double med = median(rates);
  std::printf(
      "summary %uP/%uC: median %.2f M transfer/s (min %.2f, max "
      "%.2f), %.1f ns, failed %zu/%u\n",
      opts.producers, opts.consumers, med / 1e6,
      rates.empty() ? 0.0 : *std::min_element(rates.begin(), rates.end()) / 1e6,
      rates.empty() ? 0.0 : *std::max_element(rates.begin(), rates.end()) / 1e6,
      med > 0.0 ? 1e9 / med : 0.0, failures, opts.reps);

  if (!opts.json.empty()) {
    FILE *file = std::fopen(opts.json.c_str(), "wb");
    if (file == nullptr) {
      (void)std::fprintf(stderr, "kernel_bench: cannot write %s: %s\n",
                         opts.json.c_str(),
                         mpmc_bench::error_text(errno).c_str());
      return 1;
    } else {
      (void)std::fprintf(file, "{\n  \"schema\": \"mpmc-shm-bench/1\",\n");
      (void)std::fprintf(file,
                         "  \"implementation\": \"mpmc-kernel-inprocess\",\n");
      (void)std::fprintf(file, "  \"label\": \"%s\",\n",
                         mpmc_bench::json_escape(opts.label).c_str());
      (void)std::fprintf(file, "  \"mode\": \"kernel-throughput\",\n");
      (void)std::fprintf(file, "  \"producers\": %u, \"consumers\": %u,\n",
                         opts.producers, opts.consumers);
      (void)std::fprintf(file, "  \"slots\": %llu,\n",
                         static_cast<unsigned long long>(opts.slots));
      const auto message_count = static_cast<std::uint64_t>(
          opts.messages_per_producer * opts.producers);
      (void)std::fprintf(file, "  \"messages\": %" PRIu64 ",\n", message_count);
      (void)std::fprintf(file, "  \"pinned\": %s,\n",
                         opts.pin ? "true" : "false");
      (void)std::fprintf(
          file, "  \"host\": \"%s\",\n",
          mpmc_bench::json_escape(mpmc_bench::host_description()).c_str());
      (void)std::fprintf(file, "  \"timer_quantum_ns\": %.3f,\n",
                         mpmc_bench::estimate_timer_quantum_ns());
      (void)std::fprintf(file, "  \"runs\": [\n");
      for (std::size_t i = 0; i < runs.size(); ++i) {
        const run_result &run = runs[i];
        const double rate =
            run.seconds > 0.0 ? static_cast<double>(run.messages) / run.seconds
                              : 0.0;
        (void)std::fprintf(file,
                           "    {\"rep\": %zu, \"warmup\": %s, \"ok\": %s, "
                           "\"seconds\": %.9g, \"msg_per_s\": %.9g}%s\n",
                           i, run.warmup ? "true" : "false",
                           run.ok ? "true" : "false", run.seconds, rate,
                           i + 1 == runs.size() ? "" : ",");
      }
      (void)std::fprintf(file, "  ],\n");
      (void)std::fprintf(
          file,
          "  \"summary\": {\"msg_per_s_median\": %.9g, "
          "\"msg_per_s_min\": %.9g, \"msg_per_s_max\": %.9g, "
          "\"ns_per_transfer_median\": %.9g, "
          "\"measured_runs\": %zu, \"failed_runs\": %zu}\n",
          med,
          rates.empty() ? 0.0 : *std::min_element(rates.begin(), rates.end()),
          rates.empty() ? 0.0 : *std::max_element(rates.begin(), rates.end()),
          med > 0.0 ? 1e9 / med : 0.0, rates.size(), [&runs]() {
            std::size_t failed = 0;
            for (const run_result &run : runs) {
              if (!run.warmup && !run.ok) {
                ++failed;
              }
            }
            return failed;
          }());
      (void)std::fprintf(file, "}\n");
      int artifact_error = 0;
      if (std::ferror(file) != 0) {
        artifact_error = errno != 0 ? errno : EIO;
      }
      if (std::fclose(file) != 0 && artifact_error == 0) {
        artifact_error = errno != 0 ? errno : EIO;
      }
      if (artifact_error != 0) {
        (void)std::fprintf(stderr, "kernel_bench: failed to write %s: %s\n",
                           opts.json.c_str(),
                           mpmc_bench::error_text(artifact_error).c_str());
        return 1;
      }
    }
  }
  return failures == 0 ? 0 : 1;
} catch (const std::exception &e) {
  (void)std::fprintf(stderr, "kernel_bench: uncaught exception: %s\n",
                     e.what());
  return 1;
} catch (...) {
  (void)std::fprintf(stderr, "kernel_bench: uncaught unknown exception\n");
  return 1;
}
