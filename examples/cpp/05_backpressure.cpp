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
 * 05_backpressure: a bounded channel under a full producer.
 *
 * Scenario: a producer publishes 64-byte events into a 32-slot
 * mpmc::shm::channel and needs a load-shedding policy when the consumer falls
 * behind.  try_send is non-blocking: while the channel is full it returns
 * no_buffer immediately, and send_with refuses before invoking the callback.
 * The example fills the channel, checks both rejection paths, drains the
 * events in FIFO order, retires the channel, and verifies that the name is
 * gone after the last close.
 *
 * Build and run:
 *   bazel test //examples/cpp:05_backpressure --test_output=errors
 */
#include "mpmc/shm.hpp"

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <stdexcept>
#include <string>
#include <unistd.h>

namespace {

constexpr std::uint64_t kSlots = 32;
constexpr std::uint64_t kSlotSize = 64;
constexpr std::uint32_t kTag = 0x00C0FFEEU;
constexpr std::size_t kPayloadBytes = 40;
constexpr std::uint8_t kByteMask = 0xFFU;

struct event {
  std::uint32_t sequence;
  std::uint32_t tag;
  std::array<std::uint8_t, kPayloadBytes> payload{};
};

static_assert(sizeof(event) <= kSlotSize, "event must fit one slot");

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
        require_write(std::fprintf(stderr,                                     \
                                   "05_backpressure: FAIL %s:%d: %s\n",        \
                                   __FILE__, __LINE__, #cond));                \
      }                                                                        \
      ++test_counters::failures;                                               \
    }                                                                          \
  }()

auto payload_byte(std::uint32_t sequence, std::size_t offset) -> std::uint8_t {
  const std::size_t mixed = static_cast<std::size_t>(sequence) * 13U + offset;
  return static_cast<std::uint8_t>(mixed & kByteMask);
}

auto make_event(std::uint32_t sequence) -> event {
  event value{};
  value.sequence = sequence;
  value.tag = kTag;
  for (std::size_t i = 0; i < sizeof(value.payload); ++i) {
    value.payload.at(i) = payload_byte(sequence, i);
  }
  return value;
}

auto matches(const event &value, std::uint32_t sequence) -> bool {
  if (value.sequence != sequence || value.tag != kTag) {
    (void)std::fprintf(
        stderr, "05_backpressure: event %u has header sequence=%u tag=0x%08x\n",
        static_cast<unsigned>(sequence), static_cast<unsigned>(value.sequence),
        static_cast<unsigned>(value.tag));
    return false;
  }
  for (std::size_t i = 0; i < sizeof(value.payload); ++i) {
    if (value.payload.at(i) != payload_byte(sequence, i)) {
      (void)std::fprintf(
          stderr, "05_backpressure: event %u payload mismatch at byte %llu\n",
          static_cast<unsigned>(sequence), static_cast<unsigned long long>(i));
      return false;
    }
  }
  return true;
}

auto make_name() -> std::string {
  std::array<char, MPMC_SHM_NAME_MAX> buffer{};
  const auto stamp =
      std::chrono::steady_clock::now().time_since_epoch().count();
  const int written = std::snprintf(
      buffer.data(), buffer.size(), "ex05-backpressure-%ld-%llx",
      static_cast<long>(getpid()), static_cast<unsigned long long>(stamp));
  if (written <= 0 || static_cast<std::size_t>(written) >= buffer.size()) {
    throw std::runtime_error("generated channel name is too long");
  }
  return {buffer.data(), static_cast<std::size_t>(written)};
}

struct name_guard {
  std::string name;

  name_guard() = default;
  name_guard(const name_guard &) = delete;
  auto operator=(const name_guard &) -> name_guard & = delete;
  name_guard(name_guard &&) = delete;
  auto operator=(name_guard &&) -> name_guard & = delete;

  ~name_guard() { (void)mpmc::shm::channel::remove(name); }
};

auto fill(mpmc::shm::channel &channel) -> bool {
  // Fill every slot.
  for (std::uint32_t sequence = 0; sequence < kSlots; ++sequence) {
    const event value = make_event(sequence);
    const mpmc::shm::status status = channel.try_send(&value, sizeof(value));
    if (status != mpmc::shm::status::ok) {
      (void)std::fprintf(stderr, "05_backpressure: fill send %u failed: %s\n",
                         static_cast<unsigned>(sequence),
                         mpmc::shm::strerror(status));
      return false;
    }
  }
  return true;
}

