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
 * C++20 fluent consumer tests: connect/config/trust, filters, take, attempt
 * budgets, stop flag/predicate/action flow, empty and binary payloads,
 * bounds-checked reads and built-ins, pinning, retention, release idempotence,
 * recipe/pinned lifetime beyond the channel object, removed/forked failure,
 * callback exception cleanup, and cross-thread pinned destruction.
 *
 * AAA exception: expect_error plus send_text/send_bytes are self-contained
 * assertion helpers used while arranging; a fixture invariant (for example a
 * default channel or a fresh pinned handle) may also assert before the
 * scenario act.  Visitor callbacks assert on the live borrow they receive,
 * and the timeout/deadline tables capture every probe outcome before the
 * final assertion block.
 */
#include "mpmc/shm.h"
#include "mpmc/shm.hpp"
#include "mpmc/shm_fluent.hpp"

#include <array>
#include <chrono>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <format>
#include <limits>
#include <optional>
#include <ratio>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
// NOLINTNEXTLINE(misc-include-cleaner): macOS SDK model: <sys/types.h> provides pid_t/ssize_t/off_t it cannot map
#include <sys/types.h>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#include <sys/wait.h>
#include <unistd.h>

namespace shm = mpmc::shm;
namespace fluent = mpmc::shm::fluent;

/* ------------------------------------------------------------------------- */
/* Compile-time contract                                                     */
/* ------------------------------------------------------------------------- */

template <typename T, typename = void> struct has_data : std::false_type {};
template <typename T>
struct has_data<T, std::void_t<decltype(std::declval<T &>().data())>>
    : std::true_type {};

template <typename T, typename = void> struct has_span : std::false_type {};
template <typename T>
struct has_span<T, std::void_t<decltype(std::declval<T &>().span())>>
    : std::true_type {};

template <typename T, typename = void> struct has_begin : std::false_type {};
template <typename T>
struct has_begin<T, std::void_t<decltype(std::declval<T &>().begin())>>
    : std::true_type {};

template <typename T, typename = void> struct has_end : std::false_type {};
template <typename T>
struct has_end<T, std::void_t<decltype(std::declval<T &>().end())>>
    : std::true_type {};

template <typename T, typename = void>
struct has_unsafe_span : std::false_type {};
template <typename T>
struct has_unsafe_span<T,
                       std::void_t<decltype(std::declval<T &>().unsafe_span())>>
    : std::true_type {};

template <typename T, typename = void> struct has_pin : std::false_type {};
template <typename T>
struct has_pin<T, std::void_t<decltype(std::declval<T &&>().pin())>>
    : std::true_type {};

static_assert(!has_data<fluent::borrow_ref>::value,
              "borrow_ref must not expose data()");
static_assert(!has_span<fluent::borrow_ref>::value,
              "borrow_ref must not expose span()");
static_assert(!has_begin<fluent::borrow_ref>::value,
              "borrow_ref must not expose begin()");
static_assert(!has_end<fluent::borrow_ref>::value,
              "borrow_ref must not expose end()");
static_assert(!has_unsafe_span<fluent::borrow_ref>::value,
              "borrow_ref must not expose unsafe_span()");
static_assert(!has_data<fluent::pinned_borrow>::value,
              "pinned_borrow must not expose data()");
static_assert(!has_begin<fluent::pinned_borrow>::value,
              "pinned_borrow must not expose begin()");

static_assert(!has_data<fluent::disposition_borrow>::value,
              "disposition_borrow must not expose data()");
static_assert(!has_span<fluent::disposition_borrow>::value,
              "disposition_borrow must not expose span()");
static_assert(!has_begin<fluent::disposition_borrow>::value,
              "disposition_borrow must not expose begin()");
static_assert(!has_end<fluent::disposition_borrow>::value,
              "disposition_borrow must not expose end()");
static_assert(!has_unsafe_span<fluent::disposition_borrow>::value,
              "disposition_borrow must not expose unsafe_span()");
static_assert(!has_pin<fluent::disposition_borrow>::value,
              "disposition_borrow must not expose pin()");

static_assert(!std::is_copy_constructible_v<fluent::disposition_borrow>);
static_assert(!std::is_copy_assignable_v<fluent::disposition_borrow>);
static_assert(!std::is_move_constructible_v<fluent::disposition_borrow>);
static_assert(!std::is_move_assignable_v<fluent::disposition_borrow>);
static_assert(!std::is_default_constructible_v<fluent::disposition_borrow>);
static_assert(!std::is_destructible_v<fluent::disposition_borrow>);
static_assert(
    !std::is_convertible_v<fluent::disposition_borrow &, fluent::borrow_ref &>);
static_assert(!std::is_convertible_v<fluent::disposition_borrow &,
                                     fluent::pinned_borrow>);
static_assert(!std::is_constructible_v<fluent::pinned_borrow,
                                       fluent::disposition_borrow &>);
static_assert(
    std::is_same_v<
        decltype(std::declval<const fluent::disposition_borrow &>().at(0)),
        std::byte>);
static_assert(std::is_same_v<
              decltype(std::declval<const fluent::disposition_borrow &>()[0]),
              std::byte>);
static_assert(
    noexcept(std::declval<const fluent::disposition_borrow &>().size()));

static_assert(!std::is_copy_constructible_v<fluent::borrow_ref>);
static_assert(!std::is_copy_assignable_v<fluent::borrow_ref>);
static_assert(!std::is_move_constructible_v<fluent::borrow_ref>);
static_assert(!std::is_move_assignable_v<fluent::borrow_ref>);
static_assert(!std::is_default_constructible_v<fluent::borrow_ref>);

static_assert(std::is_nothrow_move_constructible_v<fluent::pinned_borrow>);
static_assert(std::is_nothrow_move_assignable_v<fluent::pinned_borrow>);
static_assert(!std::is_copy_constructible_v<fluent::pinned_borrow>);
static_assert(!std::is_copy_assignable_v<fluent::pinned_borrow>);
static_assert(std::is_nothrow_destructible_v<fluent::pinned_borrow>);
static_assert(noexcept(std::declval<fluent::pinned_borrow &>().release()));

static_assert(std::is_nothrow_move_constructible_v<fluent::channel>);
static_assert(std::is_nothrow_move_assignable_v<fluent::channel>);
static_assert(!std::is_copy_constructible_v<fluent::channel>);
static_assert(!std::is_copy_assignable_v<fluent::channel>);
static_assert(std::is_nothrow_destructible_v<fluent::channel>);

static_assert(
    std::is_same_v<decltype(std::declval<const fluent::borrow_ref &>().at(0)),
                   std::byte>);
static_assert(
    std::is_same_v<decltype(std::declval<const fluent::borrow_ref &>()[0]),
                   std::byte>);
static_assert(
    std::is_same_v<decltype(std::declval<fluent::borrow_ref &&>().pin()),
                   std::optional<fluent::pinned_borrow>>);
static_assert(noexcept(std::declval<const fluent::borrow_ref &>().size()));
static_assert(!std::is_destructible_v<fluent::borrow_ref>);
static_assert(noexcept(std::declval<fluent::borrow_ref &&>().pin()));

/* ------------------------------------------------------------------------- */
/* Test helpers                                                              */
/* ------------------------------------------------------------------------- */

