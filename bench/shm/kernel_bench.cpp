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
#include <functional>
#include <span>
#include <string>
#include <thread>
#include <vector>

namespace {

using u64 = std::uint64_t;

constexpr double kMedianQuantile = 0.5;
constexpr double kMicrosecondsPerSecond = 1e6;
constexpr double kNanosecondsPerSecond = 1e9;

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
    return kMedianQuantile * (values[middle - 1] + values[middle]);
  }
  return values[middle];
}

struct producer_task {
  std::uint32_t index;
};

struct consumer_task {
  std::uint32_t index;
  u64 quota;
};

struct worker_state {
  mpmc::queue *queue = nullptr;
  std::atomic<bool> start{false};
  std::atomic<std::uint64_t> ready{0};
  bool pin = false;
  std::uint32_t producers = 0;
  u64 messages_per_producer = 0;
  std::vector<std::uint64_t> *sums = nullptr;
  std::vector<std::uint64_t> *counts = nullptr;
};

void await_start(worker_state &state) {
  state.ready.fetch_add(1, std::memory_order_release);
  while (!state.start.load(std::memory_order_acquire)) {
    mpmc_bench::spin_pause();
  }
}

void run_producer(worker_state &state, producer_task task) {
  mpmc_bench::apply_placement(state.pin, static_cast<int>(task.index));
  await_start(state);
  for (u64 i = 0; i < state.messages_per_producer; ++i) {
    const u64 value =
        static_cast<u64>(task.index) * state.messages_per_producer + i;
    while (!state.queue->push(value)) {
      mpmc_bench::spin_pause();
    }
  }
}

void run_consumer(worker_state &state, consumer_task task) {
  mpmc_bench::apply_placement(state.pin,
                              static_cast<int>(state.producers + task.index));
  await_start(state);
  u64 value = 0;
  u64 sum = 0;
  for (u64 i = 0; i < task.quota; ++i) {
    while (!state.queue->pop(value)) {
      mpmc_bench::spin_pause();
    }
    sum += value;
  }
  (*state.sums)[task.index] = sum;
  (*state.counts)[task.index] = task.quota;
}

auto observed_sum(const std::vector<std::uint64_t> &sums) -> u64 {
  u64 observed = 0;
  for (const u64 value : sums) {
    observed += value;
  }
  return observed;
}

auto observed_count(const std::vector<std::uint64_t> &counts) -> u64 {
  u64 observed = 0;
  for (const u64 value : counts) {
    observed += value;
  }
  return observed;
}

auto expected_sum(u64 total) -> u64 {
  return (total % 2 == 0) ? (total / 2) * (total - 1)
                          : total * ((total - 1) / 2);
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
  std::vector<std::thread> threads;
  threads.reserve(static_cast<std::size_t>(opts.producers) + opts.consumers);
  std::vector<std::uint64_t> sums(opts.consumers, 0);
  std::vector<std::uint64_t> counts(opts.consumers, 0);
  worker_state state{
      &queue, {},     {}, opts.pin, opts.producers, opts.messages_per_producer,
      &sums,  &counts};

  for (std::uint32_t producer_index = 0; producer_index < opts.producers;
       ++producer_index) {
    threads.emplace_back(run_producer, std::ref(state),
                         producer_task{producer_index});
  }
  for (std::uint32_t consumer_index = 0; consumer_index < opts.consumers;
       ++consumer_index) {
    const u64 quota = total / opts.consumers +
                      (consumer_index < total % opts.consumers ? 1 : 0);
    threads.emplace_back(run_consumer, std::ref(state),
                         consumer_task{consumer_index, quota});
  }

  while (state.ready.load(std::memory_order_acquire) !=
         static_cast<std::uint64_t>(opts.producers) + opts.consumers) {
    mpmc_bench::spin_pause();
  }
  const double begin = mpmc_bench::now_seconds();
  state.start.store(true, std::memory_order_release);
  for (std::thread &thread : threads) {
    thread.join();
  }
  result.seconds = mpmc_bench::now_seconds() - begin;

  if (observed_sum(sums) != expected_sum(total) ||
      observed_count(counts) != total) {
    result.error = "value check failed";
  } else {
    result.ok = true;
  }
  return result;
}

struct argument_value {
  std::string name;
  std::string value;
};

enum class parse_action : std::uint8_t { ok, help, unknown };

struct parse_result {
  options opts;
  int exit_code = 0;
  bool should_exit = false;
};

auto take_argument(std::span<char *> arguments,
                   std::size_t &index) -> argument_value {
  std::string name = arguments[index];
  std::string value;
  const std::size_t equals = name.find('=');
  if (equals != std::string::npos) {
    value = name.substr(equals + 1);
    name = name.substr(0, equals);
  } else if (index + 1 < arguments.size()) {
    value = arguments[++index];
  }
  return argument_value{name, value};
}

