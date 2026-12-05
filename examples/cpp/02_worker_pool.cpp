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
 * 02_worker_pool: two producers and three consumers sharing one queue.
 *
 * Scenario: a bounded 1024-slot mpmc::queue connects two producer threads
 * with three worker threads.  Each producer owns a disjoint range of job
 * IDs, so the IDs are unique by construction.  Every consumer marks each
 * delivered ID in a shared observation table; after the producers finish,
 * the main thread pushes one shutdown sentinel per consumer and joins the
 * pool.  The final check proves that every job was delivered exactly once
 * and that all workers stopped cleanly.
 *
 * Build and run:
 *   bazel test //examples/cpp:02_worker_pool --test_output=errors
 */
#include "example_format.h"
#include "mpmc.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <limits>
#include <thread>
#include <utility>
#include <vector>

namespace {

constexpr std::uint64_t kCapacity = 1024;
constexpr std::uint64_t kProducerCount = 2;
constexpr std::uint64_t kConsumerCount = 3;
constexpr std::uint64_t kJobsPerProducer = 20000;
constexpr std::uint64_t kTotalJobs = kProducerCount * kJobsPerProducer;
constexpr std::uint64_t kShutdown = std::numeric_limits<std::uint64_t>::max();

struct error_counter {
  static inline std::atomic<int> errors{0};
};

void note_error(const char *what) {
  if (error_counter::errors.fetch_add(1, std::memory_order_relaxed) == 0) {
    example::print(stderr, example::format("02_worker_pool: {}\n", what));
  }
}

// Joins every spawned thread on destruction, including during unwinding.
class thread_group {
public:
  thread_group() = default;
  thread_group(const thread_group &) = delete;
  auto operator=(const thread_group &) -> thread_group & = delete;
  thread_group(thread_group &&) = delete;
  auto operator=(thread_group &&) -> thread_group & = delete;

  ~thread_group() { join(); }

  template <typename F> void spawn(F &&callback) {
    threads_.emplace_back(std::forward<F>(callback));
  }

  void join() {
    for (std::thread &thread : threads_) {
      if (thread.joinable()) {
        thread.join();
      }
    }
    threads_.clear();
  }

private:
  std::vector<std::thread> threads_;
};

struct shared_work {
  mpmc::queue *jobs;
  std::vector<std::atomic<unsigned char>> *seen;
  std::atomic<std::uint64_t> *consumed;
  std::atomic<bool> *abort;
};

void consume_jobs(shared_work &work) {
  for (;;) {
    std::uint64_t job = 0;
    if (!work.jobs->pop(job)) {
      if (work.abort->load(std::memory_order_relaxed)) {
        return;
      }
      std::this_thread::yield();
      continue;
    }
    if (job == kShutdown) {
      return;
    }
    if (job >= kTotalJobs) {
      note_error("consumer received an out-of-range job id");
      continue;
    }
    const unsigned char prior =
        (*work.seen)[static_cast<std::size_t>(job)].fetch_add(
            1, std::memory_order_relaxed);
    if (prior != 0) {
      note_error("consumer received a duplicate job id");
    }
    work.consumed->fetch_add(1, std::memory_order_relaxed);
  }
}

void produce_jobs(shared_work &work, std::uint64_t producer) {
  const std::uint64_t base = producer * kJobsPerProducer;
  for (std::uint64_t offset = 0; offset < kJobsPerProducer; ++offset) {
    const std::uint64_t job = base + offset;
    for (;;) {
      if (work.jobs->push(job)) {
        break;
      }
      if (work.abort->load(std::memory_order_relaxed)) {
        return;
      }
      // The bounded queue is full; a producer applies backpressure.
      std::this_thread::yield();
    }
  }
}

void push_sentinels(mpmc::queue &jobs) {
  for (std::uint64_t sentinel = 0; sentinel < kConsumerCount; ++sentinel) {
    while (!jobs.push(kShutdown)) {
      std::this_thread::yield();
    }
  }
}

auto verify_jobs(const std::vector<std::atomic<unsigned char>> &seen,
                 const std::atomic<std::uint64_t> &consumed) -> int {
  std::uint64_t missing = 0;
  std::uint64_t duplicated = 0;
  for (std::uint64_t job = 0; job < kTotalJobs; ++job) {
    const unsigned char count =
        seen[static_cast<std::size_t>(job)].load(std::memory_order_relaxed);
    if (count == 0) {
      ++missing;
    } else if (count > 1) {
      ++duplicated;
    }
  }

  int failures = 0;
  if (missing != 0) {
    example::print(stderr,
                   example::format("02_worker_pool: {} job(s) were never "
                                   "delivered\n",
                                   missing));
    ++failures;
  }
  if (duplicated != 0) {
    example::print(stderr,
                   example::format("02_worker_pool: {} job(s) were delivered "
                                   "twice\n",
                                   duplicated));
    ++failures;
  }
  if (consumed.load(std::memory_order_relaxed) != kTotalJobs) {
    example::print(
        stderr,
        example::format("02_worker_pool: consumers counted {} of {} jobs\n",
                        consumed.load(std::memory_order_relaxed), kTotalJobs));
    ++failures;
  }
  if (error_counter::errors.load(std::memory_order_relaxed) != 0) {
    ++failures;
  }
  return failures;
}

} // namespace

auto main() -> int {
  try {
    mpmc::queue jobs(kCapacity);

    // One observation per job ID.  A correct run leaves every entry at 1.
    std::vector<std::atomic<unsigned char>> seen(
        static_cast<std::size_t>(kTotalJobs));
    for (std::atomic<unsigned char> &entry : seen) {
      entry.store(0, std::memory_order_relaxed);
    }

    std::atomic<std::uint64_t> consumed{0};
    std::atomic<bool> abort{false};
    shared_work work{&jobs, &seen, &consumed, &abort};

    thread_group producers;
    thread_group consumers;

    try {
      for (std::uint64_t worker = 0; worker < kConsumerCount; ++worker) {
        consumers.spawn([&work]() { consume_jobs(work); });
      }

      for (std::uint64_t producer = 0; producer < kProducerCount; ++producer) {
        producers.spawn([&work, producer]() { produce_jobs(work, producer); });
      }
    } catch (...) {
      abort.store(true, std::memory_order_relaxed);
      throw;
    }

    // All jobs are queued before any sentinel, so FIFO order guarantees that
    // a consumer stops only after every earlier job has been delivered.
    producers.join();
    push_sentinels(jobs);
    consumers.join();

    const int failures = verify_jobs(seen, consumed);
    if (failures != 0) {
      example::print(
          stderr, example::format("02_worker_pool: {} failure(s)\n", failures));
      return 1;
    }
  } catch (const std::exception &e) {
    example::print(stderr, example::format("02_worker_pool: {}\n", e.what()));
    return 1;
  }

  std::puts("02_worker_pool: ok (2 producers, 3 consumers, 40000 jobs "
            "exactly once, clean shutdown)");
  return 0;
}
