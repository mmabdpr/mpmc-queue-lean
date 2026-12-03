/*
 * Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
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
#include <cstdlib>
#include <exception>
#include "mpmc/shm.hpp"
#include "mpmc/shm_fluent.hpp"

#include <algorithm>
#include <cinttypes>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include <unistd.h>

namespace shm = mpmc::shm;
namespace fluent = mpmc::shm::fluent;

namespace {

constexpr std::uint64_t kSlots = 64;

struct measurement {
  const char *mode;
  std::uint64_t size;
  std::uint64_t bytes;
  std::uint64_t nanos;
  std::uint64_t checksum;
};

std::string make_name(const char *tag) {
  static int counter = 0;
  char buffer[160];
  (void)std::snprintf(buffer, sizeof(buffer), "shm-fluent-bench-%ld-%d-%s",
                      static_cast<long>(getpid()), ++counter, tag);
  return std::string(buffer);
}

shm::config config_for(std::uint64_t slot_size) {
  return shm::config{kSlots, slot_size, shm::peers::same_uid};
}

bool fill(shm::channel &producer, std::uint64_t size) {
  std::vector<std::uint8_t> payload(static_cast<std::size_t>(size), 0x5a);
  for (std::uint64_t i = 0; i < kSlots; ++i) {
    if (producer.try_send(payload.data(), payload.size()) != shm::status::ok) {
      return false;
    }
  }
  return true;
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): benchmark helper parameters are role-specific; call sites pass named values
measurement raw_scan(shm::channel &consumer, std::uint64_t size,
                     std::uint64_t reps) {
  const std::uint64_t start = mpmc_bench::now_nanos();
  std::uint64_t bytes = 0;
  std::uint64_t checksum = 0;
  for (std::uint64_t rep = 0; rep < reps; ++rep) {
    for (std::uint64_t n = 0; n < kSlots; ++n) {
      shm::message message;
      if (consumer.try_recv(message) != shm::status::ok) {
        return {"raw-bytes", size, bytes, 0, checksum};
      }
      const std::uint8_t *data = message.data();
      const std::uint64_t length = message.size();
      for (std::uint64_t i = 0; i < length; ++i) {
        checksum += data[i];
      }
      bytes += length;
      if (message.release() != shm::status::ok) {
        return {"raw-bytes", size, bytes, 0, checksum};
      }
    }
  }
  const std::uint64_t end = mpmc_bench::now_nanos();
  return {"raw-bytes", size, bytes, end - start, checksum};
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): benchmark helper parameters are role-specific; call sites pass named values
measurement fluent_scan(fluent::channel &consumer, std::uint64_t size,
                        std::uint64_t reps) {
  const std::uint64_t start = mpmc_bench::now_nanos();
  std::uint64_t bytes = 0;
  std::uint64_t checksum = 0;
  for (std::uint64_t rep = 0; rep < reps; ++rep) {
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
      return {"fluent-bytes", size, bytes, 0, checksum};
    }
  }
  const std::uint64_t end = mpmc_bench::now_nanos();
  return {"fluent-bytes", size, bytes, end - start, checksum};
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): benchmark helper parameters are role-specific; call sites pass named values
measurement fluent_visit(fluent::channel &consumer, std::uint64_t size,
                         std::uint64_t reps) {
  const std::uint64_t start = mpmc_bench::now_nanos();
  std::uint64_t bytes = 0;
  std::uint64_t checksum = 0;
  for (std::uint64_t rep = 0; rep < reps; ++rep) {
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
      return {"fluent-visit", size, bytes, 0, checksum};
    }
  }
  const std::uint64_t end = mpmc_bench::now_nanos();
  return {"fluent-visit", size, bytes, end - start, checksum};
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): benchmark helper parameters are role-specific; call sites pass named values
measurement raw_hash(shm::channel &consumer, std::uint64_t size,
                     std::uint64_t reps) {
  const std::uint64_t start = mpmc_bench::now_nanos();
  std::uint64_t bytes = 0;
  std::uint64_t checksum = 0;
  for (std::uint64_t rep = 0; rep < reps; ++rep) {
    for (std::uint64_t n = 0; n < kSlots; ++n) {
      shm::message message;
      if (consumer.try_recv(message) != shm::status::ok) {
        return {"raw-hash", size, bytes, 0, checksum};
      }
      // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <stdint.h> to UINT64_C
      std::uint64_t hash = UINT64_C(0xcbf29ce484222325);
      const std::uint8_t *data = message.data();
      const std::uint64_t length = message.size();
      for (std::uint64_t i = 0; i < length; ++i) {
        hash ^= data[i];
        hash *= UINT64_C(0x100000001b3);
      }
      checksum += hash;
      bytes += length;
      if (message.release() != shm::status::ok) {
        return {"raw-hash", size, bytes, 0, checksum};
      }
    }
  }
  const std::uint64_t end = mpmc_bench::now_nanos();
  return {"raw-hash", size, bytes, end - start, checksum};
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): benchmark helper parameters are role-specific; call sites pass named values
measurement fluent_hash(fluent::channel &consumer, std::uint64_t size,
                        std::uint64_t reps) {
  const std::uint64_t start = mpmc_bench::now_nanos();
  std::uint64_t bytes = 0;
  std::uint64_t checksum = 0;
  for (std::uint64_t rep = 0; rep < reps; ++rep) {
    const fluent::drain_result result =
        consumer.consume().take(kSlots).try_for_each_borrowed(
            [&](fluent::borrow_ref &borrow) {
              checksum += borrow.hash();
              bytes += borrow.size();
              return fluent::flow::next;
            });
    if (result.status != fluent::drain_status::completed) {
      return {"fluent-hash", size, bytes, 0, checksum};
    }
  }
  const std::uint64_t end = mpmc_bench::now_nanos();
  return {"fluent-hash", size, bytes, end - start, checksum};
}

void print(const measurement &row) {
  const double seconds = static_cast<double>(row.nanos) * 1e-9;
  const double gib =
      seconds > 0.0 ? static_cast<double>(row.bytes) / seconds / (1U << 30U)
                    : 0.0;
  std::printf("%s,%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%.3f,%" PRIu64 "\n",
              row.mode, row.size, row.bytes, row.nanos, gib, row.checksum);
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): benchmark helper parameters are role-specific; call sites pass named values
bool run_size(std::uint64_t size, std::uint64_t reps) {
  const std::string name = make_name("scan");
  (void)fluent::channel::remove(name);
  try {
    shm::channel producer = shm::channel::connect(name, config_for(size));
    shm::channel raw = shm::channel::connect(name, config_for(size));
    fluent::channel fluent_consumer =
        fluent::channel::connect(name, config_for(size));

    if (!fill(producer, size)) {
      return false;
    }
    print(raw_scan(raw, size, 1));
    if (!fill(producer, size)) {
      return false;
    }
    print(fluent_scan(fluent_consumer, size, 1));
    if (!fill(producer, size)) {
      return false;
    }
    print(fluent_visit(fluent_consumer, size, 1));
    if (!fill(producer, size)) {
      return false;
    }
    print(raw_hash(raw, size, 1));
    if (!fill(producer, size)) {
      return false;
    }
    print(fluent_hash(fluent_consumer, size, 1));

    for (std::uint64_t rep = 1; rep < reps; ++rep) {
      if (!fill(producer, size)) {
        return false;
      }
      print(raw_scan(raw, size, 1));
      if (!fill(producer, size)) {
        return false;
      }
      print(fluent_scan(fluent_consumer, size, 1));
      if (!fill(producer, size)) {
        return false;
      }
      print(fluent_visit(fluent_consumer, size, 1));
      if (!fill(producer, size)) {
        return false;
      }
      print(raw_hash(raw, size, 1));
      if (!fill(producer, size)) {
        return false;
      }
      print(fluent_hash(fluent_consumer, size, 1));
    }
  } catch (const std::exception &error) {
    (void)std::fprintf(stderr, "size %" PRIu64 ": %s\n", size, error.what());
    (void)fluent::channel::remove(name);
    return false;
  }
  (void)fluent::channel::remove(name);
  return true;
}

} // namespace

int main(int argc, char **argv) try {
  std::uint64_t reps = 8;
  if (argc > 1) {
    reps = std::max<std::uint64_t>(1, std::strtoull(argv[1], nullptr, 10));
  }
  std::puts("mode,size,bytes,nanos,gib_s,checksum");
  for (const std::uint64_t size :
       {UINT64_C(64), UINT64_C(4096), UINT64_C(65536), UINT64_C(1048576)}) {
    if (!run_size(size, reps)) {
      return 1;
    }
  }
  return 0;
} catch (const std::exception &e) {
  (void)std::fprintf(stderr, "fluent_bench: uncaught exception: %s\n",
                     e.what());
  return 1;
} catch (...) {
  (void)std::fprintf(stderr, "fluent_bench: uncaught unknown exception\n");
  return 1;
}