auto parse_number(const argument_value &argument) -> u64 {
  u64 parsed = 0;
  if (!mpmc_bench::parse_u64(argument.value.c_str(), &parsed)) {
    (void)std::fprintf(stderr, "kernel_bench: bad value for %s\n",
                       argument.name.c_str());
    /* `_Exit` keeps the fatal path free of `exit`'s process-global
     * cleanup; stderr is unbuffered. */
    std::_Exit(2);
  }
  return parsed;
}

auto parse_count32(const argument_value &argument) -> std::uint32_t {
  std::uint32_t parsed = 0;
  if (!mpmc_bench::parse_u32(argument.value.c_str(), &parsed)) {
    (void)std::fprintf(stderr, "kernel_bench: bad value for %s\n",
                       argument.name.c_str());
    std::_Exit(2);
  }
  return parsed;
}

auto apply_option(options &opts,
                  const argument_value &argument) -> parse_action {
  const std::string &name = argument.name;
  if (name == "--producers") {
    opts.producers = parse_count32(argument);
    return parse_action::ok;
  }
  if (name == "--consumers") {
    opts.consumers = parse_count32(argument);
    return parse_action::ok;
  }
  if (name == "--messages-per-producer" || name == "--messages") {
    opts.messages_per_producer = parse_number(argument);
    return parse_action::ok;
  }
  if (name == "--reps") {
    opts.reps = parse_count32(argument);
    return parse_action::ok;
  }
  if (name == "--warmup") {
    opts.warmup = parse_count32(argument);
    return parse_action::ok;
  }
  if (name == "--slots") {
    opts.slots = parse_number(argument);
    return parse_action::ok;
  }
  if (name == "--pin") {
    opts.pin = parse_number(argument) != 0;
    return parse_action::ok;
  }
  if (name == "--json") {
    opts.json = argument.value;
    return parse_action::ok;
  }
  if (name == "--label") {
    opts.label = argument.value;
    return parse_action::ok;
  }
  if (name == "--help" || name == "-h") {
    return parse_action::help;
  }
  return parse_action::unknown;
}

auto parse_arguments(int argc, char **argv) -> parse_result {
  options opts;
  const std::span<char *> arguments(argv, static_cast<std::size_t>(argc));
  std::size_t index = 1;
  while (index < arguments.size()) {
    const argument_value argument = take_argument(arguments, index);
    const parse_action action = apply_option(opts, argument);
    if (action == parse_action::help) {
      std::printf("usage: kernel_bench [--producers N --consumers N "
                  "--messages-per-producer N --slots N --reps N --warmup N "
                  "--pin 0|1 --json FILE --label NAME]\n");
      return parse_result{opts, 0, true};
    }
    if (action == parse_action::unknown) {
      (void)std::fprintf(stderr, "kernel_bench: unknown argument %s\n",
                         argument.name.c_str());
      return parse_result{opts, 2, true};
    }
    ++index;
  }
  return parse_result{opts, 0, false};
}

auto validate_options(const options &opts) -> int {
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
  u64 total_runs = 0;
  if (!mpmc_bench::checked_add_u64(opts.warmup, opts.reps, &total_runs) ||
      total_runs <= opts.warmup) {
    (void)std::fprintf(
        stderr,
        "kernel_bench: warmup + reps must include at least one measured run\n");
    return 2;
  }
  return 0;
}

void print_header(const options &opts) {
  std::printf("kernel_bench: %uP/%uC slots %llu messages/producer %llu\n",
              opts.producers, opts.consumers,
              static_cast<unsigned long long>(opts.slots),
              static_cast<unsigned long long>(opts.messages_per_producer));
}

auto rate_of(const run_result &result) -> double {
  return result.seconds > 0.0
             ? static_cast<double>(result.messages) / result.seconds
             : 0.0;
}

void print_run(std::uint64_t rep, bool warmup, const run_result &result,
               double rate) {
  std::printf(
      "run %llu%s: %s %.6f s  %.2f M transfer/s  %.1f ns/transfer%s%s\n",
      static_cast<unsigned long long>(rep), warmup ? " (warmup)" : "",
      result.ok ? "ok" : "FAIL", result.seconds, rate / kMicrosecondsPerSecond,
      rate > 0.0 ? kNanosecondsPerSecond / rate : 0.0,
      result.error.empty() ? "" : "  ", result.error.c_str());
}

struct run_collection {
  std::vector<run_result> runs;
  std::vector<double> rates;
  std::size_t failures = 0;
};

auto collect_runs(const options &opts, uint64_t total_runs) -> run_collection {
  run_collection collection;
  for (u64 rep = 0; rep < total_runs; ++rep) {
    const bool warmup = rep < opts.warmup;
    const run_result result = run_once(opts, warmup);
    const double rate = rate_of(result);
    print_run(rep, warmup, result, rate);
    if (!warmup) {
      if (result.ok) {
        collection.rates.push_back(rate);
      } else {
        ++collection.failures;
      }
    }
    collection.runs.push_back(result);
  }
  return collection;
}

