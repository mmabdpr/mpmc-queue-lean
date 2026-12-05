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
 * C++20 fluent consumer microbenchmark.
 *
 * The transport is identical for both columns: a real named channel, one
 * producer and one consumer in the same process, pre-filled and then drained.
 * The raw column reads a received message through its pubic span/pointers; the
 * fluent column reads through borrow_ref.  Filling is outside the timed
 * section.  This is evidence, not a CI performance gate.
 */
#include "bench_common.h"
#include "mpmc/shm.hpp"
#include "mpmc/shm_fluent.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <format>
#include <span>
#include <string>
#include <vector>

#include <unistd.h>

namespace shm = mpmc::shm;
namespace fluent = mpmc::shm::fluent;

namespace {

constexpr std::uint64_t kSlots = 64;
constexpr std::size_t kNameBytes = 160;
constexpr std::uint8_t kPayloadByte = 0x5a;
constexpr std::uint64_t kDefaultReps = 8;
constexpr int kDecimalBase = 10;

struct measurement {
  const char *mode;
  std::uint64_t size;
  std::uint64_t bytes;
  std::uint64_t nanos;
  std::uint64_t checksum;
};

struct scan_parameters {
  std::uint64_t size;
  std::uint64_t reps;
};

auto make_name(const char *tag) -> std::string {
  static int counter = 0;
  std::array<char, kNameBytes> buffer{};
  mpmc_bench::copy_text(std::format("shm-fluent-bench-{}-{}-{}",
                                    static_cast<std::int64_t>(getpid()),
                                    ++counter, tag),
                        buffer.data(), buffer.size());
  return {buffer.data()};
}

auto config_for(std::uint64_t slot_size) -> shm::config {
  return shm::config{kSlots, slot_size, shm::peers::same_uid};
}

auto fill(shm::channel &producer, std::uint64_t size) -> bool {
  std::vector<std::uint8_t> payload(static_cast<std::size_t>(size),
                                    kPayloadByte);
  for (std::uint64_t i = 0; i < kSlots; ++i) {
    if (producer.try_send(payload.data(), payload.size()) != shm::status::ok) {
      return false;
    }
  }
  return true;
}

auto raw_scan(shm::channel &consumer,
              const scan_parameters &params) -> measurement {
  const std::uint64_t start = mpmc_bench::now_nanos();
  std::uint64_t bytes = 0;
  std::uint64_t checksum = 0;
  for (std::uint64_t rep = 0; rep < params.reps; ++rep) {
    for (std::uint64_t index = 0; index < kSlots; ++index) {
      shm::message message;
      if (consumer.try_recv(message) != shm::status::ok) {
        return {"raw-bytes", params.size, bytes, 0, checksum};
      }
      const std::span<const std::uint8_t> data(message.data(), message.size());
      for (const std::uint8_t byte : data) {
        checksum += byte;
      }
      bytes += data.size();
      if (message.release() != shm::status::ok) {
        return {"raw-bytes", params.size, bytes, 0, checksum};
      }
    }
  }
  const std::uint64_t end = mpmc_bench::now_nanos();
  return {"raw-bytes", params.size, bytes, end - start, checksum};
}

auto fluent_scan(fluent::channel &consumer,
                 const scan_parameters &params) -> measurement {
  const std::uint64_t start = mpmc_bench::now_nanos();
  std::uint64_t bytes = 0;
  std::uint64_t checksum = 0;
  for (std::uint64_t rep = 0; rep < params.reps; ++rep) {
    const fluent::drain_result result =
        consumer.consume().take(kSlots).try_for_each_borrowed(
            [&](fluent::borrow_ref &borrow) {
              const std::size_t length = borrow.size();
              for (std::size_t i = 0; i < length; ++i) {
                checksum += std::to_integer<std::uint64_t>(borrow[i]);
              }
              bytes += length;
              return fluent::flow::next;
            });
    if (result.status != fluent::drain_status::completed) {
      return {"fluent-bytes", params.size, bytes, 0, checksum};
    }
  }
  const std::uint64_t end = mpmc_bench::now_nanos();
  return {"fluent-bytes", params.size, bytes, end - start, checksum};
}

auto fluent_visit(fluent::channel &consumer,
                  const scan_parameters &params) -> measurement {
  const std::uint64_t start = mpmc_bench::now_nanos();
  std::uint64_t bytes = 0;
  std::uint64_t checksum = 0;
  for (std::uint64_t rep = 0; rep < params.reps; ++rep) {
    const fluent::drain_result result =
        consumer.consume().take(kSlots).try_for_each_borrowed(
            [&](fluent::borrow_ref &borrow) {
              borrow.for_each_byte([&](std::byte value) {
                checksum += std::to_integer<std::uint64_t>(value);
              });
              bytes += borrow.size();
              return fluent::flow::next;
            });
    if (result.status != fluent::drain_status::completed) {
      return {"fluent-visit", params.size, bytes, 0, checksum};
    }
  }
  const std::uint64_t end = mpmc_bench::now_nanos();
  return {"fluent-visit", params.size, bytes, end - start, checksum};
}

auto raw_hash(shm::channel &consumer,
              const scan_parameters &params) -> measurement {
  const std::uint64_t start = mpmc_bench::now_nanos();
  std::uint64_t bytes = 0;
  std::uint64_t checksum = 0;
  for (std::uint64_t rep = 0; rep < params.reps; ++rep) {
    for (std::uint64_t index = 0; index < kSlots; ++index) {
      shm::message message;
      if (consumer.try_recv(message) != shm::status::ok) {
        return {"raw-hash", params.size, bytes, 0, checksum};
      }
      // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <stdint.h> to UINT64_C
      std::uint64_t hash = UINT64_C(0xcbf29ce484222325);
      const std::span<const std::uint8_t> data(message.data(), message.size());
      for (const std::uint8_t byte : data) {
        hash ^= byte;
        hash *= UINT64_C(0x100000001b3);
      }
      checksum += hash;
      bytes += data.size();
      if (message.release() != shm::status::ok) {
        return {"raw-hash", params.size, bytes, 0, checksum};
      }
    }
  }
  const std::uint64_t end = mpmc_bench::now_nanos();
  return {"raw-hash", params.size, bytes, end - start, checksum};
}

auto fluent_hash(fluent::channel &consumer,
                 const scan_parameters &params) -> measurement {
  const std::uint64_t start = mpmc_bench::now_nanos();
  std::uint64_t bytes = 0;
  std::uint64_t checksum = 0;
  for (std::uint64_t rep = 0; rep < params.reps; ++rep) {
    const fluent::drain_result result =
        consumer.consume().take(kSlots).try_for_each_borrowed(
            [&](fluent::borrow_ref &borrow) {
              checksum += borrow.hash();
              bytes += borrow.size();
              return fluent::flow::next;
            });
    if (result.status != fluent::drain_status::completed) {
      return {"fluent-hash", params.size, bytes, 0, checksum};
    }
  }
  const std::uint64_t end = mpmc_bench::now_nanos();
  return {"fluent-hash", params.size, bytes, end - start, checksum};
}

void print(const measurement &row) {
  const double seconds = static_cast<double>(row.nanos) * 1e-9;
  const double gib =
      seconds > 0.0 ? static_cast<double>(row.bytes) / seconds / (1U << 30U)
                    : 0.0;
  mpmc_bench::print(stdout, "{},{},{},{},{:.3f},{}\n", row.mode, row.size,
                    row.bytes, row.nanos, gib, row.checksum);
}

auto run_size(const scan_parameters &params) -> bool {
  const std::string name = make_name("scan");
  (void)fluent::channel::remove(name);
  try {
    shm::channel producer =
        shm::channel::connect(name, config_for(params.size));
    shm::channel raw = shm::channel::connect(name, config_for(params.size));
    fluent::channel fluent_consumer =
        fluent::channel::connect(name, config_for(params.size));

    if (!fill(producer, params.size)) {
      return false;
    }
    print(raw_scan(raw, {params.size, 1}));
    if (!fill(producer, params.size)) {
      return false;
    }
    print(fluent_scan(fluent_consumer, {params.size, 1}));
    if (!fill(producer, params.size)) {
      return false;
    }
    print(fluent_visit(fluent_consumer, {params.size, 1}));
    if (!fill(producer, params.size)) {
      return false;
    }
    print(raw_hash(raw, {params.size, 1}));
    if (!fill(producer, params.size)) {
      return false;
    }
    print(fluent_hash(fluent_consumer, {params.size, 1}));

    for (std::uint64_t rep = 1; rep < params.reps; ++rep) {
      if (!fill(producer, params.size)) {
        return false;
      }
      print(raw_scan(raw, {params.size, 1}));
      if (!fill(producer, params.size)) {
        return false;
      }
      print(fluent_scan(fluent_consumer, {params.size, 1}));
      if (!fill(producer, params.size)) {
        return false;
      }
      print(fluent_visit(fluent_consumer, {params.size, 1}));
      if (!fill(producer, params.size)) {
        return false;
      }
      print(raw_hash(raw, {params.size, 1}));
      if (!fill(producer, params.size)) {
        return false;
      }
      print(fluent_hash(fluent_consumer, {params.size, 1}));
    }
  } catch (const std::exception &error) {
    mpmc_bench::print(stderr, "size {}: {}\n", params.size, error.what());
    (void)fluent::channel::remove(name);
    return false;
  }
  (void)fluent::channel::remove(name);
  return true;
}

} // namespace

auto main(int argc, char **argv) -> int try {
  const std::span<char *> arguments(argv, static_cast<std::size_t>(argc));
  std::uint64_t reps = kDefaultReps;
  if (arguments.size() > 1) {
    reps = std::max<std::uint64_t>(
        1, std::strtoull(arguments[1], nullptr, kDecimalBase));
  }
  std::puts("mode,size,bytes,nanos,gib_s,checksum");
  for (const std::uint64_t size :
       {UINT64_C(64), UINT64_C(4096), UINT64_C(65536), UINT64_C(1048576)}) {
    if (!run_size({size, reps})) {
      return 1;
    }
  }
  return 0;
} catch (const std::exception &e) {
  mpmc_bench::print(stderr, "fluent_bench: uncaught exception: {}\n", e.what());
  return 1;
} catch (...) {
  mpmc_bench::print(stderr, "fluent_bench: uncaught unknown exception\n");
  return 1;
}