namespace {

struct test_counters {
  static inline int failures = 0;
  static inline int name_counter = 0;
};

constexpr std::size_t kNameBufferBytes = 160;
constexpr std::uint64_t kDefaultSlots = 4;
constexpr std::uint64_t kDefaultSlotBytes = 64;
constexpr std::uint64_t kLargeSlots = 8;
constexpr std::uint64_t kTwoSlots = 2;
constexpr std::uint64_t kInvalidSlots = 3;
constexpr std::uint64_t kSmallSlotBytes = 32;
constexpr std::uint64_t kTinySlotBytes = 16;
constexpr unsigned kBitsPerByte = 8;
constexpr std::size_t kShortNameBytes = 5;
constexpr std::size_t kTakeMessages = 10;
constexpr int kBudgetMessages = 5;
constexpr int kInvalidDisposition = 99;
constexpr int kChildConnectFailed = 80;
constexpr int kChildFailed = 81;
constexpr std::chrono::milliseconds kRetryDelay{20};

/* A failed diagnostic write would hide the failure itself; stop instead. */
void require_write(int result) {
  if (result < 0) {
    std::abort();
  }
}

template <typename... Args>
// NOLINTNEXTLINE(misc-include-cleaner): LLVM 18 include model does not map std::format_string to <format>
void write_text(std::format_string<Args...> format, Args &&...args) noexcept {
  try {
    const std::string message =
        std::format(format, std::forward<Args>(args)...);
    require_write(std::fputs(message.c_str(), stderr));
  } catch (...) {
    (void)std::fputs("test: formatting failed\n", stderr);
  }
}

/* Report and stop: a failed check invalidates every later prerequisite, and
 * `std::abort()` makes that path visibly non-continuing to static analysis. */
// NOLINTNEXTLINE(cppcoreguidelines-macro-usage): assertion macro preserves __FILE__, __LINE__, and expression text; C++17 has no source_location
#define CHECK(cond)                                                            \
  [&] {                                                                        \
    if (!(cond)) {                                                             \
      write_text("FAIL {}:{}: {}\n", __FILE__, __LINE__, #cond);               \
      ++test_counters::failures;                                               \
      std::abort();                                                            \
    }                                                                          \
  }()

// NOLINTNEXTLINE(cppcoreguidelines-macro-usage): assertion macro preserves __FILE__, __LINE__, and expression text; C++17 has no source_location
#define CHECK_STATUS(expr, expected)                                           \
  [&] {                                                                        \
    const shm::status status_ = (expr);                                        \
    if (status_ != (expected)) {                                               \
      write_text("FAIL {}:{}: {} = {} ({}), expected {} ({})\n", __FILE__,     \
                 __LINE__, #expr, static_cast<int>(status_),                   \
                 shm::strerror(status_), static_cast<int>(expected),           \
                 shm::strerror(expected));                                     \
      ++test_counters::failures;                                               \
      std::abort();                                                            \
    }                                                                          \
  }()

auto make_name(const char *tag) -> std::string {
  std::string name =
      std::format("shm-fluent-{}-{}-{}", static_cast<std::int64_t>(getpid()),
                  ++test_counters::name_counter, tag);
  if (name.size() >= kNameBufferBytes) {
    std::abort();
  }
  return name;
}

auto make_config(std::uint64_t slots, std::uint64_t slot_size) -> shm::config {
  return shm::config{slots, slot_size, shm::peers::same_uid};
}

void cleanup(const std::string &name) { (void)fluent::channel::remove(name); }

auto bytes_of(std::string_view text) -> std::vector<std::byte> {
  std::vector<std::byte> out;
  out.reserve(text.size());
  for (const char character : text) {
    out.push_back(
        static_cast<std::byte>(static_cast<unsigned char>(character)));
  }
  return out;
}

void send_text(shm::channel &producer, std::string_view text) {
  CHECK_STATUS(producer.try_send(text.data(), text.size()), shm::status::ok);
}

void send_bytes(shm::channel &producer, std::span<const std::byte> bytes) {
  CHECK_STATUS(producer.try_send(bytes.data(), bytes.size()), shm::status::ok);
}

template <typename Borrow> auto text_of(const Borrow &borrow) -> std::string {
  std::string text;
  text.reserve(borrow.size());
  for (std::size_t i = 0; i < borrow.size(); ++i) {
    text.push_back(
        static_cast<char>(std::to_integer<unsigned char>(borrow[i])));
  }
  return text;
}

auto fnv1a(std::span<const std::byte> bytes) -> std::uint64_t {
  // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <stdint.h> to UINT64_C
  std::uint64_t hash = UINT64_C(0xcbf29ce484222325);
  for (const std::byte value : bytes) {
    hash ^= std::to_integer<std::uint8_t>(value);
    hash *= UINT64_C(0x100000001b3);
  }
  return hash;
}

auto crc32_ref(std::span<const std::byte> bytes) -> std::uint32_t {
  // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <stdint.h> to UINT32_C
  std::uint32_t crc = UINT32_C(0xffffffff);
  for (const std::byte value : bytes) {
    crc ^= std::to_integer<std::uint8_t>(value);
    for (unsigned bit = 0; bit < kBitsPerByte; ++bit) {
      const std::uint32_t mask = UINT32_C(0) - (crc & UINT32_C(1));
      crc = (crc >> 1U) ^ (UINT32_C(0xedb88320) & mask);
    }
  }
  return ~crc;
}

template <typename F> void expect_error(shm::status expected, F &&callback) {
  try {
    std::forward<F>(callback)();
    write_text("FAIL: expected error {} ({}), none thrown\n",
               static_cast<int>(expected), shm::strerror(expected));
    ++test_counters::failures;
  } catch (const shm::error &e) {
    if (e.code() != expected) {
      write_text("FAIL: error code {} ({}), expected {} ({})\n",
                 static_cast<int>(e.code()), e.what(),
                 static_cast<int>(expected), shm::strerror(expected));
      ++test_counters::failures;
    }
  } catch (const std::exception &e) {
    write_text("FAIL: wrong exception type: {}\n", e.what());
    ++test_counters::failures;
  }
}

template <typename F> void run_test(const char *name, F &&callback) {
  try {
    std::forward<F>(callback)();
  } catch (const std::exception &e) {
    write_text("FAIL {}: unexpected exception: {}\n", name, e.what());
    ++test_counters::failures;
  }
}

/* Every normal terminal return preserves the ownership accounting. */
void check_counts(const fluent::drain_result &result) {
  CHECK(result.receives == result.releases + result.requeues +
                               result.transfers + result.cleanup_failures);
}

/* ------------------------------------------------------------------------- */
/* Connection contract                                                       */
/* ------------------------------------------------------------------------- */

void check_invalid_default_channel() {
  const fluent::channel invalid;
  const bool valid = invalid.valid();
  const std::uint64_t capacity = invalid.capacity();
  const std::uint64_t slot_size = invalid.slot_size();
  const shm::nonce generation = invalid.generation();
  const std::uint64_t outstanding = invalid.outstanding();

  const auto invalid_result = invalid.consume().try_for_each_borrowed(
      [](fluent::borrow_ref &) { return fluent::flow::next; });

  CHECK(!valid);
  CHECK(capacity == 0);
  CHECK(slot_size == 0);
  CHECK(generation == shm::nonce{});
  CHECK(outstanding == 0);
  CHECK(invalid_result.status == fluent::drain_status::invalid);
  CHECK(invalid_result.attempts == 0);
}

void check_connect_name_validation(const shm::config &config) {
  expect_error(shm::status::invalid_name,
               [&] { (void)fluent::channel::connect("", config); });
  expect_error(shm::status::invalid_name,
               [&] { (void)fluent::channel::connect("a/b", config); });
  expect_error(shm::status::invalid_name,
               [&] { (void)fluent::channel::connect(".", config); });
  expect_error(shm::status::invalid_name,
               [&] { (void)fluent::channel::connect("..", config); });
  expect_error(shm::status::invalid_name, [&] {
    (void)fluent::channel::connect(std::string(MPMC_SHM_NAME_MAX + 1, 'a'),
                                   config);
  });
  expect_error(shm::status::invalid_name, [&] {
    (void)fluent::channel::connect(std::string_view("ab\0cd", kShortNameBytes),
                                   config);
  });
}

void check_connect_config_validation(const std::string &name) {
  expect_error(shm::status::trust_not_declared, [&] {
    (void)fluent::channel::connect(
        name, {kDefaultSlots, kDefaultSlotBytes, shm::peers::none});
  });
  expect_error(shm::status::invalid_config, [&] {
    (void)fluent::channel::connect(
        name, make_config(kInvalidSlots, kDefaultSlotBytes));
  });
  expect_error(shm::status::invalid_config, [&] {
    (void)fluent::channel::connect(name, make_config(kDefaultSlots, 0));
  });
  expect_error(shm::status::invalid_config, [&] {
    (void)fluent::channel::connect(name,
                                   make_config(4, MPMC_SHM_MAX_SLOT_SIZE + 1));
  });
}

void check_connect_identity(const std::string &name,
                            const shm::config &config) {
  const fluent::channel channel = fluent::channel::connect(name, config);
  const bool valid = channel.valid();
  const std::uint64_t capacity = channel.capacity();
  const std::uint64_t slot_size = channel.slot_size();
  const shm::nonce generation = channel.generation();

  /* A raw C++17 handle attaches to the same named channel. */
  bool same_generation = false;
  bool same_capacity = false;
  bool same_slot_size = false;
  {
    const shm::channel raw = shm::channel::connect(name, config);
    same_generation = generation == raw.generation();
    same_capacity = capacity == raw.capacity();
    same_slot_size = slot_size == raw.slot_size();
    expect_error(shm::status::mismatch, [&] {
      (void)fluent::channel::connect(
          name, make_config(kLargeSlots, kDefaultSlotBytes));
    });
  }

  CHECK(valid);
  CHECK(capacity == 4);
  CHECK(slot_size == 64);
  // NOLINTNEXTLINE(readability-simplify-boolean-expr): CHECK() negates it.
  CHECK(generation.lo != 0 || generation.hi != 0);
  CHECK(same_generation);
  CHECK(same_capacity);
  CHECK(same_slot_size);
}

void check_try_connect(const std::string &name, const shm::config &config) {
  fluent::channel attached;
  const shm::status first =
      fluent::channel::try_connect(name, config, attached);
  const bool valid = attached.valid();
  const shm::status second =
      fluent::channel::try_connect(name, config, attached);

  CHECK_STATUS(first, shm::status::ok);
  CHECK(valid);
  CHECK_STATUS(second, shm::status::invalid);
}

void check_channel_move(const std::string &name, const shm::config &config) {
  fluent::channel attached;
  const shm::status attached_status =
      fluent::channel::try_connect(name, config, attached);
  const fluent::channel moved(std::move(attached));
  // NOLINTNEXTLINE(bugprone-use-after-move, hicpp-invalid-access-moved, clang-analyzer-cplusplus.Move): documented moved-from state
  const bool attached_valid = attached.valid();
  const std::uint64_t attached_capacity = attached.capacity();
  const bool moved_valid = moved.valid();
  const std::uint64_t moved_capacity = moved.capacity();

  fluent::channel bad;
  const shm::status bad_status = fluent::channel::try_connect("", config, bad);
  const bool bad_valid = bad.valid();

  CHECK_STATUS(attached_status, shm::status::ok);
  CHECK(!attached_valid);
  CHECK(attached_capacity == 0);
  CHECK(moved_valid);
  CHECK(moved_capacity == 4);
  CHECK_STATUS(bad_status, shm::status::invalid_name);
  CHECK(!bad_valid);
}

void check_optional_connect(const std::string &name,
                            const shm::config &config) {
  const std::optional<fluent::channel> optional =
      fluent::channel::try_connect(name, config);
  const bool has_value = optional.has_value();
  const bool valid = has_value && optional->valid();
  const std::uint64_t capacity = has_value ? optional->capacity() : 0;
  const bool invalid_absent =
      !fluent::channel::try_connect("", config).has_value();

  CHECK(has_value);
  if (has_value) {
    CHECK(valid);
    CHECK(capacity == 4);
  }
  CHECK(invalid_absent);
}

void check_moved_channel_consume(const std::string &name,
                                 const shm::config &config) {
  fluent::channel attached;
  const shm::status status =
      fluent::channel::try_connect(name, config, attached);
  const fluent::channel moved(std::move(attached));
  (void)moved;
  /* Moved-from channels fail closed through consume(). */
  // NOLINTNEXTLINE(bugprone-use-after-move, hicpp-invalid-access-moved, clang-analyzer-cplusplus.Move): documented moved-from state
  const auto moved_result = attached.consume().try_for_each_borrowed(
      [](fluent::borrow_ref &) { return fluent::flow::next; });

  CHECK_STATUS(status, shm::status::ok);
  CHECK(moved_result.status == fluent::drain_status::invalid);
}

void test_invalid_channel_and_connection() {
  check_invalid_default_channel();

  const shm::config config = make_config(kDefaultSlots, kDefaultSlotBytes);
  const std::string name = make_name("validation");
  check_connect_name_validation(config);
  check_connect_config_validation(name);
  check_connect_identity(name, config);
  check_try_connect(name, config);
  check_channel_move(name, config);
  check_optional_connect(name, config);
  check_moved_channel_consume(name, config);
}

/* ------------------------------------------------------------------------- */
/* Filters, take, built-ins                                                  */
/* ------------------------------------------------------------------------- */

void verify_byte_sum(const fluent::borrow_ref &borrow) {
  std::uint64_t visited = 0;
  borrow.for_each_byte([&](std::byte value) {
    visited += std::to_integer<std::uint64_t>(value);
  });
  std::uint64_t expected_visit = 0;
  for (const std::byte value : bytes_of(text_of(borrow))) {
    expected_visit += std::to_integer<std::uint64_t>(value);
  }
  CHECK(visited == expected_visit);
}

void verify_filtered_borrow(const fluent::borrow_ref &borrow,
                            std::span<const std::byte> prefix,
                            std::vector<std::string> &seen) {
  seen.push_back(text_of(borrow));
  CHECK(borrow.at(0) == std::byte{0x62});
  CHECK(borrow[0] == std::byte{0x62});
  CHECK(borrow.find(std::byte{0x62}) == 0);
  CHECK(borrow.find(std::byte{0x7a}) == fluent::borrow_ref::npos);
  CHECK(borrow.starts_with(prefix));
  CHECK(borrow.hash() ==
        fnv1a(std::span<const std::byte>(bytes_of(text_of(borrow)))));
  CHECK(borrow.crc32() ==
        crc32_ref(std::span<const std::byte>(bytes_of(text_of(borrow)))));
  verify_byte_sum(borrow);
}

void verify_release_counts(const fluent::drain_result &result) {
  CHECK(result.releases == 4);
  CHECK(result.cleanup_failures == 0);
  CHECK(result.transfers == 0);
}

void verify_filter_result(const fluent::drain_result &result,
                          const std::vector<std::string> &seen) {
  CHECK(result.status == fluent::drain_status::completed);
  CHECK(result.take_satisfied);
  CHECK(result.attempts == 4);
  CHECK(result.receives == 4);
  CHECK(result.matches == 2);
  CHECK(seen.size() == 2);
  verify_release_counts(result);
}

void verify_seen_text(const std::vector<std::string> &seen) {
  CHECK(seen[0] == "bbb");
  CHECK(seen[1] == "bbbb");
}

void check_filter_take_tail(const fluent::channel &channel) {
  /* The message after the take limit was not touched. */
  std::string last;
  const fluent::drain_result tail =
      channel.consume().take(1).try_for_each_borrowed(
          [&](fluent::borrow_ref &borrow) {
            last = text_of(borrow);
            return fluent::flow::next;
          });
  CHECK(tail.status == fluent::drain_status::completed);
  CHECK(tail.attempts == 1);
  CHECK(tail.matches == 1);
  CHECK(tail.releases == 1);
  CHECK(last == "ccccc");
}

void check_filter_empty_tail(const fluent::channel &channel) {
  const fluent::drain_result empty = channel.consume().try_for_each_borrowed(
      [&](fluent::borrow_ref &) { return fluent::flow::next; });
  CHECK(empty.status == fluent::drain_status::empty);
  CHECK(empty.attempts == 1);
  CHECK(empty.receives == 0);
  CHECK(empty.matches == 0);
}

void test_filters_take_and_builtins() {
  const std::string name = make_name("filters");
  {
    shm::channel producer = shm::channel::connect(
        name, make_config(kLargeSlots, kDefaultSlotBytes));
    const fluent::channel channel = fluent::channel::connect(
        name, make_config(kLargeSlots, kDefaultSlotBytes));

    send_text(producer, "aa");
    send_text(producer, "");
    send_text(producer, "bbb");
    send_text(producer, "bbbb");
    send_text(producer, "ccccc");

    const std::vector<std::byte> prefix = bytes_of("bb");
    const std::vector<std::byte> needle = bytes_of("bb");
    std::vector<std::string> seen;

    const fluent::drain_result result =
        channel.consume()
            .keep_if_first_byte(std::byte{0x62})
            .keep_if_length_at_least(3)
            .keep_if_prefix(prefix)
            .keep_if_contains(needle)
            .take(2)
            .for_each_borrowed([&](fluent::borrow_ref &borrow) {
              verify_filtered_borrow(borrow, prefix, seen);
              return fluent::flow::next;
            });
    verify_filter_result(result, seen);
    verify_seen_text(seen);
    check_filter_take_tail(channel);
    check_filter_empty_tail(channel);
  }
  cleanup(name);
}

void verify_binary_prefix(const fluent::borrow_ref &borrow) {
  const std::array<std::byte, 2> prefix = {std::byte{0x00}, std::byte{0xff}};
  CHECK(borrow.starts_with(std::span<const std::byte>(prefix)));
  const std::array<std::byte, 2> wrong = {std::byte{0x00}, std::byte{0xfe}};
  CHECK(!borrow.starts_with(std::span<const std::byte>(wrong)));
}

void verify_binary_lookup(const fluent::borrow_ref &borrow,
                          std::span<const std::byte> binary) {
  CHECK(borrow.size() == binary.size());
  CHECK(borrow.at(0) == binary[0]);
  CHECK(borrow.at(1) == binary[1]);
  CHECK(borrow.at(4) == binary[4]);
  CHECK(borrow.find(std::byte{0x00}) == 0);
  CHECK(borrow.find(std::byte{0x7f}) == 4);
  CHECK(borrow.find(std::byte{0x7e}) == fluent::borrow_ref::npos);
  CHECK(borrow.starts_with(binary));
  verify_binary_prefix(borrow);
}

void verify_binary_digest(const fluent::borrow_ref &borrow,
                          std::span<const std::byte> binary) {
  CHECK(borrow.hash() == fnv1a(binary));
  CHECK(borrow.crc32() == crc32_ref(binary));
}

void verify_binary_bounds(const fluent::borrow_ref &borrow) {
  bool at_threw = false;
  try {
    (void)borrow.at(borrow.size());
  } catch (const std::out_of_range &) {
    at_threw = true;
  }

  bool index_threw = false;
  try {
    (void)borrow[borrow.size()];
  } catch (const std::out_of_range &) {
    index_threw = true;
  }

  CHECK(at_threw);
  CHECK(index_threw);
}

void verify_binary_payload(const fluent::borrow_ref &borrow,
                           std::span<const std::byte> binary) {
  verify_binary_lookup(borrow, binary);
  verify_binary_digest(borrow, binary);
  verify_binary_bounds(borrow);
}

void verify_empty_payload(const fluent::borrow_ref &borrow) {
  const bool empty = borrow.empty();
  const bool empty_hash = borrow.hash() == fnv1a(std::span<const std::byte>{});
  const bool empty_crc = borrow.crc32() == 0;
  const bool empty_prefix = borrow.starts_with(std::span<const std::byte>{});
  const std::array<std::byte, 1> one = {std::byte{0x00}};
  const bool one_byte_prefix =
      borrow.starts_with(std::span<const std::byte>(one));
  const bool absent = borrow.find(std::byte{0x00}) == fluent::borrow_ref::npos;

  bool empty_at_threw = false;
  try {
    (void)borrow.at(0);
  } catch (const std::out_of_range &) {
    empty_at_threw = true;
  }

  CHECK(empty);
  CHECK(empty_hash);
  CHECK(empty_crc);
  CHECK(empty_prefix);
  CHECK(!one_byte_prefix);
  CHECK(absent);
  CHECK(empty_at_threw);
}

void verify_binary_result(const fluent::drain_result &result) {
  CHECK(result.status == fluent::drain_status::completed);
  CHECK(result.attempts == 2);
  CHECK(result.receives == 2);
  CHECK(result.matches == 2);
  CHECK(result.releases == 2);
}

void test_empty_and_binary_payloads() {
  const std::string name = make_name("binary");
  {
    shm::channel producer = shm::channel::connect(
        name, make_config(kLargeSlots, kDefaultSlotBytes));
    const fluent::channel channel = fluent::channel::connect(
        name, make_config(kLargeSlots, kDefaultSlotBytes));

    const std::array<std::byte, 5> binary = {std::byte{0x00}, std::byte{0xff},
                                             std::byte{0x10}, std::byte{0x00},
                                             std::byte{0x7f}};
    send_bytes(producer, binary);
    send_bytes(producer, {});

    std::uint64_t binary_index = 0;
    const fluent::drain_result result =
        channel.consume().take(2).for_each_borrowed(
            [&](fluent::borrow_ref &borrow) {
              if (binary_index == 0) {
                verify_binary_payload(borrow, binary);
              } else {
                verify_empty_payload(borrow);
              }
              ++binary_index;
              return fluent::flow::next;
            });

    verify_binary_result(result);
    CHECK(binary_index == 2);
  }
  cleanup(name);
}

void test_empty_rejected_by_first_byte() {
  const std::string name = make_name("empty-filter");
  {
    shm::channel producer =
        shm::channel::connect(name, make_config(kDefaultSlots, kTinySlotBytes));
    const fluent::channel channel = fluent::channel::connect(
        name, make_config(kDefaultSlots, kTinySlotBytes));

    send_text(producer, "");
    send_text(producer, "x");

    std::string seen;
    const fluent::drain_result result =
        channel.consume()
            .keep_if_first_byte(std::byte{0x78})
            .take(1)
            .for_each_borrowed([&](fluent::borrow_ref &borrow) {
              seen = text_of(borrow);
              return fluent::flow::next;
            });
    CHECK(result.status == fluent::drain_status::completed);
    CHECK(result.attempts == 2);
    CHECK(result.receives == 2);
    CHECK(result.matches == 1);
    CHECK(result.releases == 2);
    CHECK(seen == "x");
  }
  cleanup(name);
}

void check_length_range_validation(const fluent::channel &channel) {
  bool bad_range_threw = false;
  try {
    (void)channel.consume().keep_if_length_range(3, 2);
  } catch (const std::invalid_argument &) {
    bad_range_threw = true;
  }
  CHECK(bad_range_threw);
}

void check_length_range_scan(const fluent::channel &channel) {
  std::vector<std::string> seen;
  const fluent::drain_result result =
      channel.consume().keep_if_length_range(2, 3).take(2).for_each_borrowed(
          [&](fluent::borrow_ref &borrow) {
            seen.push_back(text_of(borrow));
            return fluent::flow::next;
          });
  CHECK(result.status == fluent::drain_status::completed);
  CHECK(result.attempts == 3);
  CHECK(result.receives == 3);
  CHECK(result.matches == 2);
  CHECK(result.releases == 3);
  CHECK(seen.size() == 2);
  CHECK(seen[0] == "ab");
  CHECK(seen[1] == "abc");
}

void check_prefix_lifetime(const fluent::channel &channel) {
  /* The prefix needle is owned by the recipe; the caller's span may die. */
  fluent::recipe recipe = channel.consume();
  {
    const std::vector<std::byte> prefix = bytes_of("ab");
    recipe = recipe.keep_if_prefix(prefix);
  }
  std::string last;
  const fluent::drain_result tail =
      recipe.take(1).try_for_each_borrowed([&](fluent::borrow_ref &borrow) {
        last = text_of(borrow);
        return fluent::flow::next;
      });
  CHECK(tail.status == fluent::drain_status::completed);
  CHECK(tail.matches == 1);
  CHECK(last == "abcd");
}

void check_empty_filters(const fluent::channel &channel) {
  /* Empty prefix and contains are valid and match every payload. */
  const fluent::drain_result empty_filter =
      channel.consume()
          .keep_if_prefix(std::span<const std::byte>{})
          .keep_if_contains(std::span<const std::byte>{})
          .try_for_each_borrowed(
              [&](fluent::borrow_ref &) { return fluent::flow::next; });
  CHECK(empty_filter.status == fluent::drain_status::empty);
}

void test_length_range_and_prefix_lifetime() {
  const std::string name = make_name("lengths");
  {
    shm::channel producer =
        shm::channel::connect(name, make_config(kLargeSlots, kSmallSlotBytes));
    const fluent::channel channel = fluent::channel::connect(
        name, make_config(kLargeSlots, kSmallSlotBytes));

    send_text(producer, "a");
    send_text(producer, "ab");
    send_text(producer, "abc");
    send_text(producer, "abcd");

    check_length_range_validation(channel);
    check_length_range_scan(channel);
    check_prefix_lifetime(channel);
    check_empty_filters(channel);
  }
  cleanup(name);
}

/* ------------------------------------------------------------------------- */
/* Attempt budget, take(0), stop                                             */
/* ------------------------------------------------------------------------- */

void check_attempt_budget(const fluent::channel &channel) {
  std::uint64_t matches = 0;
  const fluent::drain_result budgeted =
      channel.consume()
          .attempt_budget(2)
          .take(kTakeMessages)
          .try_for_each_borrowed([&](fluent::borrow_ref &) {
            ++matches;
            return fluent::flow::next;
          });
  CHECK(budgeted.status == fluent::drain_status::attempt_budget);
  CHECK(!budgeted.take_satisfied);
  CHECK(budgeted.attempts == 2);
  CHECK(budgeted.receives == 2);
  CHECK(budgeted.matches == 2);
  CHECK(budgeted.releases == 2);
  CHECK(matches == 2);
}

void check_zero_budget(const fluent::channel &channel) {
  const fluent::drain_result zero =
      channel.consume()
          .attempt_budget(0)
          .take(kTakeMessages)
          .try_for_each_borrowed(
              [&](fluent::borrow_ref &) { return fluent::flow::next; });

  const fluent::drain_result take_zero =
      channel.consume().take(0).for_each_borrowed(
          [&](fluent::borrow_ref &) { return fluent::flow::next; });

  CHECK(zero.status == fluent::drain_status::attempt_budget);
  CHECK(zero.attempts == 0);
  CHECK(zero.receives == 0);
  CHECK(zero.matches == 0);
  CHECK(take_zero.status == fluent::drain_status::completed);
  CHECK(take_zero.take_satisfied);
  CHECK(take_zero.attempts == 0);
  CHECK(take_zero.receives == 0);
}

void check_budget_tail(const fluent::channel &channel) {
  std::uint64_t drained = 0;
  const fluent::drain_result tail =
      channel.consume()
          .take(kTakeMessages)
          .try_for_each_borrowed([&](fluent::borrow_ref &) {
            ++drained;
            return fluent::flow::next;
          });
  CHECK(tail.status == fluent::drain_status::empty);
  CHECK(tail.attempts == 4);
  CHECK(tail.receives == 3);
  CHECK(tail.matches == 3);
  CHECK(tail.releases == 3);
  CHECK(drained == 3);
}

void test_attempt_budget_and_take_zero() {
  const std::string name = make_name("budget");
  {
    shm::channel producer =
        shm::channel::connect(name, make_config(kLargeSlots, kTinySlotBytes));
    const fluent::channel channel = fluent::channel::connect(
        name, make_config(kLargeSlots, kTinySlotBytes));

    for (int i = 0; i < kBudgetMessages; ++i) {
      const std::string text = "m" + std::to_string(i);
      send_text(producer, text);
    }

    check_attempt_budget(channel);
    check_zero_budget(channel);
    check_budget_tail(channel);
  }
  cleanup(name);
}

void test_try_default_bound() {
  const std::string name = make_name("try-bound");
  {
    shm::channel producer =
        shm::channel::connect(name, make_config(kDefaultSlots, kTinySlotBytes));
    const fluent::channel channel = fluent::channel::connect(
        name, make_config(kDefaultSlots, kTinySlotBytes));

    for (int i = 0; i < 4; ++i) {
      send_text(producer, "x");
    }

    const fluent::drain_result result =
        channel.consume()
            .take(kTakeMessages)
            .try_for_each_borrowed(
                [&](fluent::borrow_ref &) { return fluent::flow::next; });
    CHECK(result.status == fluent::drain_status::empty);
    CHECK(result.attempts == 5);
    CHECK(result.receives == 4);
    CHECK(result.matches == 4);
    CHECK(result.releases == 4);
  }
  cleanup(name);
}

void test_blocking_budget() {
  const std::string name = make_name("blocking-budget");
  {
    shm::channel producer =
        shm::channel::connect(name, make_config(kLargeSlots, kTinySlotBytes));
    const fluent::channel channel = fluent::channel::connect(
        name, make_config(kLargeSlots, kTinySlotBytes));

    for (int i = 0; i < kBudgetMessages; ++i) {
      send_text(producer, "b");
    }

    const fluent::drain_result result =
        channel.consume()
            .attempt_budget(3)
            .take(kTakeMessages)
            .for_each_borrowed(
                [&](fluent::borrow_ref &) { return fluent::flow::next; });
    CHECK(result.status == fluent::drain_status::attempt_budget);
    CHECK(result.attempts == 3);
    CHECK(result.receives == 3);
    CHECK(result.matches == 3);
    CHECK(result.releases == 3);
  }
  cleanup(name);
}

void check_stop_flag() {
  const std::string name = make_name("stop-flag");
  shm::channel producer =
      shm::channel::connect(name, make_config(kDefaultSlots, kTinySlotBytes));
  const fluent::channel channel = fluent::channel::connect(
      name, make_config(kDefaultSlots, kTinySlotBytes));
  send_text(producer, "a");
  send_text(producer, "b");
  send_text(producer, "c");

  fluent::stop_source stop;
  const fluent::drain_result result =
      channel.consume()
          .stop_token(stop.get_token())
          .take(kTakeMessages)
          .for_each_borrowed([&](fluent::borrow_ref &) {
            stop.request_stop();
            return fluent::flow::next;
          });
  CHECK(result.status == fluent::drain_status::stopped);
  CHECK(result.attempts == 1);
  CHECK(result.receives == 1);
  CHECK(result.matches == 1);
  CHECK(result.releases == 1);
  cleanup(name);
}

void check_stop_predicate() {
  const std::string name = make_name("stop-predicate");
  shm::channel producer =
      shm::channel::connect(name, make_config(kDefaultSlots, kTinySlotBytes));
  const fluent::channel channel = fluent::channel::connect(
      name, make_config(kDefaultSlots, kTinySlotBytes));
  send_text(producer, "a");
  send_text(producer, "b");

  int calls = 0;
  std::uint64_t seen = 0;
  const fluent::drain_result result =
      channel.consume()
          .stop_when([&] { return calls >= 1; })
          .take(kTakeMessages)
          .for_each_borrowed([&](fluent::borrow_ref &) {
            ++calls;
            ++seen;
            return fluent::flow::next;
          });
  CHECK(result.status == fluent::drain_status::stopped);
  CHECK(result.attempts == 1);
  CHECK(result.matches == 1);
  CHECK(result.releases == 1);
  CHECK(seen == 1);
  cleanup(name);
}

void check_stop_action() {
  const std::string name = make_name("stop-action");
  shm::channel producer =
      shm::channel::connect(name, make_config(kDefaultSlots, kTinySlotBytes));
  const fluent::channel channel = fluent::channel::connect(
      name, make_config(kDefaultSlots, kTinySlotBytes));
  send_text(producer, "a");
  send_text(producer, "b");

  const fluent::drain_result result =
      channel.consume()
          .take(kTakeMessages)
          .for_each_borrowed(
              [&](fluent::borrow_ref &) { return fluent::flow::stop; });
  CHECK(result.status == fluent::drain_status::stopped);
  CHECK(result.attempts == 1);
  CHECK(result.matches == 1);
  CHECK(result.releases == 1);
  cleanup(name);
}

void check_stop_before() {
  const std::string name = make_name("stop-before");
  shm::channel producer =
      shm::channel::connect(name, make_config(kDefaultSlots, kTinySlotBytes));
  const fluent::channel channel = fluent::channel::connect(
      name, make_config(kDefaultSlots, kTinySlotBytes));
  send_text(producer, "a");

  fluent::stop_source stop;
  stop.request_stop();
  const fluent::drain_result result =
      channel.consume()
          .stop_token(stop.get_token())
          .take(kTakeMessages)
          .for_each_borrowed(
              [&](fluent::borrow_ref &) { return fluent::flow::next; });
  CHECK(result.status == fluent::drain_status::stopped);
  CHECK(result.attempts == 0);
  cleanup(name);
}

void test_stop() {
  check_stop_flag();
  check_stop_predicate();
  check_stop_action();
  check_stop_before();
}

static_assert(noexcept(fluent::channel::remove_if_generation(
                  std::declval<std::string_view>(),
                  std::declval<fluent::nonce>())),
              "remove_if_generation must not throw");
static_assert(noexcept(fluent::atomic_backend_class()),
              "backend observation must not throw");

/* ------------------------------------------------------------------------- */
/* Disposition terminals                                                     */

void verify_stopped_tail(const fluent::drain_result &stopped, int invocations);
void verify_requeue_ownership(const fluent::drain_result &requeued);
void verify_requeue_drain_tail(const fluent::drain_result &drained,
                               const std::vector<std::string> &seen);
/* ------------------------------------------------------------------------- */

void verify_ack_borrow(fluent::disposition_borrow &borrow,
                       std::vector<std::string> &seen) {
  seen.push_back(text_of(borrow));
  CHECK(borrow.compare(borrow) == std::strong_ordering::equal);
  if (text_of(borrow) == "a") {
    CHECK(borrow.load<std::uint8_t>(0) == std::uint8_t{0x61});
    CHECK(borrow.find(std::byte{0x61}) == 0);
    CHECK(borrow.hash() == fnv1a(std::span<const std::byte>(bytes_of("a"))));
  }
}

void verify_ack_status(const fluent::drain_result &acked) {
  CHECK(acked.status == fluent::drain_status::completed);
  CHECK(acked.ok());
  CHECK(acked.attempts == 3);
  CHECK(acked.receives == 3);
  CHECK(acked.matches == 3);
}

void verify_ack_counts(const fluent::drain_result &acked) {
  verify_ack_status(acked);
  CHECK(acked.releases == 3);
  CHECK(acked.requeues == 0);
  CHECK(acked.cleanup_failures == 0);
  CHECK(acked.transfers == 0);
  CHECK(acked.take_satisfied);
  check_counts(acked);
}

void verify_ack_seen(const std::vector<std::string> &seen) {
  CHECK(seen.size() == 3);
  CHECK(seen[0] == "a");
  CHECK(seen[1] == "b");
  CHECK(seen[2] == "c");
}

void verify_stopped_counts(const fluent::drain_result &stopped,
                           int invocations) {
  CHECK(stopped.status == fluent::drain_status::stopped);
  CHECK(stopped.ok());
  CHECK(stopped.attempts == 1);
  CHECK(stopped.receives == 1);
  CHECK(stopped.matches == 1);
  verify_stopped_tail(stopped, invocations);
}

void verify_stopped_tail(const fluent::drain_result &stopped, int invocations) {
  CHECK(stopped.releases == 1);
  CHECK(stopped.requeues == 0);
  CHECK(stopped.cleanup_failures == 0);
  CHECK(invocations == 1);
  check_counts(stopped);
}

void test_disposition_ack_and_stop() {
  const std::string name = make_name("disposition-flow");
  {
    shm::channel producer =
        shm::channel::connect(name, make_config(kLargeSlots, kSmallSlotBytes));
    const fluent::channel channel = fluent::channel::connect(
        name, make_config(kLargeSlots, kSmallSlotBytes));

    send_text(producer, "a");
    send_text(producer, "b");
    send_text(producer, "c");

    std::vector<std::string> seen;
    const fluent::drain_result acked =
        channel.consume().take(3).try_for_each_disposition(
            [&](fluent::disposition_borrow &borrow) {
              verify_ack_borrow(borrow, seen);
              return fluent::disposition::ack;
            });
    verify_ack_counts(acked);
    verify_ack_seen(seen);

    send_text(producer, "d");
    send_text(producer, "e");

    int invocations = 0;
    const fluent::drain_result stopped =
        channel.consume()
            .take(kTakeMessages)
            .for_each_disposition([&](fluent::disposition_borrow &borrow) {
              ++invocations;
              CHECK(text_of(borrow) == "d");
              return fluent::disposition::ack_and_stop;
            });
    verify_stopped_counts(stopped, invocations);
  }
  cleanup(name);
}

void verify_requeue_counts(const fluent::drain_result &requeued) {
  CHECK(requeued.status == fluent::drain_status::requeued);
  CHECK(requeued.ok());
  CHECK(requeued.attempts == 1);
  CHECK(requeued.receives == 1);
  CHECK(requeued.matches == 1);
  verify_requeue_ownership(requeued);
}

void verify_requeue_ownership(const fluent::drain_result &requeued) {
  CHECK(requeued.releases == 0);
  CHECK(requeued.requeues == 1);
  CHECK(requeued.cleanup_failures == 0);
  CHECK(requeued.requeue_status == shm::status::ok);
  CHECK(!requeued.take_satisfied);
  check_counts(requeued);
}

void verify_requeue_drain(const fluent::drain_result &drained,
                          const std::vector<std::string> &seen) {
  CHECK(drained.status == fluent::drain_status::empty);
  CHECK(drained.attempts == 3);
  CHECK(drained.receives == 2);
  CHECK(drained.matches == 2);
  verify_requeue_drain_tail(drained, seen);
}

void verify_requeue_drain_tail(const fluent::drain_result &drained,
                               const std::vector<std::string> &seen) {
  CHECK(drained.releases == 2);
  CHECK(drained.requeues == 0);
  check_counts(drained);
  CHECK(seen.size() == 3);
  CHECK(seen[1] == "B");
  CHECK(seen[2] == "A");
}

void check_requeue_empty_payload(shm::channel &producer,
                                 const fluent::channel &channel) {
  /* An empty payload remains empty across a requeue. */
  send_text(producer, "");
  const fluent::drain_result empty_requeued =
      channel.consume().take(1).try_for_each_disposition(
          [&](fluent::disposition_borrow &borrow) {
            CHECK(borrow.empty());
            return fluent::disposition::requeue;
          });
  const fluent::drain_result empty_drained =
      channel.consume().take(1).try_for_each_disposition(
          [&](fluent::disposition_borrow &borrow) {
            CHECK(borrow.empty());
            return fluent::disposition::ack;
          });

  CHECK(empty_requeued.status == fluent::drain_status::requeued);
  CHECK(empty_requeued.requeues == 1);
  CHECK(empty_drained.status == fluent::drain_status::completed);
  CHECK(empty_drained.releases == 1);
}

void test_disposition_requeue_order() {
  const std::string name = make_name("disposition-requeue");
  {
    shm::channel producer =
        shm::channel::connect(name, make_config(kLargeSlots, kSmallSlotBytes));
    const fluent::channel channel = fluent::channel::connect(
        name, make_config(kLargeSlots, kSmallSlotBytes));

    send_text(producer, "A");
    send_text(producer, "B");

    std::vector<std::string> seen;
    const fluent::drain_result requeued =
        channel.consume()
            .take(kTakeMessages)
            .try_for_each_disposition([&](fluent::disposition_borrow &borrow) {
              seen.push_back(text_of(borrow));
              return fluent::disposition::requeue;
            });
    const bool saw_one = seen.size() == 1;
    const bool saw_a = saw_one && seen[0] == "A";

    /* Requeue is a new publication event: B then A. */
    const fluent::drain_result drained =
        channel.consume()
            .take(kTakeMessages)
            .try_for_each_disposition([&](fluent::disposition_borrow &borrow) {
              seen.push_back(text_of(borrow));
              return fluent::disposition::ack;
            });

    verify_requeue_counts(requeued);
    CHECK(saw_one);
    CHECK(saw_a);
    verify_requeue_drain(drained, seen);

    check_requeue_empty_payload(producer, channel);
  }
  cleanup(name);
}

void check_disposition_requeue_take(shm::channel &producer,
                                    const std::string &name) {
  /* A requeue stops the terminal but still satisfies take(1) by match. */
  send_text(producer, "take");
  const fluent::channel channel =
      fluent::channel::connect(name, make_config(kLargeSlots, kSmallSlotBytes));
  const fluent::drain_result satisfied =
      channel.consume().take(1).try_for_each_disposition(
          [&](fluent::disposition_borrow &borrow) {
            CHECK(text_of(borrow) == "take");
            return fluent::disposition::requeue;
          });
  CHECK(satisfied.status == fluent::drain_status::requeued);
  CHECK(satisfied.take_satisfied);
  CHECK(satisfied.matches == 1);
  CHECK(satisfied.requeues == 1);
  check_counts(satisfied);
}

void check_disposition_timeout_expired(const fluent::channel &channel) {
  /* timeout(0) times out before a receive. */
  const fluent::drain_result expired =
      channel.consume()
          .timeout(std::chrono::milliseconds(0))
          .take(kTakeMessages)
          .try_for_each_disposition([&](fluent::disposition_borrow &) {
            CHECK(false);
            return fluent::disposition::ack;
          });
  CHECK(expired.status == fluent::drain_status::timed_out);
  CHECK(expired.ok());
  CHECK(expired.attempts == 0);
  CHECK(expired.receives == 0);
  CHECK(expired.matches == 0);
  check_counts(expired);
}

void check_disposition_take_before_deadline(const fluent::channel &channel) {
  /* take(0) is checked before the deadline. */
  const fluent::drain_result take_zero =
      channel.consume()
          .take(0)
          .timeout(std::chrono::milliseconds(0))
          .try_for_each_disposition([&](fluent::disposition_borrow &) {
            return fluent::disposition::ack;
          });
  CHECK(take_zero.status == fluent::drain_status::completed);
  CHECK(take_zero.take_satisfied);
  CHECK(take_zero.attempts == 0);
  check_counts(take_zero);
}

void check_disposition_future_deadline(const fluent::channel &channel) {
  /* A future deadline does not turn a non-blocking empty scan into a
   * timeout.  First drain the message requeued above. */
  const fluent::drain_result drained =
      channel.consume().take(1).try_for_each_disposition(
          [&](fluent::disposition_borrow &) {
            return fluent::disposition::ack;
          });
  const fluent::drain_result empty =
      channel.consume()
          .timeout(std::chrono::hours(1))
          .try_for_each_disposition([&](fluent::disposition_borrow &) {
            return fluent::disposition::ack;
          });

  CHECK(drained.status == fluent::drain_status::completed);
  CHECK(empty.status == fluent::drain_status::empty);
  CHECK(empty.ok());
}

void check_disposition_wait_saturation(const fluent::channel &channel) {
  /* NaN and non-positive relative waits fail closed; an infinite or huge
   * integral wait saturates without overflowing the clock conversion. */
  const fluent::drain_result nan_wait =
      channel.consume()
          .timeout(std::chrono::duration<double>(
              std::numeric_limits<double>::quiet_NaN()))
          .try_for_each_disposition([&](fluent::disposition_borrow &) {
            CHECK(false);
            return fluent::disposition::ack;
          });

  const fluent::drain_result infinite_wait =
      channel.consume()
          .timeout(std::chrono::duration<double>(
              std::numeric_limits<double>::infinity()))
          .try_for_each_disposition([&](fluent::disposition_borrow &) {
            return fluent::disposition::ack;
          });

  const fluent::drain_result huge_wait =
      channel.consume()
          .timeout(std::chrono::hours(std::numeric_limits<std::int64_t>::max()))
          .try_for_each_disposition([&](fluent::disposition_borrow &) {
            return fluent::disposition::ack;
          });

  const fluent::drain_result max_wait =
      channel.consume()
          .timeout(std::chrono::steady_clock::duration::max())
          .try_for_each_disposition([&](fluent::disposition_borrow &) {
            return fluent::disposition::ack;
          });

  /* A period whose integer ratio to the clock period is not representable
   * still has a representable tick count and must compile. */
  using wide_period = std::chrono::duration<
      double, std::ratio<std::numeric_limits<std::intmax_t>::max()>>;
  const fluent::drain_result wide_wait =
      channel.consume()
          .timeout(wide_period{1e-18})
          .try_for_each_disposition([&](fluent::disposition_borrow &) {
            return fluent::disposition::ack;
          });

  CHECK(nan_wait.status == fluent::drain_status::timed_out);
  CHECK(nan_wait.attempts == 0);
  CHECK(infinite_wait.status == fluent::drain_status::empty);
  CHECK(huge_wait.status == fluent::drain_status::empty);
  CHECK(max_wait.status == fluent::drain_status::empty);
  CHECK(wide_wait.status == fluent::drain_status::empty);
}

void check_disposition_borrowed_deadline(shm::channel &producer,
                                         const fluent::channel &channel) {
  /* Existing borrow terminals honor a deadline too. */
  send_text(producer, "borrowed");
  const fluent::drain_result borrowed_expired =
      channel.consume()
          .timeout(std::chrono::milliseconds(0))
          .take(kTakeMessages)
          .try_for_each_borrowed([&](fluent::borrow_ref &) {
            CHECK(false);
            return fluent::flow::next;
          });
  CHECK(borrowed_expired.status == fluent::drain_status::timed_out);
  CHECK(borrowed_expired.attempts == 0);
}

void verify_disposition_after_work(const fluent::drain_result &after_work,
                                   std::uint64_t callbacks) {
  CHECK(after_work.status == fluent::drain_status::timed_out);
  CHECK(after_work.ok());
  CHECK(after_work.attempts == 1);
  CHECK(after_work.receives == 1);
  CHECK(after_work.matches == 1);
  CHECK(after_work.releases == 1);
  CHECK(callbacks == 1);
  check_counts(after_work);
}

void check_disposition_deadline_after_callback(const fluent::channel &channel) {
  /* The deadline is checked after the in-flight callback and its release,
   * never during the callback. */
  std::uint64_t callbacks = 0;
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(1);
  const fluent::drain_result after_work =
      channel.consume()
          .deadline(deadline)
          .take(kTakeMessages)
          .try_for_each_disposition([&](fluent::disposition_borrow &borrow) {
            ++callbacks;
            CHECK(text_of(borrow) == "borrowed");
            std::this_thread::sleep_until(deadline +
                                          std::chrono::milliseconds(1));
            return fluent::disposition::ack;
          });
  verify_disposition_after_work(after_work, callbacks);
}

void check_disposition_blocking_deadline(const fluent::channel &channel) {
  /* A blocking empty wait wakes at the deadline. */
  std::uint64_t blocking_callbacks = 0;
  const fluent::drain_result blocking =
      channel.consume()
          .timeout(std::chrono::milliseconds(200))
          .take(kTakeMessages)
          .for_each_disposition([&](fluent::disposition_borrow &) {
            ++blocking_callbacks;
            return fluent::disposition::ack;
          });
  CHECK(blocking.status == fluent::drain_status::timed_out);
  CHECK(blocking.ok());
  CHECK(blocking.receives == 0);
  CHECK(blocking.attempts >= 1);
  CHECK(blocking_callbacks == 0);
  check_counts(blocking);
}

void test_disposition_take_requeue_and_timeout() {
  const std::string name = make_name("disposition-timeout");
  {
    shm::channel producer =
        shm::channel::connect(name, make_config(kLargeSlots, kSmallSlotBytes));
    const fluent::channel channel = fluent::channel::connect(
        name, make_config(kLargeSlots, kSmallSlotBytes));

    check_disposition_requeue_take(producer, name);
    check_disposition_timeout_expired(channel);
    check_disposition_take_before_deadline(channel);
    check_disposition_future_deadline(channel);
    check_disposition_wait_saturation(channel);
    check_disposition_borrowed_deadline(producer, channel);
    check_disposition_deadline_after_callback(channel);
    check_disposition_blocking_deadline(channel);
  }
  cleanup(name);
}

void check_deadline_exact_fit(
    std::chrono::steady_clock::duration::rep now,
    std::chrono::steady_clock::duration::rep max,
    std::chrono::steady_clock::duration::rep &absolute) {
  using rep = std::chrono::steady_clock::duration::rep;
  const bool exact = fluent::detail::relative_deadline(
      now, max, std::chrono::nanoseconds(max - now), absolute);
  const rep exact_absolute = absolute;
  const bool over = fluent::detail::relative_deadline(
      now, max, std::chrono::nanoseconds(max - now + 1), absolute);
  const rep over_absolute = absolute;
  const bool boundary = fluent::detail::relative_deadline(
      now, max, std::chrono::nanoseconds(max - 1023), absolute);
  const rep boundary_absolute = absolute;
  const bool epoch = fluent::detail::relative_deadline(
      rep{1800}, max, std::chrono::nanoseconds(max - 1599), absolute);
  const rep epoch_absolute = absolute;

  CHECK(exact);
  CHECK(exact_absolute == max);
  CHECK(over);
  CHECK(over_absolute == max);
  CHECK(boundary);
  CHECK(boundary_absolute == max);
  CHECK(epoch);
  CHECK(epoch_absolute == max);
}

void check_deadline_limits(std::chrono::steady_clock::duration::rep now,
                           std::chrono::steady_clock::duration::rep max,
                           std::chrono::steady_clock::duration::rep &absolute) {
  using rep = std::chrono::steady_clock::duration::rep;
  const bool from_zero = fluent::detail::relative_deadline(
      rep{0}, max, std::chrono::nanoseconds(max), absolute);
  const rep from_zero_absolute = absolute;
  const bool infinite = fluent::detail::relative_deadline(
      now, max,
      std::chrono::duration<double>(std::numeric_limits<double>::infinity()),
      absolute);
  const rep infinite_absolute = absolute;
  const bool zero = fluent::detail::relative_deadline(
      now, max, std::chrono::nanoseconds(0), absolute);
  const bool negative = fluent::detail::relative_deadline(
      now, max, std::chrono::nanoseconds(-1), absolute);

  CHECK(from_zero);
  CHECK(from_zero_absolute == max);
  CHECK(infinite);
  CHECK(infinite_absolute == max);
  CHECK(!zero);
  CHECK(!negative);
}

void check_deadline_negative_epoch(
    std::chrono::steady_clock::duration::rep max,
    std::chrono::steady_clock::duration::rep &absolute) {
  using rep = std::chrono::steady_clock::duration::rep;
  /* A negative epoch count has more headroom than the delta maximum.  The
   * clamp must use the actual headroom, not the delta limit. */
  constexpr rep negative_now = -100;
  const bool converted = fluent::detail::relative_deadline(
      negative_now, max, std::chrono::nanoseconds(max), absolute);
  const rep result = absolute;

  CHECK(converted);
  CHECK(result == max - 100);
}

#if defined(__SIZEOF_INT128__)
void check_deadline_negative_epoch_wide(
    std::chrono::steady_clock::duration::rep max,
    std::chrono::steady_clock::duration::rep &absolute) {
  using rep = std::chrono::steady_clock::duration::rep;
  __extension__ typedef unsigned __int128 u128;
  constexpr rep negative_now = -100;
  using wide_clock =
      std::chrono::duration<u128, std::chrono::steady_clock::duration::period>;
  const bool below = fluent::detail::relative_deadline(
      negative_now, max, wide_clock{static_cast<u128>(max) + 99}, absolute);
  const rep below_absolute = absolute;
  const bool exact = fluent::detail::relative_deadline(
      negative_now, max, wide_clock{static_cast<u128>(max) + 100}, absolute);
  const rep exact_absolute = absolute;
  const bool above = fluent::detail::relative_deadline(
      negative_now, max, wide_clock{static_cast<u128>(max) + 101}, absolute);
  const rep above_absolute = absolute;
  const bool infinite = fluent::detail::relative_deadline(
      negative_now, max,
      std::chrono::duration<double>(std::numeric_limits<double>::infinity()),
      absolute);
  const rep infinite_absolute = absolute;

  CHECK(below);
  CHECK(below_absolute == max - 1);
  CHECK(exact);
  CHECK(exact_absolute == max);
  CHECK(above);
  CHECK(above_absolute == max);
  CHECK(infinite);
  CHECK(infinite_absolute == max);
}
#endif

void check_duration_ticks_wide(
    std::chrono::steady_clock::duration::rep max,
    std::chrono::steady_clock::duration::rep &absolute) {
  using rep = std::chrono::steady_clock::duration::rep;
  using clock_duration = std::chrono::steady_clock::duration;
  using clock_period = clock_duration::period;
  using unsigned_rep = std::make_unsigned_t<rep>;
#if defined(__SIZEOF_INT128__)
  __extension__ typedef unsigned __int128 u128;
  /* A negative signed intermediate would misread an unsigned maximum. */
  using wide_seconds = std::chrono::duration<u128, std::ratio<1>>;
  unsigned_rep unsigned_ticks = 0;
  const bool wide_ticks_ok = fluent::detail::duration_to_clock_ticks(
      wide_seconds{~static_cast<u128>(0)}, static_cast<unsigned_rep>(1000),
      unsigned_ticks);

  /* libstdc++ strict mode does not classify the GNU 128-bit types as
   * integral.  With a one-third-tick period, the exact ceiling is max - 1;
   * the long-double fallback rounds it one tick lower. */
  using wide_ratio = std::chrono::duration<
      u128, std::ratio<clock_period::num, clock_period::den * 3>>;
  const u128 wide_count = static_cast<u128>(3) * static_cast<u128>(max) - 4;
  const bool wide_deadline_ok = fluent::detail::relative_deadline(
      rep{1}, max, wide_ratio{wide_count}, absolute);
  const rep wide_deadline_absolute = absolute;

  /* The strict-mode trait miss also applies to cv-qualified reps.  libc++
   * rejects a cv-qualified duration rep at class instantiation, so keep this
   * check on libstdc++, where the trait miss it targets occurs. */
#if defined(__GLIBCXX__)
  using wide_ratio_const = std::chrono::duration<
      const u128, std::ratio<clock_period::num, clock_period::den * 3>>;
  const bool wide_const_ok = fluent::detail::relative_deadline(
      rep{1}, max, wide_ratio_const{wide_count}, absolute);
  const rep wide_const_absolute = absolute;
#endif

  CHECK(wide_ticks_ok);
  CHECK(unsigned_ticks == 1000);
  CHECK(wide_deadline_ok);
  CHECK(wide_deadline_absolute == max);
#if defined(__GLIBCXX__)
  CHECK(wide_const_ok);
  CHECK(wide_const_absolute == max);
#endif
#else
  (void)max;
  (void)absolute;
  (void)unsigned_rep{};
#endif
}

void check_duration_ticks_custom(std::chrono::steady_clock::duration::rep max) {
  using rep = std::chrono::steady_clock::duration::rep;
  using clock_duration = std::chrono::steady_clock::duration;
  using clock_period = clock_duration::period;
  using unsigned_rep = std::make_unsigned_t<rep>;
  unsigned_rep ticks = 0;

  /* Integral custom periods use exact rational ceiling below saturation. */
  using third_tick = std::chrono::duration<
      rep, std::ratio<clock_period::num, clock_period::den * 3>>;
  const bool three_ok =
      fluent::detail::duration_to_clock_ticks(third_tick{3}, 100, ticks);
  const unsigned_rep three_ticks = ticks;
  const bool four_ok =
      fluent::detail::duration_to_clock_ticks(third_tick{4}, 100, ticks);
  const unsigned_rep four_ticks = ticks;

  /* A large custom period still saturates at the limit. */
  using thirds = std::chrono::duration<std::int64_t, std::ratio<1, 3>>;
  const bool saturated_ok = fluent::detail::duration_to_clock_ticks(
      thirds{std::numeric_limits<std::int64_t>::max()},
      static_cast<unsigned_rep>(max), ticks);
  const unsigned_rep saturated_ticks = ticks;

  CHECK(three_ok);
  CHECK(three_ticks == 1);
  CHECK(four_ok);
  CHECK(four_ticks == 2);
  CHECK(saturated_ok);
  CHECK(saturated_ticks == static_cast<unsigned_rep>(max));
}

void test_timeout_deadline_saturation_arithmetic() {
  using rep = std::chrono::steady_clock::duration::rep;
  constexpr rep max = std::numeric_limits<rep>::max();
  constexpr rep now = 2048;

  /* Exact fit, one tick over, the near-2^63 rounding boundary, and the
   * reproduced large-wait case. */
  rep absolute = 0;
  check_deadline_exact_fit(now, max, absolute);
  check_deadline_limits(now, max, absolute);
  check_deadline_negative_epoch(max, absolute);
#if defined(__SIZEOF_INT128__)
  check_deadline_negative_epoch_wide(max, absolute);
#endif
  check_duration_ticks_wide(max, absolute);
  check_duration_ticks_custom(max);
}

void check_disposition_throw(const fluent::channel &channel) {
  bool caught = false;
  try {
    (void)channel.consume()
        .take(kTakeMessages)
        .for_each_disposition(
            [&](fluent::disposition_borrow &) -> fluent::disposition {
              throw std::runtime_error("disposition failed");
            });
  } catch (const std::runtime_error &e) {
    caught = std::string(e.what()) == "disposition failed";
  }
  CHECK(caught);
  CHECK(channel.recycle_failures() == 0);
}

void check_disposition_throw_followup(shm::channel &producer,
                                      const fluent::channel &channel) {
  /* The throwing message was released, not requeued: y is followed by z. */
  send_text(producer, "z");
  std::string seen;
  const fluent::drain_result result =
      channel.consume().take(2).try_for_each_disposition(
          [&](fluent::disposition_borrow &borrow) {
            seen += text_of(borrow);
            return fluent::disposition::ack;
          });
  const fluent::drain_result none = channel.consume().try_for_each_disposition(
      [&](fluent::disposition_borrow &) { return fluent::disposition::ack; });

  CHECK(result.status == fluent::drain_status::completed);
  CHECK(result.receives == 2);
  CHECK(result.releases == 2);
  CHECK(result.requeues == 0);
  CHECK(seen == "yz");
  check_counts(result);
  CHECK(none.status == fluent::drain_status::empty);
}

void test_disposition_exception_cleanup() {
  const std::string name = make_name("disposition-throw");
  {
    shm::channel producer = shm::channel::connect(
        name, make_config(kDefaultSlots, kSmallSlotBytes));
    const fluent::channel channel = fluent::channel::connect(
        name, make_config(kDefaultSlots, kSmallSlotBytes));

    send_text(producer, "x");
    send_text(producer, "y");

    check_disposition_throw(channel);
    check_disposition_throw_followup(producer, channel);
  }
  cleanup(name);
}

void test_disposition_invalid_enum_cleanup() {
  const std::string name = make_name("disposition-invalid");
  {
    shm::channel producer = shm::channel::connect(
        name, make_config(kDefaultSlots, kSmallSlotBytes));
    const fluent::channel channel = fluent::channel::connect(
        name, make_config(kDefaultSlots, kSmallSlotBytes));

    send_text(producer, "bad");
    send_text(producer, "next");

    bool caught = false;
    try {
      (void)channel.consume().take(1).try_for_each_disposition(
          [&](fluent::disposition_borrow &) -> fluent::disposition {
            // NOLINTNEXTLINE(clang-analyzer-optin.core.EnumCastOutOfRange): deliberately invalid value tests callback contract enforcement
            return static_cast<fluent::disposition>(kInvalidDisposition);
          });
    } catch (const std::invalid_argument &) {
      caught = true;
    }
    const std::uint64_t recycle_failures = channel.recycle_failures();

    /* A contract-violating enum is released once, never requeued. */
    std::string seen;
    const fluent::drain_result result =
        channel.consume().take(1).try_for_each_disposition(
            [&](fluent::disposition_borrow &borrow) {
              seen = text_of(borrow);
              return fluent::disposition::ack;
            });

    CHECK(caught);
    CHECK(recycle_failures == 0);
    CHECK(result.status == fluent::drain_status::completed);
    CHECK(result.receives == 1);
    CHECK(result.releases == 1);
    CHECK(seen == "next");
    check_counts(result);
  }
  cleanup(name);
}

// NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <sys/types.h> to pid_t
void expect_child_success(pid_t pid) {
  int child_status = 0;
  const bool pid_ok = pid > 0;
  const pid_t waited = pid_ok ? waitpid(pid, &child_status, 0) : pid_t{-1};
  // NOLINTNEXTLINE(misc-include-cleaner): Linux 18.1.8 glibc header model does not map <sys/wait.h> to WIFEXITED
  const bool exited = WIFEXITED(child_status);
  // NOLINTNEXTLINE(misc-include-cleaner): Linux 18.1.8 glibc header model does not map <sys/wait.h> to WEXITSTATUS
  const int exit_code = exited ? WEXITSTATUS(child_status) : -1;

  CHECK(pid_ok);
  CHECK(waited == pid);
  CHECK(exited);
  if (exited) {
    CHECK(exit_code == 0);
  }
}

auto fork_failure_child_ok(const fluent::drain_result &result) -> bool {
  return result.status == fluent::drain_status::cleanup_failure &&
         result.requeue_status == shm::status::forked &&
         result.cleanup_failures == 1 && result.requeues == 0 &&
         result.receives == 1 && result.take_satisfied;
}

void verify_fork_failure_parent(const fluent::drain_result &result) {
  CHECK(result.status == fluent::drain_status::completed);
  CHECK(result.receives == 1);
  CHECK(result.releases == 1);
  CHECK(result.requeues == 0);
  CHECK(result.cleanup_failures == 0);
  check_counts(result);
}

void test_disposition_requeue_failure_after_fork() {
  const std::string name = make_name("disposition-fork-fail");
  {
    shm::channel producer = shm::channel::connect(
        name, make_config(kDefaultSlots, kSmallSlotBytes));
    const fluent::channel channel = fluent::channel::connect(
        name, make_config(kDefaultSlots, kSmallSlotBytes));
    send_text(producer, "fork-fail");

    // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <sys/types.h> to pid_t
    pid_t pid = -1;
    const fluent::drain_result result =
        channel.consume().take(1).for_each_disposition(
            [&](fluent::disposition_borrow &borrow) {
              CHECK(text_of(borrow) == "fork-fail");
              pid = fork();
              if (pid == 0) {
                return fluent::disposition::requeue;
              }
              return fluent::disposition::ack;
            });

    if (pid == 0) {
      /* The inherited handle must not requeue.  The failed native requeue is
       * recorded as a cleanup failure, not retried as a release. */
      _exit(fork_failure_child_ok(result) ? 0 : 1);
    }

    verify_fork_failure_parent(result);
    expect_child_success(pid);
  }
  cleanup(name);
}

// NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <sys/types.h> to pid_t
auto spawn_requeue_crash_child(const std::string &name) -> pid_t {
  const pid_t pid = fork();
  if (pid != 0) {
    return pid;
  }
  /* A fresh single-threaded child owns its handle; die immediately after
   * the successful requeue terminal returns. */
  fluent::channel child;
  if (fluent::channel::try_connect(name,
                                   make_config(kDefaultSlots, kSmallSlotBytes),
                                   child) != shm::status::ok) {
    _exit(kChildConnectFailed);
  }
  const fluent::drain_result requeued =
      child.consume().take(1).try_for_each_disposition(
          [&](fluent::disposition_borrow &) {
            return fluent::disposition::requeue;
          });
  const bool succeeded = requeued.status == fluent::drain_status::requeued &&
                         requeued.requeues == 1;
  _exit(succeeded ? 0 : kChildFailed);
}

void check_requeue_after_crash(shm::channel &producer) {
  /* The completed requeue survives the owner's death: second then first. */
  mpmc::shm::message message;
  const shm::status first = producer.try_recv(message);
  const bool first_is_second =
      first == shm::status::ok &&
      std::string(message.begin(), message.end()) == "second";
  const shm::status first_release =
      first == shm::status::ok ? message.release() : shm::status::invalid;
  const shm::status second = producer.try_recv(message);
  const bool second_is_first =
      second == shm::status::ok &&
      std::string(message.begin(), message.end()) == "first";
  const shm::status second_release =
      second == shm::status::ok ? message.release() : shm::status::invalid;
  const shm::status third = producer.try_recv(message);

  CHECK_STATUS(first, shm::status::ok);
  CHECK(first_is_second);
  CHECK_STATUS(first_release, shm::status::ok);
  CHECK_STATUS(second, shm::status::ok);
  CHECK(second_is_first);
  CHECK_STATUS(second_release, shm::status::ok);
  CHECK_STATUS(third, shm::status::empty);
}

void test_disposition_requeue_crash_after_success() {
  const std::string name = make_name("disposition-crash");
  shm::channel producer =
      shm::channel::connect(name, make_config(kDefaultSlots, kSmallSlotBytes));
  send_text(producer, "first");
  send_text(producer, "second");

  const pid_t pid = spawn_requeue_crash_child(name);
  expect_child_success(pid);
  check_requeue_after_crash(producer);
  cleanup(name);
}

void test_generation_fenced_remove_and_backend() {
  const std::string name = make_name("generation");
  fluent::nonce old_generation;
  shm::status removed = shm::status::invalid;
  {
    const fluent::channel channel = fluent::channel::connect(
        name, make_config(kDefaultSlots, kSmallSlotBytes));
    old_generation = channel.generation();
    removed = fluent::channel::remove_if_generation(name, old_generation);
  }
  bool generation_changed = false;
  shm::status stale_remove = shm::status::invalid;
  shm::status replacement_remove = shm::status::invalid;
  {
    const fluent::channel replacement = fluent::channel::connect(
        name, make_config(kDefaultSlots, kSmallSlotBytes));
    const fluent::nonce new_generation = replacement.generation();
    generation_changed = new_generation != old_generation;
    stale_remove = fluent::channel::remove_if_generation(name, old_generation);
    replacement_remove =
        fluent::channel::remove_if_generation(name, new_generation);
  }
  const shm::status missing =
      fluent::channel::remove_if_generation(name, old_generation);
  const shm::status invalid =
      fluent::channel::remove_if_generation("", old_generation);
  const fluent::atomic_backend backend = fluent::atomic_backend_class();
  const auto native_backend = mpmc_shm_atomic_backend_class();

  CHECK_STATUS(removed, shm::status::ok);
  CHECK(generation_changed);
  CHECK_STATUS(stale_remove, shm::status::mismatch);
  CHECK_STATUS(replacement_remove, shm::status::ok);
  CHECK_STATUS(missing, shm::status::not_found);
  CHECK_STATUS(invalid, shm::status::invalid_name);
  CHECK(backend != fluent::atomic_backend::unavailable);
  CHECK(static_cast<int>(backend) == static_cast<int>(native_backend));
  cleanup(name);
}

/* ------------------------------------------------------------------------- */
/* Callback exceptions                                                       */
/* ------------------------------------------------------------------------- */

void check_borrow_throw(const fluent::channel &channel) {
  bool caught = false;
  try {
    (void)channel.consume()
        .take(kTakeMessages)
        .for_each_borrowed([&](fluent::borrow_ref &) -> fluent::flow {
          throw std::runtime_error("action failed");
        });
  } catch (const std::runtime_error &e) {
    caught = std::string(e.what()) == "action failed";
  }
  CHECK(caught);
}

void check_borrow_throw_frees_slot(shm::channel &producer,
                                   const fluent::channel &channel) {
  /* The failed message was released: one free slot remains. */
  send_text(producer, "c");
  const shm::status full = producer.try_send("d", 1);

  std::string seen;
  const fluent::drain_result result =
      channel.consume()
          .attempt_budget(10)
          .take(kTakeMessages)
          .try_for_each_borrowed([&](fluent::borrow_ref &borrow) {
            seen += text_of(borrow);
            return fluent::flow::next;
          });

  CHECK_STATUS(full, shm::status::no_buffer);
  CHECK(result.status == fluent::drain_status::empty);
  CHECK(result.receives == 2);
  CHECK(result.matches == 2);
  CHECK(seen == "bc");
}

void check_pin_throw(shm::channel &producer, const fluent::channel &channel) {
  /* A pin followed by an exception transfers ownership to the local pinned
   * handle; its destructor releases and the terminal must not
   * double-release. */
  send_text(producer, "pin-throw");
  bool pin_caught = false;
  try {
    (void)channel.consume().take(1).for_each_borrowed(
        [&](fluent::borrow_ref &borrow) -> fluent::flow {
          const std::optional<fluent::pinned_borrow> pinned =
              std::move(borrow).pin();
          CHECK(pinned.has_value());
          throw std::runtime_error("after pin");
        });
  } catch (const std::runtime_error &e) {
    pin_caught = std::string(e.what()) == "after pin";
  }
  const std::uint64_t outstanding = channel.outstanding();
  send_text(producer, "after-pin-throw");

  std::string after;
  const fluent::drain_result after_result =
      channel.consume().take(1).try_for_each_borrowed(
          [&](fluent::borrow_ref &borrow) {
            after = text_of(borrow);
            return fluent::flow::next;
          });

  CHECK(pin_caught);
  CHECK(outstanding == 0);
  CHECK(after_result.status == fluent::drain_status::completed);
  CHECK(after == "after-pin-throw");
}

void test_callback_exception_releases() {
  const std::string name = make_name("throw");
  {
    shm::channel producer =
        shm::channel::connect(name, make_config(kTwoSlots, kTinySlotBytes));
    const fluent::channel channel =
        fluent::channel::connect(name, make_config(kTwoSlots, kTinySlotBytes));

    send_text(producer, "a");
    send_text(producer, "b");

    check_borrow_throw(channel);
    check_borrow_throw_frees_slot(producer, channel);
    check_pin_throw(producer, channel);
  }
  cleanup(name);
}

/* ------------------------------------------------------------------------- */
/* Pinning and retention                                                     */
/* ------------------------------------------------------------------------- */

struct reentrant_visit_state {
  std::uint64_t visited = 0;
  bool pin_inside_visit = false;
  bool pin_after_visit = false;
  std::optional<fluent::pinned_borrow> held;
};

void visit_and_pin(fluent::borrow_ref &borrow, reentrant_visit_state &state) {
  borrow.for_each_byte([&](std::byte value) {
    state.visited += std::to_integer<std::uint64_t>(value);
    /* A visitor cannot dispose the slot underneath the loop. */
    state.pin_inside_visit =
        std::move(borrow).pin().has_value() || state.pin_inside_visit;
  });
  state.held = std::move(borrow).pin();
  state.pin_after_visit = state.held.has_value();
}

void verify_held_pin_release(reentrant_visit_state &state,
                             const fluent::channel &channel) {
  if (!state.held.has_value()) {
    return;
  }
  const std::uint64_t held_outstanding = channel.outstanding();
  const shm::status released = state.held->release();
  const std::uint64_t released_outstanding = channel.outstanding();

  CHECK(held_outstanding == 1);
  CHECK_STATUS(released, shm::status::ok);
  CHECK(released_outstanding == 0);
}

void verify_reentrant_visit(const fluent::drain_result &result,
                            reentrant_visit_state &state,
                            const fluent::channel &channel) {
  CHECK(result.status == fluent::drain_status::completed);
  CHECK(result.receives == 1);
  CHECK(result.releases == 0);
  CHECK(result.transfers == 1);
  CHECK(state.visited == 0x61 + 0x62 + 0x63);
  CHECK(!state.pin_inside_visit);
  CHECK(state.pin_after_visit);

  verify_held_pin_release(state, channel);
}

void test_for_each_byte_reentrant_pin() {
  const std::string name = make_name("visit-pin");
  {
    shm::channel producer = shm::channel::connect(
        name, make_config(kDefaultSlots, kSmallSlotBytes));
    const fluent::channel channel = fluent::channel::connect(
        name, make_config(kDefaultSlots, kSmallSlotBytes));
    send_text(producer, "abc");

    reentrant_visit_state state;
    const fluent::drain_result result =
        channel.consume().take(1).try_for_each_borrowed(
            [&](fluent::borrow_ref &borrow) {
              visit_and_pin(borrow, state);
              return fluent::flow::next;
            });

    verify_reentrant_visit(result, state, channel);
  }
  cleanup(name);
}

void test_for_each_byte_visitor_throw() {
  const std::string name = make_name("visit-throw");
  {
    shm::channel producer = shm::channel::connect(
        name, make_config(kDefaultSlots, kSmallSlotBytes));
    const fluent::channel channel = fluent::channel::connect(
        name, make_config(kDefaultSlots, kSmallSlotBytes));
    send_text(producer, "throw");

    bool caught = false;
    try {
      (void)channel.consume().take(1).try_for_each_borrowed(
          [&](fluent::borrow_ref &borrow) {
            std::uint64_t seen = 0;
            borrow.for_each_byte([&](const std::byte &value) {
              (void)value;
              ++seen;
              if (seen == 2) {
                throw std::runtime_error("visitor");
              }
            });
            return fluent::flow::next;
          });
    } catch (const std::runtime_error &) {
      caught = true;
    }
    const std::uint64_t first_recycle_failures = channel.recycle_failures();

    send_text(producer, "again");
    const fluent::drain_result result =
        channel.consume().take(1).try_for_each_borrowed(
            [&](fluent::borrow_ref &borrow) {
              CHECK(text_of(borrow) == "again");
              return fluent::flow::next;
            });
    const std::uint64_t second_recycle_failures = channel.recycle_failures();

    CHECK(caught);
    CHECK(first_recycle_failures == 0);
    CHECK(result.status == fluent::drain_status::completed);
    CHECK(result.receives == 1);
    CHECK(second_recycle_failures == 0);
  }
  cleanup(name);
}

void verify_moved_from_borrow(fluent::borrow_ref &borrow) {
  /* After the transfer the borrow is invalid and reads fail. */
  // NOLINTNEXTLINE(bugprone-use-after-move, hicpp-invalid-access-moved): documented moved-from state
  const bool empty = borrow.empty();
  bool hash_threw = false;
  try {
    (void)borrow.hash();
  } catch (const std::logic_error &) {
    hash_threw = true;
  }
  bool find_threw = false;
  try {
    (void)borrow.find(std::byte{0});
  } catch (const std::logic_error &) {
    find_threw = true;
  }

  CHECK(empty);
  CHECK(hash_threw);
  CHECK(find_threw);
}

void verify_borrow_no_second_pin(fluent::borrow_ref &borrow) {
  const std::optional<fluent::pinned_borrow> second = std::move(borrow).pin();
  const bool has_second = second.has_value();

  bool threw = false;
  try {
    // NOLINTNEXTLINE(bugprone-use-after-move, hicpp-invalid-access-moved): documented moved-from state
    (void)borrow.at(0);
  } catch (const std::logic_error &) {
    threw = true;
  }

  CHECK(!has_second);
  CHECK(threw);
}

void retain_pin(fluent::borrow_ref &borrow,
                std::optional<fluent::pinned_borrow> &held,
                std::uint64_t &matches) {
  ++matches;
  std::optional<fluent::pinned_borrow> pinned = std::move(borrow).pin();
  CHECK(pinned.has_value());
  if (pinned.has_value()) {
    held = std::move(*pinned);
  }
  verify_moved_from_borrow(borrow);
  verify_borrow_no_second_pin(borrow);
}

void verify_retain_result(const fluent::drain_result &result,
                          std::uint64_t matches) {
  CHECK(result.status == fluent::drain_status::completed);
  CHECK(result.attempts == 1);
  CHECK(result.receives == 1);
  CHECK(result.matches == 1);
  CHECK(result.releases == 0);
  CHECK(result.transfers == 1);
  CHECK(matches == 1);
}

void verify_held_pin_contents(std::optional<fluent::pinned_borrow> &held,
                              const fluent::channel &channel) {
  CHECK(held.has_value());
  CHECK(channel.outstanding() == 1);
  CHECK(held->valid());
  CHECK(held->size() == 3);
  CHECK(held->at(0) == std::byte{0x70});
  CHECK((*held)[1] == std::byte{0x69});
  CHECK(held->hash() == fnv1a(std::span<const std::byte>(bytes_of("pin"))));
  CHECK(held->crc32() ==
        crc32_ref(std::span<const std::byte>(bytes_of("pin"))));
}

void move_retained_pin(std::optional<fluent::pinned_borrow> &held,
                       std::optional<fluent::pinned_borrow> &moved,
                       const fluent::channel &channel) {
  /* Moving the pinned handle does not change the retained count. */
  moved = std::move(held);
  const bool moved_has_value = moved.has_value();
  if (!moved_has_value) {
    CHECK(moved_has_value);
    return;
  }
  const bool moved_valid = moved->valid();
  // NOLINTNEXTLINE(bugprone-use-after-move, hicpp-invalid-access-moved, bugprone-unchecked-optional-access, clang-analyzer-cplusplus.Move): documented moved-from state
  const bool held_valid = held->valid();
  const std::uint64_t outstanding = channel.outstanding();
  const shm::status stale_release = held->release();

  CHECK(moved_valid);
  CHECK(!held_valid);
  CHECK(outstanding == 1);
  CHECK_STATUS(stale_release, shm::status::invalid);
}

void release_moved_pin(std::optional<fluent::pinned_borrow> &moved,
                       const fluent::channel &channel) {
  if (!moved.has_value()) {
    return;
  }
  const shm::status released = moved->release();
  const bool valid = moved->valid();
  const std::uint64_t outstanding = channel.outstanding();
  const bool empty = moved->empty();
  const shm::status released_again = moved->release();

  CHECK_STATUS(released, shm::status::ok);
  CHECK(!valid);
  CHECK(outstanding == 0);
  CHECK(empty);
  CHECK_STATUS(released_again, shm::status::invalid);
}

void check_pin_slot_reuse(shm::channel &producer,
                          const fluent::channel &channel) {
  /* The slot is back on the free queue and no released slot is read. */
  send_text(producer, "next");
  std::string next;
  const fluent::drain_result tail =
      channel.consume().take(1).try_for_each_borrowed(
          [&](fluent::borrow_ref &borrow) {
            next = text_of(borrow);
            return fluent::flow::next;
          });
  CHECK(tail.status == fluent::drain_status::completed);
  CHECK(next == "next");
  CHECK(channel.outstanding() == 0);
}

void test_pin_retain_release() {
  const std::string name = make_name("pin");
  {
    shm::channel producer = shm::channel::connect(
        name, make_config(kDefaultSlots, kSmallSlotBytes));
    const fluent::channel channel = fluent::channel::connect(
        name, make_config(kDefaultSlots, kSmallSlotBytes));
    CHECK(channel.outstanding() == 0);

    send_text(producer, "pin");

    std::optional<fluent::pinned_borrow> held;
    std::uint64_t matches = 0;
    const fluent::drain_result result =
        channel.consume().take(1).for_each_borrowed(
            [&](fluent::borrow_ref &borrow) {
              retain_pin(borrow, held, matches);
              return fluent::flow::next;
            });

    verify_retain_result(result, matches);
    verify_held_pin_contents(held, channel);

    std::optional<fluent::pinned_borrow> moved;
    move_retained_pin(held, moved, channel);
    release_moved_pin(moved, channel);
    check_pin_slot_reuse(producer, channel);
  }
  cleanup(name);
}

struct pinned_pair {
  std::optional<fluent::pinned_borrow> first;
  std::optional<fluent::pinned_borrow> second;
};

void capture_pin(fluent::borrow_ref &borrow, pinned_pair &pins, int &index) {
  std::optional<fluent::pinned_borrow> pinned = std::move(borrow).pin();
  CHECK(pinned.has_value());
  if (!pinned.has_value()) {
    return;
  }
  if (index == 0) {
    pins.first = std::move(*pinned);
  } else {
    pins.second = std::move(*pinned);
  }
  ++index;
}

void verify_captured_contents(const pinned_pair &pins);

void verify_captured_pins(const fluent::drain_result &result, pinned_pair &pins,
                          const fluent::channel &channel) {
  CHECK(result.status == fluent::drain_status::completed);
  CHECK(result.transfers == 2);
  CHECK(result.releases == 0);
  CHECK(channel.outstanding() == 2);
  if (!pins.first.has_value() || !pins.second.has_value()) {
    return;
  }
  verify_captured_contents(pins);
}

void verify_captured_contents(const pinned_pair &pins) {
  if (!pins.first.has_value() || !pins.second.has_value()) {
    return;
  }
  CHECK(pins.first->valid());
  CHECK(pins.second->valid());
  CHECK(text_of(*pins.first) == "one");
  CHECK(text_of(*pins.second) == "two");
}

void move_assign_retained(pinned_pair &pins, const fluent::channel &channel) {
  if (!pins.first.has_value() || !pins.second.has_value()) {
    return;
  }
  *pins.first = std::move(*pins.second);
  const std::uint64_t moved_outstanding = channel.outstanding();
  const bool first_valid = pins.first->valid();
  const bool second_valid = pins.second->valid();
  const bool first_is_two = text_of(*pins.first) == "two";

  pins.first.reset();
  const std::uint64_t reset_outstanding = channel.outstanding();

  CHECK(moved_outstanding == 1);
  CHECK(first_valid);
  CHECK(!second_valid);
  CHECK(first_is_two);
  CHECK(reset_outstanding == 0);
}

void check_temporary_pin(shm::channel &producer,
                         const fluent::channel &channel) {
  send_text(producer, "three");
  std::uint64_t transfers = 0;
  std::uint64_t held_outstanding = 0;
  {
    std::optional<fluent::pinned_borrow> temporary;
    const fluent::drain_result pinned =
        channel.consume().take(1).for_each_borrowed(
            [&](fluent::borrow_ref &borrow) {
              temporary = std::move(borrow).pin();
              return fluent::flow::next;
            });
    transfers = pinned.transfers;
    held_outstanding = channel.outstanding();
  }
  const std::uint64_t released_outstanding = channel.outstanding();
  send_text(producer, "four");

  CHECK(transfers == 1);
  CHECK(held_outstanding == 1);
  CHECK(released_outstanding == 0);
}

void test_pin_move_assignment_and_destructor() {
  const std::string name = make_name("pin-move");
  {
    shm::channel producer = shm::channel::connect(
        name, make_config(kDefaultSlots, kSmallSlotBytes));
    const fluent::channel channel = fluent::channel::connect(
        name, make_config(kDefaultSlots, kSmallSlotBytes));

    send_text(producer, "one");
    send_text(producer, "two");

    pinned_pair pins;
    int index = 0;
    const fluent::drain_result result =
        channel.consume().take(2).for_each_borrowed(
            [&](fluent::borrow_ref &borrow) {
              capture_pin(borrow, pins, index);
              return fluent::flow::next;
            });
    verify_captured_pins(result, pins, channel);
    if (!pins.first.has_value() || !pins.second.has_value()) {
      cleanup(name);
      return;
    }
    move_assign_retained(pins, channel);
    check_temporary_pin(producer, channel);
  }
  cleanup(name);
}

void capture_two_pins(fluent::borrow_ref &borrow, pinned_pair &pins) {
  std::optional<fluent::pinned_borrow> pinned = std::move(borrow).pin();
  CHECK(pinned.has_value());
  if (!pinned.has_value()) {
    return;
  }
  if (!pins.first.has_value()) {
    pins.first = std::move(*pinned);
  } else {
    pins.second = std::move(*pinned);
  }
}

void verify_cross_thread_pins(const fluent::drain_result &result,
                              const pinned_pair &pins,
                              const fluent::channel &channel) {
  CHECK(result.transfers == 2);
  CHECK(pins.first.has_value());
  CHECK(pins.second.has_value());
  CHECK(channel.outstanding() == 2);
}

void release_across_threads(pinned_pair &pins, const fluent::channel &channel,
                            shm::channel &producer) {
  if (!pins.first.has_value() || !pins.second.has_value()) {
    return;
  }
  shm::status released = shm::status::invalid;
  std::thread worker([first = std::move(*pins.first),
                      second = std::move(*pins.second), &released]() mutable {
    /* Explicit cross-thread release. */
    released = first.release();
    /* Cross-thread destruction of a still-valid pinned handle. */
    (void)second;
  });
  worker.join();
  send_text(producer, "thread-3");

  CHECK_STATUS(released, shm::status::ok);
  CHECK(channel.outstanding() == 0);
  CHECK(!pins.first->valid());
  CHECK(!pins.second->valid());
}

void test_pinned_cross_thread_release() {
  const std::string name = make_name("pin-thread");
  {
    shm::channel producer = shm::channel::connect(
        name, make_config(kDefaultSlots, kSmallSlotBytes));
    const fluent::channel channel = fluent::channel::connect(
        name, make_config(kDefaultSlots, kSmallSlotBytes));

    send_text(producer, "thread-1");
    send_text(producer, "thread-2");

    pinned_pair pins;
    const fluent::drain_result result =
        channel.consume().take(2).for_each_borrowed(
            [&](fluent::borrow_ref &borrow) {
              capture_two_pins(borrow, pins);
              return fluent::flow::next;
            });
    verify_cross_thread_pins(result, pins, channel);
    if (!pins.first.has_value() || !pins.second.has_value()) {
      cleanup(name);
      return;
    }
    release_across_threads(pins, channel, producer);
  }
  cleanup(name);
}

void test_pinned_outlives_channel() {
  const std::string name = make_name("pin-outlive");
  std::optional<fluent::pinned_borrow> survivor;
  std::uint64_t transfers = 0;
  bool pinned_has_value = false;
  bool pinned_valid = false;
  {
    shm::channel producer = shm::channel::connect(
        name, make_config(kDefaultSlots, kSmallSlotBytes));
    const fluent::channel channel = fluent::channel::connect(
        name, make_config(kDefaultSlots, kSmallSlotBytes));
    send_text(producer, "outlive");

    const fluent::drain_result result =
        channel.consume().take(1).for_each_borrowed(
            [&](fluent::borrow_ref &borrow) {
              survivor = std::move(borrow).pin();
              return fluent::flow::next;
            });
    transfers = result.transfers;
    pinned_has_value = survivor.has_value();
    pinned_valid = pinned_has_value && survivor->valid();
  } /* the channel object and producer are gone; the state stays alive */

  const bool survivor_has_value = survivor.has_value();
  const bool survivor_valid = survivor_has_value && survivor->valid();
  const std::size_t survivor_size = survivor_valid ? survivor->size() : 0;
  const std::string survivor_text = survivor_valid ? text_of(*survivor) : "";
  const shm::status released =
      survivor_has_value ? survivor->release() : shm::status::invalid;
  survivor.reset();
  cleanup(name);

  CHECK(transfers == 1);
  CHECK(pinned_has_value);
  CHECK(pinned_valid);
  CHECK(survivor_has_value);
  CHECK(survivor_valid);
  CHECK(survivor_size == 7);
  CHECK(survivor_text == "outlive");
  CHECK_STATUS(released, shm::status::ok);
}

void test_recipe_outlives_channel() {
  const std::string name = make_name("recipe-outlive");
  std::optional<fluent::recipe> lazy;
  {
    shm::channel producer = shm::channel::connect(
        name, make_config(kDefaultSlots, kSmallSlotBytes));
    const fluent::channel channel = fluent::channel::connect(
        name, make_config(kDefaultSlots, kSmallSlotBytes));
    send_text(producer, "lazy");
    lazy = channel.consume().take(1);
    CHECK(lazy->valid());
  }

  std::string seen;
  const fluent::drain_result result =
      lazy->try_for_each_borrowed([&](fluent::borrow_ref &borrow) {
        seen = text_of(borrow);
        return fluent::flow::next;
      });
  CHECK(result.status == fluent::drain_status::completed);
  CHECK(result.receives == 1);
  CHECK(seen == "lazy");
  lazy.reset();
  cleanup(name);
}

/* ------------------------------------------------------------------------- */
/* Compare across two live views                                             */
/* ------------------------------------------------------------------------- */

struct comparison {
  std::string_view left;
  std::string_view right;
  int expected_sign;
};

void check_ordering(const fluent::borrow_ref &left,
                    const fluent::borrow_ref &right, int expected_sign) {
  const std::strong_ordering order = left.compare(right);
  if (expected_sign < 0) {
    CHECK(order == std::strong_ordering::less);
  } else if (expected_sign > 0) {
    CHECK(order == std::strong_ordering::greater);
  } else {
    CHECK(order == std::strong_ordering::equal);
  }
}

void compare_against(const fluent::channel &channel_b,
                     const fluent::borrow_ref &left, int expected_sign) {
  const fluent::drain_result inner =
      channel_b.consume().take(1).for_each_borrowed(
          [&](fluent::borrow_ref &right_borrow) {
            check_ordering(left, right_borrow, expected_sign);
            return fluent::flow::next;
          });
  CHECK(inner.status == fluent::drain_status::completed);
}

void compare_pair(shm::channel &producer_a, shm::channel &producer_b,
                  const fluent::channel &channel_a,
                  const fluent::channel &channel_b, const comparison &pair) {
  send_text(producer_a, pair.left);
  send_text(producer_b, pair.right);
  const fluent::drain_result outer =
      channel_a.consume().take(1).for_each_borrowed(
          [&](fluent::borrow_ref &left_borrow) {
            compare_against(channel_b, left_borrow, pair.expected_sign);
            return fluent::flow::next;
          });
  CHECK(outer.status == fluent::drain_status::completed);
}

void check_pinned_compare(shm::channel &producer_a, shm::channel &producer_b,
                          const fluent::channel &channel_a,
                          const fluent::channel &channel_b) {
  /* A pinned handle can compare against a live borrow. */
  send_text(producer_a, "pin-compare");
  std::optional<fluent::pinned_borrow> pinned;
  const fluent::drain_result pinned_result =
      channel_a.consume().take(1).for_each_borrowed(
          [&](fluent::borrow_ref &borrow) {
            pinned = std::move(borrow).pin();
            return fluent::flow::next;
          });
  const bool pinned_valid = pinned.has_value();
  bool equal = false;
  send_text(producer_b, "pin-compare");
  const fluent::drain_result compare_result =
      channel_b.consume().take(1).for_each_borrowed(
          [&](fluent::borrow_ref &borrow) {
            equal = pinned_valid &&
                    pinned->compare(borrow) == std::strong_ordering::equal;
            return fluent::flow::next;
          });
  const shm::status released =
      pinned_valid ? pinned->release() : shm::status::invalid;

  CHECK(pinned_result.transfers == 1);
  CHECK(pinned_valid);
  CHECK(equal);
  CHECK(compare_result.status == fluent::drain_status::completed);
  CHECK_STATUS(released, shm::status::ok);
}

void test_compare() {
  const std::string name_a = make_name("compare-a");
  const std::string name_b = make_name("compare-b");
  {
    shm::channel producer_a =
        shm::channel::connect(name_a, make_config(kLargeSlots, kTinySlotBytes));
    shm::channel producer_b =
        shm::channel::connect(name_b, make_config(kLargeSlots, kTinySlotBytes));
    const fluent::channel channel_a = fluent::channel::connect(
        name_a, make_config(kLargeSlots, kTinySlotBytes));
    const fluent::channel channel_b = fluent::channel::connect(
        name_b, make_config(kLargeSlots, kTinySlotBytes));

    compare_pair(producer_a, producer_b, channel_a, channel_b,
                 {"abc", "abc", 0});
    compare_pair(producer_a, producer_b, channel_a, channel_b,
                 {"abc", "abd", -1});
    compare_pair(producer_a, producer_b, channel_a, channel_b,
                 {"abcd", "abc", 1});
    check_pinned_compare(producer_a, producer_b, channel_a, channel_b);
  }
  cleanup(name_a);
  cleanup(name_b);
}

/* ------------------------------------------------------------------------- */
/* Removed and forked                                                        */
/* ------------------------------------------------------------------------- */

void test_removed() {
  const std::string name = make_name("removed");
  {
    shm::channel producer =
        shm::channel::connect(name, make_config(kDefaultSlots, kTinySlotBytes));
    const fluent::channel channel = fluent::channel::connect(
        name, make_config(kDefaultSlots, kTinySlotBytes));
    send_text(producer, "kept");

    const shm::status removed = shm::channel::remove(name);
    const shm::status late = producer.try_send("late", 4);

    std::string seen;
    const fluent::drain_result result = channel.consume().try_for_each_borrowed(
        [&](fluent::borrow_ref &borrow) {
          seen = text_of(borrow);
          return fluent::flow::next;
        });

    CHECK_STATUS(removed, shm::status::ok);
    CHECK_STATUS(late, shm::status::removed);
    CHECK(result.status == fluent::drain_status::removed);
    CHECK(result.attempts == 2);
    CHECK(result.receives == 1);
    CHECK(result.matches == 1);
    CHECK(result.releases == 1);
    CHECK(seen == "kept");
  }
  cleanup(name);
}

auto fork_child_is_closed(pinned_pair &pins, fluent::channel &channel,
                          const std::string &name,
                          const volatile std::uint64_t *epoch,
                          std::uint64_t parent_epoch) -> bool {
  /* Inherited pinned handles and channels fail closed; do not run the
   * parent's destructors in the child. */
  if (!pins.first.has_value() || !pins.second.has_value()) {
    return false;
  }
  const shm::status released = pins.first->release();
  {
    /* The destructor of an inherited, forked pinned handle must not
     * abort or recycle across the fork. */
    const std::optional<fluent::pinned_borrow> local = std::move(pins.second);
    (void)local;
  }
  const fluent::drain_result child_result =
      channel.consume().try_for_each_borrowed(
          [](fluent::borrow_ref &) { return fluent::flow::next; });
  const shm::status try_status = fluent::channel::try_connect(
      name, make_config(kDefaultSlots, kTinySlotBytes), channel);
  /* A single-threaded child may close the inherited handle and reconnect;
   * try_connect replaces a forked `out` on success. */
  const bool epoch_changed = epoch != nullptr && *epoch == parent_epoch + 1;
  return released == shm::status::forked &&
         child_result.status == fluent::drain_status::forked &&
         try_status == shm::status::ok && channel.valid() && epoch_changed;
}

void verify_forked_handles(const pinned_pair &pins,
                           const fluent::channel &channel);

void verify_forked_borrows(const fluent::drain_result &result,
                           const pinned_pair &pins,
                           const fluent::channel &channel) {
  CHECK(result.transfers == 2);
  CHECK(result.releases == 0);
  CHECK(pins.first.has_value());
  CHECK(pins.second.has_value());
  if (pins.first.has_value() && pins.second.has_value()) {
    verify_forked_handles(pins, channel);
  }
}

void verify_forked_handles(const pinned_pair &pins,
                           const fluent::channel &channel) {
  if (!pins.first.has_value() || !pins.second.has_value()) {
    return;
  }
  CHECK(pins.first->valid());
  CHECK(pins.second->valid());
  CHECK(channel.outstanding() == 2);
}

void release_parent_pins(pid_t pid, pinned_pair &pins,
                         const fluent::channel &channel) {
  expect_child_success(pid);
  CHECK(pins.first.has_value());
  CHECK(pins.second.has_value());
  if (!pins.first.has_value() || !pins.second.has_value()) {
    return;
  }
  const bool first_valid = pins.first->valid();
  const bool second_valid = pins.second->valid();
  const shm::status first_release = pins.first->release();
  const shm::status second_release = pins.second->release();
  const std::uint64_t outstanding = channel.outstanding();

  CHECK(first_valid);
  CHECK(second_valid);
  CHECK_STATUS(first_release, shm::status::ok);
  CHECK_STATUS(second_release, shm::status::ok);
  CHECK(outstanding == 0);
}

void test_forked_fails_closed() {
  const std::string name = make_name("fork");
  shm::channel producer =
      shm::channel::connect(name, make_config(kDefaultSlots, kTinySlotBytes));
  fluent::channel channel = fluent::channel::connect(
      name, make_config(kDefaultSlots, kTinySlotBytes));
  send_text(producer, "fork-1");
  send_text(producer, "fork-2");

  pinned_pair pins;
  int index = 0;
  const fluent::drain_result result =
      channel.consume().take(2).for_each_borrowed(
          [&](fluent::borrow_ref &borrow) {
            capture_pin(borrow, pins, index);
            return fluent::flow::next;
          });
  verify_forked_borrows(result, pins, channel);
  if (!pins.first.has_value() || !pins.second.has_value()) {
    cleanup(name);
    return;
  }

  const volatile std::uint64_t *epoch = mpmc_shm_fork_epoch();
  const bool epoch_present = epoch != nullptr;
  const std::uint64_t parent_epoch = epoch != nullptr ? *epoch : 0;

  const pid_t pid = fork();
  if (pid == 0) {
    _exit(fork_child_is_closed(pins, channel, name, epoch, parent_epoch) ? 0
                                                                         : 1);
  }

  release_parent_pins(pid, pins, channel);
  pins.first.reset();
  pins.second.reset();
  cleanup(name);
  CHECK(epoch_present);
}

/* ------------------------------------------------------------------------- */
/* Terminal snapshot and conjunctions                                        */
/* ------------------------------------------------------------------------- */

void test_recipe_snapshot_survives_reset() {
  const std::string name = make_name("snapshot");
  {
    shm::channel producer =
        shm::channel::connect(name, make_config(kDefaultSlots, kTinySlotBytes));
    const fluent::channel channel = fluent::channel::connect(
        name, make_config(kDefaultSlots, kTinySlotBytes));
    send_text(producer, "one");

    std::optional<fluent::recipe> recipe = channel.consume().take(1);
    std::string seen;
    const fluent::drain_result result =
        recipe->for_each_borrowed([&](fluent::borrow_ref &borrow) {
          seen = text_of(borrow);
          recipe.reset();
          return fluent::flow::next;
        });

    /* The original handle recycled the slot. */
    for (int i = 0; i < 4; ++i) {
      send_text(producer, "fill");
    }

    CHECK(!recipe.has_value());
    CHECK(result.status == fluent::drain_status::completed);
    CHECK(result.releases == 1);
    CHECK(seen == "one");
  }
  cleanup(name);
}

void test_recipe_rebind_does_not_change_handle() {
  const std::string name_a = make_name("rebind-a");
  const std::string name_b = make_name("rebind-b");
  {
    shm::channel producer_a =
        shm::channel::connect(name_a, make_config(kTwoSlots, kTinySlotBytes));
    shm::channel producer_b =
        shm::channel::connect(name_b, make_config(kTwoSlots, kTinySlotBytes));
    const fluent::channel channel_a = fluent::channel::connect(
        name_a, make_config(kTwoSlots, kTinySlotBytes));
    const fluent::channel channel_b = fluent::channel::connect(
        name_b, make_config(kTwoSlots, kTinySlotBytes));
    send_text(producer_a, "a");
    send_text(producer_b, "b");

    std::optional<fluent::recipe> recipe = channel_a.consume().take(1);
    std::optional<fluent::recipe> replacement = channel_b.consume().take(1);
    std::string seen;
    const fluent::drain_result result =
        recipe->for_each_borrowed([&](fluent::borrow_ref &borrow) {
          seen = text_of(borrow);
          *recipe = std::move(*replacement);
          return fluent::flow::next;
        });

    /* A's slot must be back on A's free queue, not abandoned through B. */
    send_text(producer_a, "a2");
    send_text(producer_a, "a3");

    CHECK(result.status == fluent::drain_status::completed);
    CHECK(result.releases == 1);
    CHECK(seen == "a");
  }
  cleanup(name_a);
  cleanup(name_b);
}

void check_conjunction_length(const fluent::channel &channel) {
  std::string seen;
  const fluent::drain_result length =
      channel.consume()
          .keep_if_length_at_least(2)
          .keep_if_length_at_least(3)
          .take(1)
          .try_for_each_borrowed([&](fluent::borrow_ref &borrow) {
            seen = text_of(borrow);
            return fluent::flow::next;
          });
  CHECK(length.status == fluent::drain_status::completed);
  CHECK(seen == "abc");
}

void check_conjunction_prefix(const fluent::channel &channel) {
  std::string seen;
  const fluent::drain_result prefix =
      channel.consume()
          .keep_if_prefix(bytes_of("ab"))
          .keep_if_prefix(bytes_of("abc"))
          .take(1)
          .try_for_each_borrowed([&](fluent::borrow_ref &borrow) {
            seen = text_of(borrow);
            return fluent::flow::next;
          });
  CHECK(prefix.status == fluent::drain_status::completed);
  CHECK(seen == "abcd");
}

void check_conjunction_invalid(shm::channel &producer,
                               const fluent::channel &channel) {
  /* An impossible conjunction is rejected before any receive, so no
   * message is destroyed. */
  send_text(producer, "keep");
  const fluent::drain_result impossible =
      channel.consume()
          .keep_if_prefix(bytes_of("zz"))
          .keep_if_first_byte(std::byte{0x61})
          .try_for_each_borrowed([&](fluent::borrow_ref &borrow) {
            (void)borrow;
            return fluent::flow::next;
          });

  bool negative_threw = false;
  try {
    (void)channel.consume().keep_if_length_at_least(-1);
  } catch (const std::invalid_argument &) {
    negative_threw = true;
  }

  CHECK(impossible.status == fluent::drain_status::invalid);
  CHECK(impossible.attempts == 0);
  CHECK(impossible.receives == 0);
  CHECK(negative_threw);
}

void check_conjunction_tail(const fluent::channel &channel) {
  /* The queue is untouched by the invalid plans. */
  std::uint64_t drained = 0;
  const fluent::drain_result tail =
      channel.consume().try_for_each_borrowed([&](fluent::borrow_ref &) {
        ++drained;
        return fluent::flow::next;
      });
  CHECK(tail.status == fluent::drain_status::empty);
  CHECK(drained == 1);
}

void test_filter_conjunction_and_conflicts() {
  const std::string name = make_name("conjunction");
  {
    shm::channel producer =
        shm::channel::connect(name, make_config(kLargeSlots, kTinySlotBytes));
    const fluent::channel channel = fluent::channel::connect(
        name, make_config(kLargeSlots, kTinySlotBytes));
    send_text(producer, "a");
    send_text(producer, "ab");
    send_text(producer, "abc");
    send_text(producer, "abcd");

    check_conjunction_length(channel);
    check_conjunction_prefix(channel);
    check_conjunction_invalid(producer, channel);
    check_conjunction_tail(channel);
  }
  cleanup(name);
}

void test_stop_token_wakes_blocking_terminal() {
  const std::string name = make_name("stop-wake");
  {
    const shm::channel producer =
        shm::channel::connect(name, make_config(kTwoSlots, kTinySlotBytes));
    const fluent::channel channel =
        fluent::channel::connect(name, make_config(kTwoSlots, kTinySlotBytes));
    (void)producer;

    fluent::stop_source stop;
    std::thread stopper([&] {
      std::this_thread::sleep_for(kRetryDelay);
      stop.request_stop();
    });
    const fluent::drain_result result =
        channel.consume()
            .stop_token(stop.get_token())
            .take(kTakeMessages)
            .for_each_borrowed(
                [](fluent::borrow_ref &) { return fluent::flow::next; });
    stopper.join();
    CHECK(result.status == fluent::drain_status::stopped);
    CHECK(result.receives == 0);
  }
  cleanup(name);
}

void verify_typed_borrow(fluent::borrow_ref &borrow) {
  const auto little = borrow.load_le<std::uint32_t>(0);
  const auto big = borrow.load_be<std::uint32_t>(0);
  const auto half = borrow.load<std::uint16_t>(2);
  bool threw = false;
  try {
    (void)borrow.load<std::uint64_t>(0);
  } catch (const std::out_of_range &) {
    threw = true;
  }
  std::uint64_t visited = 0;
  borrow.for_each_byte([&](std::byte value) {
    visited += std::to_integer<std::uint64_t>(value);
  });

  CHECK(little == UINT32_C(0x04030201));
  CHECK(big == UINT32_C(0x01020304));
  // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <stdint.h> to UINT16_C
  CHECK(half == UINT16_C(0x0403));
  CHECK(threw);
  CHECK(visited == 10);
}

void test_typed_loads() {
  const std::string name = make_name("loads");
  {
    shm::channel producer =
        shm::channel::connect(name, make_config(kTwoSlots, kTinySlotBytes));
    const fluent::channel channel =
        fluent::channel::connect(name, make_config(kTwoSlots, kTinySlotBytes));
    const std::array<std::byte, 4> bytes = {std::byte{0x01}, std::byte{0x02},
                                            std::byte{0x03}, std::byte{0x04}};
    send_bytes(producer, bytes);

    const fluent::drain_result result =
        channel.consume().take(1).try_for_each_borrowed(
            [&](fluent::borrow_ref &borrow) {
              verify_typed_borrow(borrow);
              return fluent::flow::next;
            });
    CHECK(result.status == fluent::drain_status::completed);
  }
  cleanup(name);
}

/* ------------------------------------------------------------------------- */
/* Callback lvalue contract                                                  */
/* ------------------------------------------------------------------------- */

/* The public checks accept an action or visitor by lvalue, so a temporary
 * must be invoked as an lvalue.  A functor whose `&&` overload is deleted has
 * to compile, and a dual-overload functor must select the `&` overload on
 * every visit. */
struct lvalue_only_byte_visitor {
  std::uint64_t *visits = nullptr;

  void operator()(std::byte value) const & {
    (void)value;
    ++*visits;
  }
  void operator()(std::byte value) const && = delete;
};

struct lvalue_only_borrow_action {
  std::uint64_t *visits = nullptr;

  auto operator()(fluent::borrow_ref &borrow) const & -> fluent::flow {
    (void)borrow;
    ++*visits;
    return fluent::flow::next;
  }
  auto operator()(fluent::borrow_ref &borrow) const && -> fluent::flow = delete;
};

struct lvalue_only_disposition_action {
  std::uint64_t *visits = nullptr;
  std::uint64_t *bytes = nullptr;

  auto operator()(
      fluent::disposition_borrow &borrow) const & -> fluent::disposition {
    borrow.for_each_byte(lvalue_only_byte_visitor{bytes});
    ++*visits;
    return fluent::disposition::ack;
  }
  auto operator()(fluent::disposition_borrow &borrow)
      const && -> fluent::disposition = delete;
};

struct ref_qualified_byte_visitor {
  std::uint64_t *lvalue_visits = nullptr;
  std::uint64_t *rvalue_visits = nullptr;

  void operator()(std::byte value) const & {
    (void)value;
    ++*lvalue_visits;
  }
  void operator()(std::byte value) const && {
    (void)value;
    ++*rvalue_visits;
  }
};

struct ref_qualified_borrow_action {
  std::uint64_t *lvalue_visits = nullptr;
  std::uint64_t *rvalue_visits = nullptr;

  auto operator()(fluent::borrow_ref &borrow) const & -> fluent::flow {
    (void)borrow;
    ++*lvalue_visits;
    return fluent::flow::stop;
  }
  auto operator()(fluent::borrow_ref &borrow) const && -> fluent::flow {
    (void)borrow;
    ++*rvalue_visits;
    return fluent::flow::next;
  }
};

struct lvalue_only_send_callback {
  std::uint64_t *calls = nullptr;

  auto operator()(const std::uint8_t *buffer,
                  std::uint64_t capacity) const & -> std::uint64_t {
    (void)buffer;
    (void)capacity;
    ++*calls;
    return 0;
  }
  auto operator()(const std::uint8_t *buffer,
                  std::uint64_t capacity) const && -> std::uint64_t = delete;
};

/* The `&`-qualified overload is the only non-deleted call operator: the
 * deleted `&&` overload makes the functor unambiguously lvalue-only.  The
 * public entry points must name their temporary argument and invoke it as an
 * lvalue; these assertions fail the build if a callback is ever called as an
 * rvalue. */
static_assert(std::is_invocable_v<lvalue_only_byte_visitor &, std::byte>);
static_assert(!std::is_invocable_v<lvalue_only_byte_visitor &&, std::byte>);
static_assert(
    std::is_invocable_v<lvalue_only_borrow_action &, fluent::borrow_ref &>);
static_assert(
    !std::is_invocable_v<lvalue_only_borrow_action &&, fluent::borrow_ref &>);
static_assert(std::is_invocable_v<lvalue_only_disposition_action &,
                                  fluent::disposition_borrow &>);
static_assert(!std::is_invocable_v<lvalue_only_disposition_action &&,
                                   fluent::disposition_borrow &>);
static_assert(std::is_invocable_r_v<std::uint64_t, lvalue_only_send_callback &,
                                    const std::uint8_t *, std::uint64_t>);
static_assert(!std::is_invocable_v<lvalue_only_send_callback &&,
                                   const std::uint8_t *, std::uint64_t>);

void check_lvalue_only_callbacks(const fluent::channel &channel,
                                 shm::channel &producer) {
  std::uint64_t visits = 0;
  send_text(producer, "ab");
  const fluent::drain_result visit_result =
      channel.consume().take(1).try_for_each_borrowed(
          [&](fluent::borrow_ref &borrow) {
            borrow.for_each_byte(lvalue_only_byte_visitor{&visits});
            return fluent::flow::next;
          });

  std::uint64_t borrow_visits = 0;
  send_text(producer, "e");
  const fluent::drain_result borrow_result =
      channel.consume().take(1).try_for_each_borrowed(
          lvalue_only_borrow_action{&borrow_visits});

  std::uint64_t disposition_visits = 0;
  std::uint64_t disposition_bytes = 0;
  send_text(producer, "f");
  const fluent::drain_result disposition_result =
      channel.consume().take(1).try_for_each_disposition(
          lvalue_only_disposition_action{&disposition_visits,
                                         &disposition_bytes});

  CHECK(visit_result.status == fluent::drain_status::completed);
  CHECK(visits == 2);
  CHECK(borrow_result.status == fluent::drain_status::completed);
  CHECK(borrow_visits == 1);
  CHECK(disposition_result.status == fluent::drain_status::completed);
  CHECK(disposition_visits == 1);
  CHECK(disposition_bytes == 1);
}

void check_ref_qualified_callbacks(const fluent::channel &channel,
                                   shm::channel &producer) {
  std::uint64_t byte_lvalue_visits = 0;
  std::uint64_t byte_rvalue_visits = 0;
  send_text(producer, "cd");
  const fluent::drain_result qualified_visit =
      channel.consume().take(1).try_for_each_borrowed(
          [&](fluent::borrow_ref &borrow) {
            borrow.for_each_byte(ref_qualified_byte_visitor{
                &byte_lvalue_visits, &byte_rvalue_visits});
            return fluent::flow::next;
          });

  std::uint64_t action_lvalue_visits = 0;
  std::uint64_t action_rvalue_visits = 0;
  send_text(producer, "g");
  send_text(producer, "h");
  const fluent::drain_result qualified_action =
      channel.consume().take(2).try_for_each_borrowed(
          ref_qualified_borrow_action{&action_lvalue_visits,
                                      &action_rvalue_visits});

  std::uint64_t send_calls = 0;
  const shm::status sent =
      producer.send_with(lvalue_only_send_callback{&send_calls});

  CHECK(qualified_visit.status == fluent::drain_status::completed);
  CHECK(byte_lvalue_visits == 2);
  CHECK(byte_rvalue_visits == 0);
  CHECK(qualified_action.status == fluent::drain_status::stopped);
  CHECK(qualified_action.matches == 1);
  CHECK(action_lvalue_visits == 1);
  CHECK(action_rvalue_visits == 0);
  CHECK_STATUS(sent, shm::status::ok);
  CHECK(send_calls == 1);
}

void test_callback_lvalue_contract() {
  const std::string name = make_name("lvalue-callback");
  {
    shm::channel producer = shm::channel::connect(
        name, make_config(kDefaultSlots, kDefaultSlotBytes));
    const fluent::channel channel = fluent::channel::connect(
        name, make_config(kDefaultSlots, kDefaultSlotBytes));

    check_lvalue_only_callbacks(channel, producer);
    check_ref_qualified_callbacks(channel, producer);
  }
  cleanup(name);
}

} // namespace

/* ------------------------------------------------------------------------- */

auto main() -> int {
  run_test("invalid_channel_and_connection",
           test_invalid_channel_and_connection);
  run_test("filters_take_and_builtins", test_filters_take_and_builtins);
  run_test("empty_and_binary_payloads", test_empty_and_binary_payloads);
  run_test("empty_rejected_by_first_byte", test_empty_rejected_by_first_byte);
  run_test("length_range_and_prefix_lifetime",
           test_length_range_and_prefix_lifetime);
  run_test("attempt_budget_and_take_zero", test_attempt_budget_and_take_zero);
  run_test("try_default_bound", test_try_default_bound);
  run_test("blocking_budget", test_blocking_budget);
  run_test("stop", test_stop);
  run_test("disposition_ack_and_stop", test_disposition_ack_and_stop);
  run_test("disposition_requeue_order", test_disposition_requeue_order);
  run_test("disposition_take_requeue_and_timeout",
           test_disposition_take_requeue_and_timeout);
  run_test("timeout_deadline_saturation_arithmetic",
           test_timeout_deadline_saturation_arithmetic);
  run_test("disposition_exception_cleanup", test_disposition_exception_cleanup);
  run_test("disposition_invalid_enum_cleanup",
           test_disposition_invalid_enum_cleanup);
  run_test("disposition_requeue_failure_after_fork",
           test_disposition_requeue_failure_after_fork);
  run_test("disposition_requeue_crash_after_success",
           test_disposition_requeue_crash_after_success);
  run_test("generation_fenced_remove_and_backend",
           test_generation_fenced_remove_and_backend);
  run_test("callback_exception_releases", test_callback_exception_releases);
  run_test("for_each_byte_reentrant_pin", test_for_each_byte_reentrant_pin);
  run_test("for_each_byte_visitor_throw", test_for_each_byte_visitor_throw);
  run_test("pin_retain_release", test_pin_retain_release);
  run_test("pin_move_assignment_and_destructor",
           test_pin_move_assignment_and_destructor);
  run_test("forked_fails_closed", test_forked_fails_closed);
  run_test("pinned_cross_thread_release", test_pinned_cross_thread_release);
  run_test("recipe_snapshot_survives_reset",
           test_recipe_snapshot_survives_reset);
  run_test("recipe_rebind_does_not_change_handle",
           test_recipe_rebind_does_not_change_handle);
  run_test("filter_conjunction_and_conflicts",
           test_filter_conjunction_and_conflicts);
  run_test("stop_token_wakes_blocking_terminal",
           test_stop_token_wakes_blocking_terminal);
  run_test("typed_loads", test_typed_loads);
  run_test("callback_lvalue_contract", test_callback_lvalue_contract);
  run_test("pinned_outlives_channel", test_pinned_outlives_channel);
  run_test("recipe_outlives_channel", test_recipe_outlives_channel);
  run_test("compare", test_compare);
  run_test("removed", test_removed);

  if (test_counters::failures != 0) {
    write_text("{} fluent C++ failure(s)\n", test_counters::failures);
    return 1;
  }
  std::puts("shm_fluent_cpp: ok");
  return 0;
}