auto min_rate(const std::vector<double> &rates) -> double {
  return rates.empty() ? 0.0 : *std::min_element(rates.begin(), rates.end());
}

auto max_rate(const std::vector<double> &rates) -> double {
  return rates.empty() ? 0.0 : *std::max_element(rates.begin(), rates.end());
}

void print_summary(const options &opts, double med,
                   const std::vector<double> &rates, std::size_t failures) {
  std::printf("summary %uP/%uC: median %.2f M transfer/s (min %.2f, max "
              "%.2f), %.1f ns, failed %zu/%u\n",
              opts.producers, opts.consumers, med / kMicrosecondsPerSecond,
              min_rate(rates) / kMicrosecondsPerSecond,
              max_rate(rates) / kMicrosecondsPerSecond,
              med > 0.0 ? kNanosecondsPerSecond / med : 0.0, failures,
              opts.reps);
}

auto failed_runs(const std::vector<run_result> &runs) -> std::size_t {
  std::size_t failed = 0;
  for (const run_result &run : runs) {
    if (!run.warmup && !run.ok) {
      ++failed;
    }
  }
  return failed;
}

auto write_json(const options &opts, const std::vector<run_result> &runs,
                const std::vector<double> &rates, double med) -> bool {
  gsl::owner<FILE *> file = std::fopen(opts.json.c_str(), "wb");
  if (file == nullptr) {
    (void)std::fprintf(stderr, "kernel_bench: cannot write %s: %s\n",
                       opts.json.c_str(),
                       mpmc_bench::error_text(errno).c_str());
    return false;
  }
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
  const auto message_count =
      static_cast<std::uint64_t>(opts.messages_per_producer * opts.producers);
  (void)std::fprintf(file, "  \"messages\": %" PRIu64 ",\n", message_count);
  (void)std::fprintf(file, "  \"pinned\": %s,\n", opts.pin ? "true" : "false");
  (void)std::fprintf(
      file, "  \"host\": \"%s\",\n",
      mpmc_bench::json_escape(mpmc_bench::host_description()).c_str());
  (void)std::fprintf(file, "  \"timer_quantum_ns\": %.3f,\n",
                     mpmc_bench::estimate_timer_quantum_ns());
  (void)std::fprintf(file, "  \"runs\": [\n");
  for (std::size_t run_index = 0; run_index < runs.size(); ++run_index) {
    const run_result &run = runs[run_index];
    (void)std::fprintf(file,
                       "    {\"rep\": %zu, \"warmup\": %s, \"ok\": %s, "
                       "\"seconds\": %.9g, \"msg_per_s\": %.9g}%s\n",
                       run_index, run.warmup ? "true" : "false",
                       run.ok ? "true" : "false", run.seconds, rate_of(run),
                       run_index + 1 == runs.size() ? "" : ",");
  }
  (void)std::fprintf(file, "  ],\n");
  (void)std::fprintf(file,
                     "  \"summary\": {\"msg_per_s_median\": %.9g, "
                     "\"msg_per_s_min\": %.9g, \"msg_per_s_max\": %.9g, "
                     "\"ns_per_transfer_median\": %.9g, "
                     "\"measured_runs\": %zu, \"failed_runs\": %zu}\n",
                     med, min_rate(rates), max_rate(rates),
                     med > 0.0 ? kNanosecondsPerSecond / med : 0.0,
                     rates.size(), failed_runs(runs));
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
    return false;
  }
  return true;
}

auto run_benchmark(const options &opts) -> int {
  print_header(opts);
  const std::uint64_t total_runs =
      static_cast<std::uint64_t>(opts.warmup) + opts.reps;
  const run_collection collection = collect_runs(opts, total_runs);
  const double med = median(collection.rates);
  print_summary(opts, med, collection.rates, collection.failures);
  if (!opts.json.empty() &&
      !write_json(opts, collection.runs, collection.rates, med)) {
    return 1;
  }
  return collection.failures == 0 ? 0 : 1;
}

} /* namespace */

auto main(int argc, char **argv) -> int try {
  const parse_result parsed = parse_arguments(argc, argv);
  if (parsed.should_exit) {
    return parsed.exit_code;
  }
  const int invalid = validate_options(parsed.opts);
  if (invalid != 0) {
    return invalid;
  }
  return run_benchmark(parsed.opts);
} catch (const std::exception &e) {
  (void)std::fprintf(stderr, "kernel_bench: uncaught exception: %s\n",
                     e.what());
  return 1;
} catch (...) {
  (void)std::fprintf(stderr, "kernel_bench: uncaught unknown exception\n");
  return 1;
}