void check_rejection(mpmc::shm::channel &channel, const event &overflow) {
  // Full: try_send rejects immediately instead of blocking.
  const mpmc::shm::status overflow_status =
      channel.try_send(&overflow, sizeof(overflow));
  CHECK(overflow_status == mpmc::shm::status::no_buffer);
  if (overflow_status != mpmc::shm::status::no_buffer) {
    (void)std::fprintf(stderr,
                       "05_backpressure: full try_send returned %s, expected "
                       "no_buffer\n",
                       mpmc::shm::strerror(overflow_status));
  }

  // send_with must reject before running the callback; no reservation is
  // taken and no partial frame is published.
  bool callback_ran = false;
  const mpmc::shm::status reserve_status = channel.send_with(
      [&callback_ran](std::uint8_t *, std::uint64_t) -> std::uint64_t {
        callback_ran = true;
        return 0;
      });
  CHECK(reserve_status == mpmc::shm::status::no_buffer);
  CHECK(!callback_ran);
}

void drain_one(mpmc::shm::channel &channel, std::uint32_t sequence) {
  mpmc::shm::message message;
  const mpmc::shm::status status = channel.try_recv(message);
  CHECK(status == mpmc::shm::status::ok);
  CHECK(message.size() == sizeof(event));
  event value{};
  if (status == mpmc::shm::status::ok && message.size() == sizeof(event)) {
    std::memcpy(&value, message.data(), sizeof(value));
    CHECK(matches(value, sequence));
  }
}

void drain(mpmc::shm::channel &channel) {
  // Drain in publication order.  Each message releases its slot when the
  // loop iteration ends.
  for (std::uint32_t sequence = 0; sequence < kSlots; ++sequence) {
    drain_one(channel, sequence);
  }
}

void check_empty(mpmc::shm::channel &channel) {
  mpmc::shm::message none;
  const mpmc::shm::status empty_status = channel.try_recv(none);
  CHECK(empty_status == mpmc::shm::status::empty);
}

void retire(mpmc::shm::channel &channel, const std::string &name,
            const event &overflow) {
  // Retire the name while the handle is still open.  A send after removal is
  // rejected non-blockingly, and the last close finishes the unlink.
  const mpmc::shm::status removed = mpmc::shm::channel::remove(name);
  CHECK(removed == mpmc::shm::status::ok);
  const mpmc::shm::status late_status =
      channel.try_send(&overflow, sizeof(overflow));
  CHECK(late_status == mpmc::shm::status::removed);
}

auto run_channel(mpmc::shm::channel &channel, const std::string &name) -> bool {
  if (!fill(channel)) {
    return false;
  }
  const event overflow = make_event(kSlots);
  check_rejection(channel, overflow);
  drain(channel);
  check_empty(channel);
  retire(channel, name, overflow);
  return true;
}

} // namespace

auto main() -> int try {
  std::string name;
  try {
    name = make_name();
  } catch (const std::exception &e) {
    (void)std::fprintf(stderr, "05_backpressure: %s\n", e.what());
    return 1;
  }

  name_guard guard{name};
  const mpmc::shm::config config{kSlots, kSlotSize, mpmc::shm::peers::same_uid};

  try {
    {
      mpmc::shm::channel channel = mpmc::shm::channel::connect(name, config);
      if (!run_channel(channel, name)) {
        return 1;
      }
    } // Last close runs the bounded cleanup.

    const mpmc::shm::status leftover = mpmc::shm::channel::remove(name);
    CHECK(leftover == mpmc::shm::status::not_found);
  } catch (const std::exception &e) {
    (void)std::fprintf(stderr, "05_backpressure: %s\n", e.what());
    return 1;
  }

  if (test_counters::failures != 0) {
    (void)std::fprintf(stderr, "05_backpressure: %d failure(s)\n",
                       test_counters::failures);
    return 1;
  }

  std::puts("05_backpressure: ok (full rejection, ordered drain, retired "
            "channel removed)");
  return 0;
} catch (const std::exception &e) {
  (void)std::fprintf(stderr, "05_backpressure: uncaught exception: %s\n",
                     e.what());
  return 1;
} catch (...) {
  (void)std::fprintf(stderr, "05_backpressure: uncaught unknown exception\n");
  return 1;
}
