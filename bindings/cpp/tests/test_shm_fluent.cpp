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
 * and the timeout/deadline probe tables, including the exhaustive `*_edges`
 * probes that mutate state between acts, assert after the final act.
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
#include <memory>
#include <new>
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

/*
 * Deterministic allocation-failure seam.  The fluent open path reports an
 * allocation failure as status::no_space (try_connect) or as the propagated
 * bad_alloc (connect); neither branch is reachable without forcing the
 * allocator.  The replacement is only armed for the duration of one call.
 */
namespace {
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables): test seam armed by one test
bool fail_allocations = false;
} // namespace

/* Kept out of line so GCC does not pair the C allocator with the replaced
 * operator new and diagnose a mismatched new/delete at inlined call sites. */
[[gnu::noinline]] auto release_test_memory(void *memory) noexcept -> void {
  // NOLINTNEXTLINE(cppcoreguidelines-owning-memory, cppcoreguidelines-no-malloc, hicpp-no-malloc): freed by the matching operator delete
  std::free(memory);
}

auto operator_new_memory(std::size_t size, std::size_t alignment) -> void * {
  // NOLINTNEXTLINE(cppcoreguidelines-owning-memory, cppcoreguidelines-no-malloc, hicpp-no-malloc): ownership transfers to operator delete
  return alignment == 0 ? std::malloc(size)
                        : std::aligned_alloc(
                              alignment, ((size + alignment - 1U) / alignment) *
                                             alignment);
}

auto operator new(std::size_t size) -> void * {
  if (fail_allocations) {
    throw std::bad_alloc{};
  }
  // NOLINTNEXTLINE(cppcoreguidelines-owning-memory): ownership transfers to operator delete
  void *memory = operator_new_memory(size, 0);
  if (memory == nullptr) {
    throw std::bad_alloc{};
  }
  return memory;
}

auto operator new[](std::size_t size) -> void * { return ::operator new(size); }

auto operator new(std::size_t size, std::align_val_t alignment) -> void * {
  if (fail_allocations) {
    throw std::bad_alloc{};
  }
  // NOLINTNEXTLINE(cppcoreguidelines-owning-memory): ownership transfers to operator delete
  void *memory = operator_new_memory(size, static_cast<std::size_t>(alignment));
  if (memory == nullptr) {
    throw std::bad_alloc{};
  }
  return memory;
}

auto operator new[](std::size_t size, std::align_val_t alignment) -> void * {
  return ::operator new(size, alignment);
}

void operator delete(void *memory) noexcept { release_test_memory(memory); }

void operator delete[](void *memory) noexcept { release_test_memory(memory); }

void operator delete(void *memory, std::size_t size) noexcept {
  (void)size;
  release_test_memory(memory);
}

void operator delete[](void *memory, std::size_t size) noexcept {
  (void)size;
  release_test_memory(memory);
}

void operator delete(void *memory, std::align_val_t alignment) noexcept {
  (void)alignment;
  release_test_memory(memory);
}

void operator delete[](void *memory, std::align_val_t alignment) noexcept {
  (void)alignment;
  release_test_memory(memory);
}

void operator delete(void *memory, std::size_t size,
                     std::align_val_t alignment) noexcept {
  (void)size;
  (void)alignment;
  release_test_memory(memory);
}

void operator delete[](void *memory, std::size_t size,
                       std::align_val_t alignment) noexcept {
  (void)size;
  (void)alignment;
  release_test_memory(memory);
}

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

constexpr std::uint8_t kByteA = 0x61;
constexpr std::uint8_t kByteB = 0x62;
constexpr std::uint8_t kByteC = 0x63;
constexpr std::uint8_t kByteI = 0x69;
constexpr std::uint8_t kByteZ = 0x7a;
constexpr std::size_t kProbeCount = 8;
constexpr std::uint64_t kProbeSlots = 16;
constexpr std::uint64_t kProbeLength = 100;
constexpr std::uint64_t kProbeBoundary = 5;
constexpr std::int64_t kProbeBackoff = 50;
constexpr std::int64_t kProbeBackoffMid = 150;
constexpr std::int64_t kProbeBackoffLong = 200;
constexpr unsigned kProbeSpins = 7;
constexpr unsigned kFilterSpins = 9;
constexpr unsigned kLastYieldSpin = 63;
constexpr unsigned kYieldLimit = 64;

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

auto byte_span(std::string_view text) -> std::span<const std::byte> {
  const void *data = text.data();
  return {static_cast<const std::byte *>(data), text.size()};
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
      // NOLINTNEXTLINE(concurrency-mt-unsafe): single-threaded fork child exits to flush its profile
      std::exit(fork_failure_child_ok(result) ? 0 : 1);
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
    // NOLINTNEXTLINE(concurrency-mt-unsafe): single-threaded fork child exits to flush its profile
    std::exit(kChildConnectFailed);
  }
  const fluent::drain_result requeued =
      child.consume().take(1).try_for_each_disposition(
          [&](fluent::disposition_borrow &) {
            return fluent::disposition::requeue;
          });
  const bool succeeded = requeued.status == fluent::drain_status::requeued &&
                         requeued.requeues == 1;
  // NOLINTNEXTLINE(concurrency-mt-unsafe): single-threaded fork child exits to flush its profile
  std::exit(succeeded ? 0 : kChildFailed);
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
  const bool forked_channel_valid = channel.valid();
  const bool recipe_valid_before_connect = channel.consume().valid();
  const shm::status try_status = fluent::channel::try_connect(
      name, make_config(kDefaultSlots, kTinySlotBytes), channel);
  /* A single-threaded child may close the inherited handle and reconnect;
   * try_connect replaces a forked `out` on success. */
  const bool recipe_valid_after_connect = channel.consume().valid();
  const bool epoch_changed = epoch != nullptr && *epoch == parent_epoch + 1;
  return !forked_channel_valid && !recipe_valid_before_connect &&
         recipe_valid_after_connect && released == shm::status::forked &&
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

  // NOLINTNEXTLINE(concurrency-mt-unsafe): the fork exercises inherited handles
  const pid_t pid = fork();
  if (pid == 0) {
    // NOLINTNEXTLINE(concurrency-mt-unsafe): single-threaded fork child exits to flush its profile
    std::exit(
        fork_child_is_closed(pins, channel, name, epoch, parent_epoch) ? 0 : 1);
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

/* ------------------------------------------------------------------------- */
/* Detail primitives and plan internals                                      */
/* ------------------------------------------------------------------------- */

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): named channel dimensions
auto native_config(std::uint64_t slots,
                   std::uint64_t slot_size) -> mpmc_shm_config {
  mpmc_shm_config config{};
  config.size = static_cast<std::uint32_t>(sizeof(config));
  config.peers = MPMC_SHM_PEERS_SAME_UID;
  config.slots = slots;
  config.slot_size = slot_size;
  return config;
}

auto native_open(const std::string &name, std::uint64_t slots,
                 std::uint64_t slot_size) -> mpmc_shm * {
  const mpmc_shm_config config = native_config(slots, slot_size);
  mpmc_shm_status error = MPMC_SHM_INVALID;
  mpmc_shm *handle = mpmc_shm_connect(name.c_str(), &config, &error);
  CHECK(handle != nullptr);
  return handle;
}

auto native_state(mpmc_shm *handle) -> std::shared_ptr<fluent::detail::state> {
  const mpmc_shm_nonce generation = mpmc_shm_generation(handle);
  const volatile std::uint64_t *epoch = mpmc_shm_fork_epoch();
  CHECK(epoch != nullptr);
  const std::uint64_t epoch_value = epoch != nullptr ? *epoch : 0;
  return std::make_shared<fluent::detail::state>(
      handle,
      fluent::detail::channel_extent{mpmc_shm_capacity(handle),
                                     mpmc_shm_slot_size(handle)},
      shm::nonce{generation.lo, generation.hi}, epoch, epoch_value);
}

/* Owns one native handle through a detail::state, so the wrapper internals can
 * be exercised without the public channel façade. */
struct detail_channel {
  detail_channel(const std::string &name, std::uint64_t slots,
                 std::uint64_t slot_size)
      : handle(native_open(name, slots, slot_size)),
        state(native_state(handle)) {}
  detail_channel(const detail_channel &) = delete;
  auto operator=(const detail_channel &) -> detail_channel & = delete;
  detail_channel(detail_channel &&) = delete;
  auto operator=(detail_channel &&) -> detail_channel & = delete;
  ~detail_channel() = default;

  mpmc_shm *handle = nullptr;
  std::shared_ptr<fluent::detail::state> state;
};

void native_send(mpmc_shm *handle, std::string_view text) {
  CHECK(mpmc_shm_send(handle, text.data(), text.size()) == MPMC_SHM_OK);
}

auto native_recv(mpmc_shm *handle) -> mpmc_shm_message {
  mpmc_shm_message raw{};
  CHECK(mpmc_shm_try_recv(handle, &raw) == MPMC_SHM_OK);
  return raw;
}

/* Lets a test call the channel move assignment with an aliased argument
 * without tripping -Wself-move. */
void self_move_assign(fluent::channel &target,
                      fluent::channel &source) noexcept {
  target = std::move(source);
}

void self_move_assign(fluent::pinned_borrow &target,
                      fluent::pinned_borrow &source) noexcept {
  target = std::move(source);
}

struct fail_allocations_scope {
  fail_allocations_scope() noexcept { fail_allocations = true; }
  fail_allocations_scope(const fail_allocations_scope &) = delete;
  auto operator=(const fail_allocations_scope &) -> fail_allocations_scope & =
                                                        delete;
  fail_allocations_scope(fail_allocations_scope &&) = delete;
  auto
  operator=(fail_allocations_scope &&) -> fail_allocations_scope & = delete;
  ~fail_allocations_scope() { fail_allocations = false; }
};

// NOLINTNEXTLINE(readability-function-cognitive-complexity): exhaustive probe table of independent boundary cases
void test_detail_primitives() {
  const fluent::stop_token no_token;
  const bool no_token_possible = no_token.stop_possible();
  const bool no_token_requested = no_token.stop_requested();

  fluent::stop_source source;
  const fluent::stop_token token = source.get_token();
  const bool token_possible = token.stop_possible();
  const bool token_initial = token.stop_requested();
  const bool source_initial = source.stop_requested();
  source.request_stop();
  const bool token_requested = token.stop_requested();
  const bool source_requested = source.stop_requested();

  fluent::stop_source emptied;
  fluent::stop_source owner(std::move(emptied));
  // NOLINTNEXTLINE(bugprone-use-after-move, hicpp-invalid-access-moved, clang-analyzer-cplusplus.Move): documented moved-from state
  emptied.request_stop();
  // NOLINTNEXTLINE(bugprone-use-after-move, hicpp-invalid-access-moved, clang-analyzer-cplusplus.Move): documented moved-from state
  const bool emptied_requested = emptied.stop_requested();
  const bool owner_initial = owner.stop_requested();
  owner.request_stop();
  const bool owner_requested = owner.stop_requested();

  const std::array<fluent::drain_status, 12> codes{
      fluent::drain_status::completed,       fluent::drain_status::stopped,
      fluent::drain_status::attempt_budget,  fluent::drain_status::empty,
      fluent::drain_status::removed,         fluent::drain_status::corrupt,
      fluent::drain_status::forked,          fluent::drain_status::exhausted,
      fluent::drain_status::cleanup_failure, fluent::drain_status::invalid,
      fluent::drain_status::timed_out,       fluent::drain_status::requeued};
  std::array<bool, 12> ok_outcomes{};
  for (std::size_t i = 0; i < codes.size(); ++i) {
    fluent::drain_result probe;
    probe.status = codes.at(i);
    ok_outcomes.at(i) = probe.ok();
  }

  const std::array<std::byte, 3> abc{std::byte{kByteA}, std::byte{kByteB},
                                     std::byte{kByteC}};
  const std::array<std::byte, 2> bytes_ab{std::byte{kByteA}, std::byte{kByteB}};
  const std::array<std::byte, 2> bytes_ac{std::byte{kByteA}, std::byte{kByteC}};
  const std::array<std::byte, 1> zed{std::byte{kByteZ}};

  using crc_table_fn =
      std::array<std::uint32_t, fluent::detail::kCrcTableEntries> (
              *)() noexcept;
  crc_table_fn volatile table_function = &fluent::detail::make_crc_table;
  const std::array<std::uint32_t, fluent::detail::kCrcTableEntries> table =
      table_function();
  const bool table_matches = table == fluent::detail::crc_table;
  const std::uint32_t crc = fluent::detail::crc32_bytes(abc.data(), abc.size());
  const std::uint32_t crc_expected =
      crc32_ref(std::span<const std::byte>(abc.data(), abc.size()));

  const std::size_t empty_find =
      fluent::detail::find_byte(nullptr, 0, std::byte{kByteA});
  const std::size_t hit_find =
      fluent::detail::find_byte(abc.data(), abc.size(), std::byte{kByteB});
  const std::size_t miss_find =
      fluent::detail::find_byte(abc.data(), abc.size(), std::byte{kByteZ});
  const bool starts_hit =
      fluent::detail::starts_with_bytes(abc.data(), 3, bytes_ab.data(), 2);
  const bool starts_too_long =
      fluent::detail::starts_with_bytes(bytes_ab.data(), 2, abc.data(), 3);
  const bool starts_empty =
      fluent::detail::starts_with_bytes(abc.data(), 3, bytes_ab.data(), 0);
  const bool contains_empty =
      fluent::detail::contains_bytes(abc.data(), 3, bytes_ab.data(), 0);
  const bool contains_too_long =
      fluent::detail::contains_bytes(bytes_ab.data(), 2, abc.data(), 3);
  const bool contains_hit =
      fluent::detail::contains_bytes(abc.data(), 3, bytes_ab.data(), 2);
  const bool contains_miss =
      fluent::detail::contains_bytes(abc.data(), 3, zed.data(), 1);

  const int order_equal =
      fluent::detail::compare_bytes(abc.data(), 3, abc.data(), 3);
  const int order_both_empty =
      fluent::detail::compare_bytes(nullptr, 0, nullptr, 0);
  const int order_empty_left =
      fluent::detail::compare_bytes(nullptr, 0, bytes_ab.data(), 2);
  const int order_empty_right =
      fluent::detail::compare_bytes(bytes_ab.data(), 2, nullptr, 0);
  const int order_shorter =
      fluent::detail::compare_bytes(bytes_ab.data(), 2, abc.data(), 3);
  const int order_longer =
      fluent::detail::compare_bytes(abc.data(), 3, bytes_ab.data(), 2);
  const int order_less =
      fluent::detail::compare_bytes(bytes_ab.data(), 2, bytes_ac.data(), 2);
  const int order_greater =
      fluent::detail::compare_bytes(bytes_ac.data(), 2, bytes_ab.data(), 2);

  const auto negative_order = fluent::detail::order_from_int(-3);
  const auto zero_order = fluent::detail::order_from_int(0);
  const auto positive_order = fluent::detail::order_from_int(4);

  const std::array<shm::status, kProbeCount> receive_codes{
      shm::status::removed,   shm::status::corrupt, shm::status::forked,
      shm::status::exhausted, shm::status::ok,      shm::status::empty,
      shm::status::invalid,   shm::status::no_space};
  const std::array<fluent::drain_status, kProbeCount> receive_expected{
      fluent::drain_status::removed, fluent::drain_status::corrupt,
      fluent::drain_status::forked,  fluent::drain_status::exhausted,
      fluent::drain_status::invalid, fluent::drain_status::invalid,
      fluent::drain_status::invalid, fluent::drain_status::invalid};
  std::array<bool, kProbeCount> receive_mapped{};
  for (std::size_t i = 0; i < receive_codes.size(); ++i) {
    receive_mapped.at(i) = fluent::detail::map_receive_status(
                               receive_codes.at(i)) == receive_expected.at(i);
  }

  const std::uint64_t epoch_value = kProbeBoundary;
  {
    const fluent::detail::state detached(nullptr,
                                         fluent::detail::channel_extent{0, 0},
                                         shm::nonce{}, nullptr, 0);
    const bool detached_forked = detached.forked();
    CHECK(detached_forked);
  }
  const fluent::detail::state current(nullptr,
                                      fluent::detail::channel_extent{0, 0},
                                      shm::nonce{}, &epoch_value, epoch_value);
  const fluent::detail::state stale(
      nullptr, fluent::detail::channel_extent{0, 0}, shm::nonce{}, &epoch_value,
      epoch_value - 1);
  const bool current_forked = current.forked();
  const bool stale_forked = stale.forked();

  using clock_duration = std::chrono::steady_clock::duration;
  using unsigned_rep = std::make_unsigned_t<clock_duration::rep>;
  using rep = clock_duration::rep;
  constexpr unsigned_rep kTickLimit = 1000;
  unsigned_rep ticks = 0;
  const bool zero_ticks = fluent::detail::duration_to_clock_ticks(
      std::chrono::nanoseconds{0}, kTickLimit, ticks);
  const bool negative_ticks = fluent::detail::duration_to_clock_ticks(
      std::chrono::nanoseconds{-4}, kTickLimit, ticks);
  const bool infinite_ticks = fluent::detail::duration_to_clock_ticks(
      std::chrono::duration<double, std::nano>(
          std::numeric_limits<double>::infinity()),
      kTickLimit, ticks);
  const unsigned_rep infinite_value = ticks;
  const bool huge_ticks = fluent::detail::duration_to_clock_ticks(
      std::chrono::duration<double, std::nano>(1.0e12), kTickLimit, ticks);
  const unsigned_rep huge_value = ticks;
  const bool round_up = fluent::detail::duration_to_clock_ticks(
      std::chrono::duration<double, std::nano>(9.5), 10, ticks);
  const unsigned_rep round_up_value = ticks;
  const bool exact = fluent::detail::duration_to_clock_ticks(
      std::chrono::duration<double, std::nano>(5.0), 10, ticks);
  const unsigned_rep exact_value = ticks;

  rep deadline_result = 0;
  const bool at_max = fluent::detail::relative_deadline(
      kProbeLength, kProbeLength, std::chrono::nanoseconds{1}, deadline_result);
  const rep at_max_value = deadline_result;
  const bool normal_wait = fluent::detail::relative_deadline(
      10, 1000, std::chrono::nanoseconds{kProbeBoundary}, deadline_result);
  const rep normal_value = deadline_result;

  const auto past_pause =
      fluent::detail::plan::cap_pause(rep{kProbeLength}, rep{kProbeLength},
                                      std::chrono::nanoseconds{kProbeBoundary});
  const auto zero_pause = fluent::detail::plan::cap_pause(
      rep{0}, rep{1000}, std::chrono::nanoseconds{0});
  const auto capped_pause = fluent::detail::plan::cap_pause(
      rep{0}, rep{1000}, std::chrono::nanoseconds{2000});
  const auto fitting_pause = fluent::detail::plan::cap_pause(
      rep{0}, rep{1000}, std::chrono::nanoseconds{500});
  const auto saturated_pause = fluent::detail::plan::cap_pause(
      std::numeric_limits<rep>::min(), rep{0},
      std::chrono::duration<std::int64_t, std::ratio<1>>{
          std::numeric_limits<std::int64_t>::max()});

  const fluent::detail::plan detached_plan(nullptr);
  const auto unclamped =
      detached_plan.cap_to_deadline(std::chrono::microseconds{2});

  CHECK(!no_token_possible);
  CHECK(!no_token_requested);
  CHECK(token_possible);
  CHECK(!token_initial);
  CHECK(!source_initial);
  CHECK(token_requested);
  CHECK(source_requested);
  CHECK(!emptied_requested);
  CHECK(!owner_initial);
  CHECK(owner_requested);

  CHECK(ok_outcomes[0]);
  CHECK(ok_outcomes[1]);
  CHECK(ok_outcomes[2]);
  CHECK(ok_outcomes[3]);
  CHECK(ok_outcomes[4]);
  CHECK(!ok_outcomes[kProbeBoundary]);
  CHECK(!ok_outcomes[6]);
  CHECK(!ok_outcomes[kProbeSpins]);
  CHECK(!ok_outcomes[kProbeCount]);
  CHECK(!ok_outcomes[kFilterSpins]);
  CHECK(ok_outcomes[10]);
  CHECK(ok_outcomes[11]);

  CHECK(table_matches);
  CHECK(crc == crc_expected);

  CHECK(empty_find == fluent::borrow_ref::npos);
  CHECK(hit_find == 1);
  CHECK(miss_find == fluent::borrow_ref::npos);
  CHECK(starts_hit);
  CHECK(!starts_too_long);
  CHECK(starts_empty);
  CHECK(contains_empty);
  CHECK(!contains_too_long);
  CHECK(contains_hit);
  CHECK(!contains_miss);

  CHECK(order_equal == 0);
  CHECK(order_both_empty == 0);
  CHECK(order_empty_left == -1);
  CHECK(order_empty_right == 1);
  CHECK(order_shorter == -1);
  CHECK(order_longer == 1);
  CHECK(order_less == -1);
  CHECK(order_greater == 1);

  CHECK(negative_order == std::strong_ordering::less);
  CHECK(zero_order == std::strong_ordering::equal);
  CHECK(positive_order == std::strong_ordering::greater);

  for (const bool mapped : receive_mapped) {
    CHECK(mapped);
  }

  CHECK(!current_forked);
  CHECK(stale_forked);

  CHECK(!zero_ticks);
  CHECK(!negative_ticks);
  CHECK(infinite_ticks);
  CHECK(infinite_value == kTickLimit);
  CHECK(huge_ticks);
  CHECK(huge_value == kTickLimit);
  CHECK(round_up);
  CHECK(round_up_value == 10);
  CHECK(exact);
  CHECK(exact_value == kProbeBoundary);

  CHECK(at_max);
  CHECK(at_max_value == kProbeLength);
  CHECK(normal_wait);
  CHECK(normal_value == 15);

  CHECK(past_pause == clock_duration::zero());
  CHECK(zero_pause == clock_duration::zero());
  CHECK(capped_pause == clock_duration{1000});
  CHECK(fitting_pause == clock_duration{500});
  CHECK(saturated_pause == clock_duration(std::numeric_limits<rep>::max()));
  CHECK(unclamped == std::chrono::duration_cast<clock_duration>(
                         std::chrono::microseconds{2}));
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity): exhaustive probe table of independent boundary cases
void test_plan_config_and_filters() {
  const std::string name = make_name("plan-config");
  {
    const detail_channel channel(name, kDefaultSlots, kDefaultSlotBytes);
    const std::uint64_t slot_size = channel.state->slot_size;

    const fluent::detail::plan base(channel.state);
    const bool base_valid = base.valid_config();

    const fluent::detail::plan no_state(nullptr);
    const bool no_state_valid = no_state.valid_config();

    fluent::detail::plan first_conflict(channel.state);
    first_conflict.first_byte_conflict = true;
    const bool first_conflict_valid = first_conflict.valid_config();

    fluent::detail::plan prefix_conflict(channel.state);
    prefix_conflict.prefix_conflict = true;
    const bool prefix_conflict_valid = prefix_conflict.valid_config();

    fluent::detail::plan zero_max(channel.state);
    zero_max.first_byte = std::byte{kByteA};
    zero_max.max_length = 0;
    const bool zero_max_valid = zero_max.valid_config();

    fluent::detail::plan reversed(channel.state);
    reversed.min_length = kProbeBoundary;
    reversed.max_length = 4;
    const bool reversed_valid = reversed.valid_config();

    fluent::detail::plan long_min(channel.state);
    long_min.min_length = slot_size + 1;
    const bool long_min_valid = long_min.valid_config();

    fluent::detail::plan long_prefix(channel.state);
    long_prefix.prefix.assign(slot_size + 1, std::byte{kByteA});
    const bool long_prefix_valid = long_prefix.valid_config();

    fluent::detail::plan mismatched_first(channel.state);
    mismatched_first.first_byte = std::byte{kByteA};
    mismatched_first.prefix = {std::byte{kByteB}};
    const bool mismatched_first_valid = mismatched_first.valid_config();

    fluent::detail::plan prefix_over_max(channel.state);
    prefix_over_max.prefix = {std::byte{kByteA}, std::byte{kByteB},
                              std::byte{kByteC}};
    prefix_over_max.max_length = 2;
    const bool prefix_over_max_valid = prefix_over_max.valid_config();

    fluent::detail::plan long_needle(channel.state);
    long_needle.needles.emplace_back(slot_size + 1, std::byte{kByteA});
    const bool long_needle_valid = long_needle.valid_config();

    fluent::detail::plan needle_over_max(channel.state);
    needle_over_max.max_length = 2;
    needle_over_max.needles.emplace_back(3, std::byte{kByteA});
    const bool needle_over_max_valid = needle_over_max.valid_config();

    fluent::detail::plan complete(channel.state);
    complete.first_byte = std::byte{kByteA};
    complete.min_length = 1;
    complete.max_length = 3;
    complete.prefix = {std::byte{kByteA}, std::byte{kByteB}};
    complete.needles.push_back({std::byte{kByteB}, std::byte{kByteC}});
    const bool complete_valid = complete.valid_config();

    const std::vector<std::byte> abc = bytes_of("abc");
    const std::vector<std::byte> empty;
    const std::vector<std::byte> bytes_ax = bytes_of("ax");
    const std::vector<std::byte> bytes_z = bytes_of("z");

    fluent::detail::plan first_filter(channel.state);
    first_filter.first_byte = std::byte{kByteA};
    const bool first_miss =
        !first_filter.passes_filters(bytes_of("bcd").data(), 3);
    const bool first_hit =
        first_filter.passes_filters(bytes_of("abc").data(), 3);
    const bool first_empty = !first_filter.passes_filters(empty.data(), 0);

    fluent::detail::plan min_filter(channel.state);
    min_filter.min_length = 2;
    const bool min_miss = !min_filter.passes_filters(bytes_ax.data(), 1);
    const bool min_hit = min_filter.passes_filters(abc.data(), 3);

    fluent::detail::plan max_filter(channel.state);
    max_filter.max_length = 2;
    const bool max_miss = !max_filter.passes_filters(abc.data(), 3);

    fluent::detail::plan prefix_filter(channel.state);
    prefix_filter.prefix = {std::byte{kByteA}, std::byte{kByteB}};
    const bool prefix_miss = !prefix_filter.passes_filters(bytes_ax.data(), 2);
    const bool prefix_hit = prefix_filter.passes_filters(abc.data(), 3);

    fluent::detail::plan needle_filter(channel.state);
    needle_filter.needles.push_back({std::byte{kByteB}, std::byte{kByteC}});
    const bool needle_miss = !needle_filter.passes_filters(bytes_ax.data(), 2);
    const bool needle_hit = needle_filter.passes_filters(abc.data(), 3);

    const fluent::detail::plan empty_filter(channel.state);
    const bool empty_pass = empty_filter.passes_filters(abc.data(), 3);

    CHECK(base_valid);
    CHECK(!no_state_valid);
    CHECK(!first_conflict_valid);
    CHECK(!prefix_conflict_valid);
    CHECK(!zero_max_valid);
    CHECK(!reversed_valid);
    CHECK(!long_min_valid);
    CHECK(!long_prefix_valid);
    CHECK(!mismatched_first_valid);
    CHECK(!prefix_over_max_valid);
    CHECK(!long_needle_valid);
    CHECK(!needle_over_max_valid);
    CHECK(complete_valid);

    CHECK(first_miss);
    CHECK(first_hit);
    CHECK(first_empty);
    CHECK(min_miss);
    CHECK(min_hit);
    CHECK(max_miss);
    CHECK(prefix_miss);
    CHECK(prefix_hit);
    CHECK(needle_miss);
    CHECK(needle_hit);
    CHECK(empty_pass);
    CHECK(!bytes_z.empty());
  }
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity): exhaustive probe table of independent boundary cases
void test_plan_control_edges() {
  const std::string name = make_name("plan-control");
  {
    const detail_channel channel(name, kDefaultSlots, kDefaultSlotBytes);
    fluent::detail::plan plan(channel.state);
    const auto now = std::chrono::steady_clock::now();

    const auto idle = plan.preflight();
    plan.take = 0;
    const auto zero_take = plan.preflight();
    plan.take.reset();
    channel.state->epoch += 1;
    const auto forked = plan.preflight();
    channel.state->epoch -= 1;
    const fluent::detail::plan no_state(nullptr);
    const auto invalid = no_state.preflight();

    fluent::drain_result progress;
    plan.take = 2;
    progress.matches = 2;
    const auto take_limit = plan.loop_limit(progress, false, 10);
    plan.take.reset();

    fluent::stop_source source;
    plan.stop = source.get_token();
    source.request_stop();
    const auto stop_limit = plan.loop_limit(progress, false, 10);
    plan.stop = fluent::stop_token{};

    plan.deadline = now - std::chrono::seconds{1};
    const auto deadline_limit = plan.loop_limit(progress, false, 10);
    plan.deadline.reset();

    fluent::drain_result spent;
    spent.attempts = 3;
    const auto budget_limit = plan.loop_limit(spent, false, 3);
    const auto unlimited_limit = plan.loop_limit(spent, true, 3);

    const fluent::drain_result idle_result;
    std::chrono::microseconds backoff{kProbeLength};
    unsigned spins = 0;
    const auto non_blocking = plan.wait_for_message(
        false, false, kProbeBoundary, idle_result, backoff, spins);

    plan.stop = source.get_token();
    const auto stopped = plan.wait_for_message(true, false, kProbeBoundary,
                                               idle_result, backoff, spins);
    plan.stop = fluent::stop_token{};

    plan.deadline = now - std::chrono::seconds{1};
    const auto timed_out = plan.wait_for_message(true, false, kProbeBoundary,
                                                 idle_result, backoff, spins);
    plan.deadline.reset();

    fluent::drain_result over_budget;
    over_budget.attempts = kProbeBoundary;
    const auto out_of_budget = plan.wait_for_message(
        true, false, kProbeBoundary, over_budget, backoff, spins);

    const fluent::drain_result under_budget;
    spins = 0;
    backoff = std::chrono::microseconds{kProbeBackoff};
    const auto not_yet = plan.wait_for_message(true, false, kProbeBoundary,
                                               under_budget, backoff, spins);
    const unsigned spins_after_not_yet = spins;

    spins = 0;
    const auto first_spin = plan.wait_for_message(true, true, kProbeBoundary,
                                                  idle_result, backoff, spins);
    const unsigned spins_after_first = spins;

    spins = kLastYieldSpin;
    const auto last_spin = plan.wait_for_message(true, true, kProbeBoundary,
                                                 idle_result, backoff, spins);
    const unsigned spins_after_last = spins;

    spins = kYieldLimit;
    backoff = std::chrono::microseconds{kProbeLength};
    const auto slept = plan.wait_for_message(true, true, kProbeBoundary,
                                             idle_result, backoff, spins);
    const auto backoff_after_sleep = backoff;

    spins = kYieldLimit;
    backoff = std::chrono::microseconds{kProbeBackoffLong};
    const auto capped = plan.wait_for_message(true, true, kProbeBoundary,
                                              idle_result, backoff, spins);
    const auto backoff_after_cap = backoff;

    spins = kYieldLimit;
    backoff = std::chrono::microseconds{kProbeBackoffMid};
    const auto clamped = plan.wait_for_message(true, true, kProbeBoundary,
                                               idle_result, backoff, spins);
    const auto backoff_after_clamp = backoff;

    spins = kYieldLimit;
    backoff = std::chrono::microseconds{0};
    plan.deadline = now + std::chrono::hours{1};
    const auto zero_pause = plan.wait_for_message(true, true, kProbeBoundary,
                                                  idle_result, backoff, spins);
    plan.deadline.reset();

    CHECK(!idle.has_value());
    CHECK(zero_take.has_value());
    CHECK(zero_take->status == fluent::drain_status::completed);
    CHECK(zero_take->take_satisfied);
    CHECK(forked.has_value());
    CHECK(forked->status == fluent::drain_status::forked);
    CHECK(forked->receive_status == shm::status::forked);
    CHECK(invalid.has_value());
    CHECK(invalid->status == fluent::drain_status::invalid);

    CHECK(take_limit.has_value());
    CHECK(*take_limit == fluent::drain_status::completed);
    CHECK(stop_limit.has_value());
    CHECK(*stop_limit == fluent::drain_status::stopped);
    CHECK(deadline_limit.has_value());
    CHECK(*deadline_limit == fluent::drain_status::timed_out);
    CHECK(budget_limit.has_value());
    CHECK(*budget_limit == fluent::drain_status::attempt_budget);
    CHECK(!unlimited_limit.has_value());

    CHECK(non_blocking.has_value());
    CHECK(*non_blocking == fluent::drain_status::empty);
    CHECK(stopped.has_value());
    CHECK(*stopped == fluent::drain_status::stopped);
    CHECK(timed_out.has_value());
    CHECK(*timed_out == fluent::drain_status::timed_out);
    CHECK(out_of_budget.has_value());
    CHECK(*out_of_budget == fluent::drain_status::attempt_budget);
    CHECK(!not_yet.has_value());
    CHECK(spins_after_not_yet >= 1);

    CHECK(!first_spin.has_value());
    CHECK(spins_after_first == 1);
    CHECK(!last_spin.has_value());
    CHECK(spins_after_last == kYieldLimit);
    CHECK(!slept.has_value());
    CHECK(backoff_after_sleep == std::chrono::microseconds{kProbeBackoffLong});
    CHECK(!capped.has_value());
    CHECK(backoff_after_cap == std::chrono::microseconds{kProbeBackoffLong});
    CHECK(!clamped.has_value());
    CHECK(backoff_after_clamp == std::chrono::microseconds{kProbeBackoffLong});
    CHECK(zero_pause.has_value());
    CHECK(*zero_pause == fluent::drain_status::timed_out);
  }
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity): exhaustive probe table of independent boundary cases
void test_plan_release_requeue_edges() {
  const std::string name = make_name("plan-dispose");
  {
    const detail_channel channel(name, kDefaultSlots, kDefaultSlotBytes);
    const detail_channel other(make_name("plan-dispose-other"), kDefaultSlots,
                               kDefaultSlotBytes);
    mpmc_shm *const saved_handle = channel.state->handle;
    const fluent::detail::plan plan(channel.state);

    mpmc_shm_message raw{};
    fluent::drain_result null_result;
    const bool null_release = plan.release_message(raw, null_result);
    const bool null_requeue = plan.requeue_message(raw, null_result);
    const shm::status null_requeue_status = null_result.requeue_status;

    mpmc_shm_message orphan{};
    orphan.owner = channel.handle;
    fluent::drain_result no_state_release_result;
    const fluent::detail::plan no_state(nullptr);
    const bool no_state_release =
        no_state.release_message(orphan, no_state_release_result);
    const shm::status no_state_release_status =
        no_state_release_result.release_status;
    orphan.owner = channel.handle;
    fluent::drain_result no_state_requeue_result;
    const bool no_state_requeue =
        no_state.requeue_message(orphan, no_state_requeue_result);
    const shm::status no_state_requeue_status =
        no_state_requeue_result.requeue_status;

    const auto detached_state = std::make_shared<fluent::detail::state>(
        nullptr, fluent::detail::channel_extent{4, kYieldLimit}, shm::nonce{},
        nullptr, 0);
    const fluent::detail::plan detached(detached_state);
    mpmc_shm_message detached_raw{};
    detached_raw.owner = channel.handle;
    fluent::drain_result detached_release_result;
    const bool detached_release =
        detached.release_message(detached_raw, detached_release_result);
    const std::uint64_t detached_recycles =
        detached_state->recycle_failures.load();
    detached_raw.owner = channel.handle;
    fluent::drain_result detached_requeue_result;
    const bool detached_requeue =
        detached.requeue_message(detached_raw, detached_requeue_result);

    native_send(channel.handle, "release-ok");
    mpmc_shm_message release_raw = native_recv(channel.handle);
    fluent::drain_result release_result;
    const bool released = plan.release_message(release_raw, release_result);

    native_send(channel.handle, "release-fail");
    mpmc_shm_message fail_raw = native_recv(channel.handle);
    channel.state->handle = other.handle;
    fluent::drain_result fail_result;
    const bool release_failed = plan.release_message(fail_raw, fail_result);
    channel.state->handle = saved_handle;

    native_send(channel.handle, "requeue-ok");
    mpmc_shm_message requeue_raw = native_recv(channel.handle);
    fluent::drain_result requeue_result;
    const bool requeued = plan.requeue_message(requeue_raw, requeue_result);
    mpmc_shm_message drained{};
    const mpmc_shm_status drain_status =
        mpmc_shm_try_recv(channel.handle, &drained);
    const mpmc_shm_status drain_release =
        mpmc_shm_release(channel.handle, &drained);

    native_send(channel.handle, "requeue-fail");
    mpmc_shm_message requeue_fail_raw = native_recv(channel.handle);
    channel.state->handle = other.handle;
    fluent::drain_result requeue_fail_result;
    const bool requeue_failed =
        plan.requeue_message(requeue_fail_raw, requeue_fail_result);
    channel.state->handle = saved_handle;

    CHECK(null_release);
    CHECK(!null_requeue);
    CHECK(null_requeue_status == shm::status::invalid);

    CHECK(!no_state_release);
    CHECK(no_state_release_status == shm::status::invalid);
    CHECK(no_state_release_result.cleanup_failures == 1);
    CHECK(!no_state_requeue);
    CHECK(no_state_requeue_status == shm::status::invalid);
    CHECK(no_state_requeue_result.cleanup_failures == 1);

    CHECK(!detached_release);
    CHECK(detached_release_result.cleanup_failures == 1);
    CHECK(detached_recycles == 1);
    CHECK(!detached_requeue);
    CHECK(detached_requeue_result.cleanup_failures == 1);

    CHECK(released);
    CHECK(release_result.releases == 1);

    CHECK(!release_failed);
    CHECK(fail_result.cleanup_failures == 1);
    CHECK(fail_result.release_status == shm::status::invalid);

    CHECK(requeued);
    CHECK(requeue_result.requeues == 1);
    CHECK(requeue_result.requeue_status == shm::status::ok);
    CHECK(drain_status == MPMC_SHM_OK);
    CHECK(drain_release == MPMC_SHM_OK);

    CHECK(!requeue_failed);
    CHECK(requeue_fail_result.cleanup_failures == 1);
    CHECK(requeue_fail_result.requeue_status == shm::status::invalid);
  }
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity): exhaustive probe table of independent boundary cases
void test_plan_corruption_edges() {
  const std::string name = make_name("plan-corrupt");
  {
    const detail_channel channel(name, kLargeSlots, kDefaultSlotBytes);
    const detail_channel other(make_name("plan-corrupt-other"), kDefaultSlots,
                               kDefaultSlotBytes);
    const fluent::detail::plan plan(channel.state);
    const std::uint64_t capacity = channel.state->capacity;
    const std::uint64_t slot_size = channel.state->slot_size;

    native_send(channel.handle, "valid");
    mpmc_shm_message valid = native_recv(channel.handle);
    fluent::drain_result valid_result;
    const bool valid_corrupt = plan.reject_corrupt(
        valid, valid_result, channel.handle, capacity, slot_size);

    native_send(channel.handle, "bad-slot");
    mpmc_shm_message bad_slot = native_recv(channel.handle);
    bad_slot.slot = capacity;
    fluent::drain_result bad_slot_result;
    const bool bad_slot_corrupt = plan.reject_corrupt(
        bad_slot, bad_slot_result, channel.handle, capacity, slot_size);

    native_send(channel.handle, "bad-data");
    mpmc_shm_message bad_data = native_recv(channel.handle);
    bad_data.data = nullptr;
    fluent::drain_result bad_data_result;
    const bool bad_data_corrupt = plan.reject_corrupt(
        bad_data, bad_data_result, channel.handle, capacity, slot_size);

    native_send(channel.handle, "bad-len");
    mpmc_shm_message bad_len = native_recv(channel.handle);
    bad_len.len = slot_size + 1;
    fluent::drain_result bad_len_result;
    const bool bad_len_corrupt = plan.reject_corrupt(
        bad_len, bad_len_result, channel.handle, capacity, slot_size);

    native_send(channel.handle, "bad-owner");
    mpmc_shm_message bad_owner = native_recv(channel.handle);
    bad_owner.owner = other.handle;
    fluent::drain_result bad_owner_result;
    const bool bad_owner_corrupt = plan.reject_corrupt(
        bad_owner, bad_owner_result, channel.handle, capacity, slot_size);

    native_send(channel.handle, "abandon");
    mpmc_shm_message forked_raw = native_recv(channel.handle);
    const std::uint64_t recycles_before_fork =
        channel.state->recycle_failures.load();
    channel.state->epoch += 1;
    fluent::drain_result forked_result;
    const auto forked_status = plan.abandon_forked(forked_raw, forked_result);
    channel.state->epoch -= 1;
    const std::uint64_t forked_recycles =
        channel.state->recycle_failures.load();

    CHECK(!valid_corrupt);
    CHECK(valid_result.receive_status == shm::status::ok);
    CHECK(bad_slot_corrupt);
    CHECK(bad_slot_result.receive_status == shm::status::corrupt);
    CHECK(bad_slot_result.cleanup_failures == 1);
    CHECK(bad_data_corrupt);
    CHECK(bad_data_result.receive_status == shm::status::corrupt);
    CHECK(bad_data_result.releases == 1);
    CHECK(bad_len_corrupt);
    CHECK(bad_len_result.receive_status == shm::status::corrupt);
    CHECK(bad_len_result.releases == 1);
    CHECK(bad_owner_corrupt);
    CHECK(bad_owner_result.cleanup_failures == 1);
    CHECK(forked_status == fluent::drain_status::forked);
    CHECK(forked_result.cleanup_failures == 1);
    CHECK(forked_result.release_status == shm::status::forked);
    CHECK(forked_result.receive_status == shm::status::forked);
    CHECK(forked_recycles == recycles_before_fork + 1);
  }
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity): exhaustive probe table of independent boundary cases
void test_plan_message_edges() {
  const std::string name = make_name("plan-message");
  {
    const detail_channel channel(name, kProbeSlots, kDefaultSlotBytes);
    const detail_channel other(make_name("plan-message-other"), kDefaultSlots,
                               kDefaultSlotBytes);
    mpmc_shm *const saved_handle = channel.state->handle;
    const std::uint64_t capacity = channel.state->capacity;
    const std::uint64_t slot_size = channel.state->slot_size;
    fluent::detail::plan plan(channel.state);
    const auto next = [](fluent::borrow_ref &) { return fluent::flow::next; };

    {
      mpmc_shm_message raw{};
      fluent::drain_result result;
      std::chrono::microseconds backoff{kProbeBackoff};
      unsigned spins = 0;
      const auto step = plan.handle_message(
          next, raw, result, shm::status::exhausted, channel.handle, capacity,
          slot_size, backoff, spins);
      CHECK(step.has_value());
      CHECK(*step == fluent::drain_status::exhausted);
      CHECK(result.receive_status == shm::status::exhausted);
      CHECK(result.receives == 0);
    }

    {
      native_send(channel.handle, "forked");
      mpmc_shm_message raw = native_recv(channel.handle);
      fluent::drain_result result;
      std::chrono::microseconds backoff{kProbeBackoff};
      unsigned spins = 0;
      bool invoked = false;
      channel.state->epoch += 1;
      const auto step = plan.handle_message(
          [&](fluent::borrow_ref &) {
            invoked = true;
            return fluent::flow::next;
          },
          raw, result, shm::status::ok, channel.handle, capacity, slot_size,
          backoff, spins);
      channel.state->epoch -= 1;
      CHECK(step.has_value());
      CHECK(*step == fluent::drain_status::forked);
      CHECK(!invoked);
      CHECK(result.cleanup_failures == 1);
      CHECK(result.receive_status == shm::status::forked);
    }

    {
      native_send(channel.handle, "bad-data");
      mpmc_shm_message raw = native_recv(channel.handle);
      raw.data = nullptr;
      fluent::drain_result result;
      std::chrono::microseconds backoff{kProbeBackoff};
      unsigned spins = 0;
      const auto step = plan.handle_message(next, raw, result, shm::status::ok,
                                            channel.handle, capacity, slot_size,
                                            backoff, spins);
      CHECK(step.has_value());
      CHECK(*step == fluent::drain_status::corrupt);
      CHECK(result.receive_status == shm::status::corrupt);
      CHECK(result.releases == 1);
      CHECK(result.cleanup_failures == 0);
    }

    {
      native_send(channel.handle, "bad-slot");
      mpmc_shm_message raw = native_recv(channel.handle);
      raw.slot = capacity;
      fluent::drain_result result;
      std::chrono::microseconds backoff{kProbeBackoff};
      unsigned spins = 0;
      const auto step = plan.handle_message(next, raw, result, shm::status::ok,
                                            channel.handle, capacity, slot_size,
                                            backoff, spins);
      CHECK(step.has_value());
      CHECK(*step == fluent::drain_status::corrupt);
      CHECK(result.cleanup_failures == 1);
    }

    {
      native_send(channel.handle, "bad-owner");
      mpmc_shm_message raw = native_recv(channel.handle);
      raw.owner = other.handle;
      fluent::drain_result result;
      std::chrono::microseconds backoff{kProbeBackoff};
      unsigned spins = 0;
      const auto step = plan.handle_message(next, raw, result, shm::status::ok,
                                            channel.handle, capacity, slot_size,
                                            backoff, spins);
      CHECK(step.has_value());
      CHECK(*step == fluent::drain_status::corrupt);
      CHECK(result.cleanup_failures == 1);
    }

    {
      plan.min_length = kProbeLength;
      native_send(channel.handle, "filter");
      mpmc_shm_message raw = native_recv(channel.handle);
      fluent::drain_result result;
      std::chrono::microseconds backoff{kProbeBackoffLong};
      unsigned spins = kProbeSpins;
      const auto step = plan.handle_message(next, raw, result, shm::status::ok,
                                            channel.handle, capacity, slot_size,
                                            backoff, spins);
      plan.min_length.reset();
      CHECK(!step.has_value());
      CHECK(result.releases == 1);
      CHECK(spins == 0);
      CHECK(backoff == fluent::detail::plan::initial_backoff);
    }

    {
      plan.min_length = kProbeLength;
      channel.state->handle = other.handle;
      native_send(channel.handle, "filter-fail");
      mpmc_shm_message raw = native_recv(channel.handle);
      fluent::drain_result result;
      std::chrono::microseconds backoff{kProbeBackoff};
      unsigned spins = 0;
      const auto step = plan.handle_message(next, raw, result, shm::status::ok,
                                            channel.handle, capacity, slot_size,
                                            backoff, spins);
      channel.state->handle = saved_handle;
      plan.min_length.reset();
      CHECK(step.has_value());
      CHECK(*step == fluent::drain_status::cleanup_failure);
      CHECK(result.cleanup_failures == 1);
    }

    {
      native_send(channel.handle, "transfer");
      mpmc_shm_message raw = native_recv(channel.handle);
      fluent::drain_result result;
      std::chrono::microseconds backoff{kProbeBackoff};
      unsigned spins = 0;
      std::optional<fluent::pinned_borrow> held;
      const auto step = plan.handle_message(
          [&](fluent::borrow_ref &borrow) {
            held = std::move(borrow).pin();
            channel.state->epoch += 1;
            return fluent::flow::next;
          },
          raw, result, shm::status::ok, channel.handle, capacity, slot_size,
          backoff, spins);
      channel.state->epoch -= 1;
      CHECK(step.has_value());
      CHECK(*step == fluent::drain_status::forked);
      CHECK(result.transfers == 1);
      CHECK(result.cleanup_failures == 0);
      if (held.has_value()) {
        CHECK_STATUS(held->release(), shm::status::ok);
      }
    }

    {
      native_send(channel.handle, "forked-inline");
      mpmc_shm_message raw = native_recv(channel.handle);
      fluent::drain_result result;
      std::chrono::microseconds backoff{kProbeBackoff};
      unsigned spins = 0;
      const auto step = plan.handle_message(
          [&](fluent::borrow_ref &) {
            channel.state->epoch += 1;
            return fluent::flow::next;
          },
          raw, result, shm::status::ok, channel.handle, capacity, slot_size,
          backoff, spins);
      channel.state->epoch -= 1;
      CHECK(step.has_value());
      CHECK(*step == fluent::drain_status::forked);
      CHECK(result.cleanup_failures == 1);
      CHECK(result.release_status == shm::status::forked);
    }

    {
      native_send(channel.handle, "release-fail");
      mpmc_shm_message raw = native_recv(channel.handle);
      fluent::drain_result result;
      std::chrono::microseconds backoff{kProbeBackoff};
      unsigned spins = 0;
      const auto step = plan.handle_message(
          [&](fluent::borrow_ref &) {
            channel.state->handle = other.handle;
            return fluent::flow::next;
          },
          raw, result, shm::status::ok, channel.handle, capacity, slot_size,
          backoff, spins);
      channel.state->handle = saved_handle;
      CHECK(step.has_value());
      CHECK(*step == fluent::drain_status::cleanup_failure);
      CHECK(result.cleanup_failures == 1);
    }

    {
      native_send(channel.handle, "stop");
      mpmc_shm_message raw = native_recv(channel.handle);
      fluent::drain_result result;
      std::chrono::microseconds backoff{kProbeBackoff};
      unsigned spins = 0;
      const auto step = plan.handle_message(
          [](fluent::borrow_ref &) { return fluent::flow::stop; }, raw, result,
          shm::status::ok, channel.handle, capacity, slot_size, backoff, spins);
      CHECK(step.has_value());
      CHECK(*step == fluent::drain_status::stopped);
      CHECK(result.releases == 1);
    }
  }
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity): exhaustive probe table of independent boundary cases
void test_plan_disposition_edges() {
  const std::string name = make_name("plan-disposition");
  {
    const detail_channel channel(name, kProbeSlots, kDefaultSlotBytes);
    const detail_channel other(make_name("plan-disposition-other"),
                               kDefaultSlots, kDefaultSlotBytes);
    mpmc_shm *const saved_handle = channel.state->handle;
    const std::uint64_t capacity = channel.state->capacity;
    const std::uint64_t slot_size = channel.state->slot_size;
    fluent::detail::plan plan(channel.state);
    const auto ack = [](fluent::disposition_borrow &) {
      return fluent::disposition::ack;
    };

    {
      mpmc_shm_message raw{};
      fluent::drain_result result;
      std::chrono::microseconds backoff{kProbeBackoff};
      unsigned spins = 0;
      const auto step = plan.handle_disposition(
          ack, raw, result, shm::status::removed, channel.handle, capacity,
          slot_size, backoff, spins);
      CHECK(step.has_value());
      CHECK(*step == fluent::drain_status::removed);
    }

    {
      native_send(channel.handle, "forked");
      mpmc_shm_message raw = native_recv(channel.handle);
      fluent::drain_result result;
      std::chrono::microseconds backoff{kProbeBackoff};
      unsigned spins = 0;
      channel.state->epoch += 1;
      const auto step = plan.handle_disposition(
          ack, raw, result, shm::status::ok, channel.handle, capacity,
          slot_size, backoff, spins);
      channel.state->epoch -= 1;
      CHECK(step.has_value());
      CHECK(*step == fluent::drain_status::forked);
      CHECK(result.cleanup_failures == 1);
    }

    {
      native_send(channel.handle, "bad-data");
      mpmc_shm_message raw = native_recv(channel.handle);
      raw.data = nullptr;
      fluent::drain_result result;
      std::chrono::microseconds backoff{kProbeBackoff};
      unsigned spins = 0;
      const auto step = plan.handle_disposition(
          ack, raw, result, shm::status::ok, channel.handle, capacity,
          slot_size, backoff, spins);
      CHECK(step.has_value());
      CHECK(*step == fluent::drain_status::corrupt);
      CHECK(result.releases == 1);
    }

    {
      plan.min_length = kProbeLength;
      channel.state->handle = other.handle;
      native_send(channel.handle, "filter-fail");
      mpmc_shm_message raw = native_recv(channel.handle);
      fluent::drain_result result;
      std::chrono::microseconds backoff{kProbeBackoff};
      unsigned spins = 0;
      const auto step = plan.handle_disposition(
          ack, raw, result, shm::status::ok, channel.handle, capacity,
          slot_size, backoff, spins);
      channel.state->handle = saved_handle;
      plan.min_length.reset();
      CHECK(step.has_value());
      CHECK(*step == fluent::drain_status::cleanup_failure);
      CHECK(result.cleanup_failures == 1);
    }

    {
      plan.min_length = kProbeLength;
      native_send(channel.handle, "filter-ok");
      mpmc_shm_message raw = native_recv(channel.handle);
      fluent::drain_result result;
      std::chrono::microseconds backoff{kProbeBackoffLong};
      unsigned spins = kFilterSpins;
      const auto step = plan.handle_disposition(
          ack, raw, result, shm::status::ok, channel.handle, capacity,
          slot_size, backoff, spins);
      plan.min_length.reset();
      CHECK(!step.has_value());
      CHECK(result.releases == 1);
      CHECK(spins == 0);
      CHECK(backoff == fluent::detail::plan::initial_backoff);
    }

    {
      native_send(channel.handle, "invalid");
      mpmc_shm_message raw = native_recv(channel.handle);
      fluent::drain_result result;
      std::chrono::microseconds backoff{kProbeBackoff};
      unsigned spins = 0;
      bool caught = false;
      try {
        (void)plan.handle_disposition(
            [](fluent::disposition_borrow &) -> fluent::disposition {
              // NOLINTNEXTLINE(clang-analyzer-optin.core.EnumCastOutOfRange): deliberate contract violation
              return static_cast<fluent::disposition>(kInvalidDisposition);
            },
            raw, result, shm::status::ok, channel.handle, capacity, slot_size,
            backoff, spins);
      } catch (const std::invalid_argument &) {
        caught = true;
      }
      CHECK(caught);
      CHECK(result.releases == 1);
    }

    {
      native_send(channel.handle, "requeue-ok");
      mpmc_shm_message raw = native_recv(channel.handle);
      fluent::drain_result result;
      std::chrono::microseconds backoff{kProbeBackoff};
      unsigned spins = 0;
      const auto step = plan.handle_disposition(
          [](fluent::disposition_borrow &) {
            return fluent::disposition::requeue;
          },
          raw, result, shm::status::ok, channel.handle, capacity, slot_size,
          backoff, spins);
      mpmc_shm_message drained{};
      const mpmc_shm_status drained_status =
          mpmc_shm_try_recv(channel.handle, &drained);
      const mpmc_shm_status drained_release =
          mpmc_shm_release(channel.handle, &drained);
      CHECK(step.has_value());
      CHECK(*step == fluent::drain_status::requeued);
      CHECK(result.requeues == 1);
      CHECK(drained_status == MPMC_SHM_OK);
      CHECK(drained_release == MPMC_SHM_OK);
    }

    {
      native_send(channel.handle, "requeue-fail");
      mpmc_shm_message raw = native_recv(channel.handle);
      fluent::drain_result result;
      std::chrono::microseconds backoff{kProbeBackoff};
      unsigned spins = 0;
      const auto step = plan.handle_disposition(
          [&](fluent::disposition_borrow &) {
            channel.state->handle = other.handle;
            return fluent::disposition::requeue;
          },
          raw, result, shm::status::ok, channel.handle, capacity, slot_size,
          backoff, spins);
      channel.state->handle = saved_handle;
      CHECK(step.has_value());
      CHECK(*step == fluent::drain_status::cleanup_failure);
      CHECK(result.requeue_status == shm::status::invalid);
      CHECK(result.cleanup_failures == 1);
    }

    {
      native_send(channel.handle, "forked-inline");
      mpmc_shm_message raw = native_recv(channel.handle);
      fluent::drain_result result;
      std::chrono::microseconds backoff{kProbeBackoff};
      unsigned spins = 0;
      const auto step = plan.handle_disposition(
          [&](fluent::disposition_borrow &) {
            channel.state->epoch += 1;
            return fluent::disposition::ack;
          },
          raw, result, shm::status::ok, channel.handle, capacity, slot_size,
          backoff, spins);
      channel.state->epoch -= 1;
      CHECK(step.has_value());
      CHECK(*step == fluent::drain_status::forked);
      CHECK(result.cleanup_failures == 1);
      CHECK(result.release_status == shm::status::forked);
    }

    {
      native_send(channel.handle, "release-fail");
      mpmc_shm_message raw = native_recv(channel.handle);
      fluent::drain_result result;
      std::chrono::microseconds backoff{kProbeBackoff};
      unsigned spins = 0;
      const auto step = plan.handle_disposition(
          [&](fluent::disposition_borrow &) {
            channel.state->handle = other.handle;
            return fluent::disposition::ack;
          },
          raw, result, shm::status::ok, channel.handle, capacity, slot_size,
          backoff, spins);
      channel.state->handle = saved_handle;
      CHECK(step.has_value());
      CHECK(*step == fluent::drain_status::cleanup_failure);
      CHECK(result.cleanup_failures == 1);
    }

    {
      native_send(channel.handle, "stop");
      mpmc_shm_message raw = native_recv(channel.handle);
      fluent::drain_result result;
      std::chrono::microseconds backoff{kProbeBackoff};
      unsigned spins = 0;
      const auto step = plan.handle_disposition(
          [](fluent::disposition_borrow &) {
            return fluent::disposition::ack_and_stop;
          },
          raw, result, shm::status::ok, channel.handle, capacity, slot_size,
          backoff, spins);
      CHECK(step.has_value());
      CHECK(*step == fluent::drain_status::stopped);
    }
  }
}

void test_plan_run_budget_edges() {
  const std::string name = make_name("plan-run");
  {
    const detail_channel channel(name, kDefaultSlots, kDefaultSlotBytes);
    const auto next = [](fluent::borrow_ref &) { return fluent::flow::next; };
    const auto ack = [](fluent::disposition_borrow &) {
      return fluent::disposition::ack;
    };

    fluent::detail::plan empty_plan(channel.state);
    const auto empty_borrowed = empty_plan.run(next, false);
    const auto empty_disposition = empty_plan.run_disposition(ack, false);

    native_send(channel.handle, "one");
    fluent::detail::plan take_plan(channel.state);
    take_plan.take = 1;
    const auto taken_borrowed = take_plan.run(next, true);

    native_send(channel.handle, "two");
    fluent::detail::plan budget_plan(channel.state);
    budget_plan.attempt_budget = 1;
    std::uint64_t handled = 0;
    const auto budgeted = budget_plan.run_disposition(
        [&](fluent::disposition_borrow &) {
          ++handled;
          return fluent::disposition::ack;
        },
        false);

    CHECK(empty_borrowed.status == fluent::drain_status::empty);
    CHECK(empty_disposition.status == fluent::drain_status::empty);
    CHECK(taken_borrowed.status == fluent::drain_status::completed);
    CHECK(taken_borrowed.receives == 1);
    CHECK(budgeted.status == fluent::drain_status::attempt_budget);
    CHECK(handled == 1);
  }
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity): exhaustive probe table of independent boundary cases
void test_pinned_borrow_edges() {
  const std::string name = make_name("pinned-edges");
  {
    const detail_channel channel(name, kDefaultSlots, kDefaultSlotBytes);
    const detail_channel other(make_name("pinned-edges-other"), kDefaultSlots,
                               kDefaultSlotBytes);
    const std::uint64_t capacity = channel.state->capacity;
    const std::uint64_t slot_size = channel.state->slot_size;
    fluent::detail::plan plan(channel.state);

    native_send(channel.handle, "abc");
    mpmc_shm_message raw = native_recv(channel.handle);
    fluent::drain_result first_result;
    std::chrono::microseconds backoff{kProbeBackoff};
    unsigned spins = 0;
    std::optional<fluent::pinned_borrow> pinned;
    const auto first_step = plan.handle_message(
        [&](fluent::borrow_ref &borrow) {
          pinned = std::move(borrow).pin();
          return fluent::flow::next;
        },
        raw, first_result, shm::status::ok, channel.handle, capacity, slot_size,
        backoff, spins);

    native_send(channel.handle, "abd");
    mpmc_shm_message second_raw = native_recv(channel.handle);
    fluent::drain_result second_result;
    std::strong_ordering compared = std::strong_ordering::equal;
    bool compared_ok = false;
    const auto second_step = plan.handle_message(
        [&](fluent::borrow_ref &borrow) {
          if (pinned.has_value()) {
            compared = pinned->compare(borrow);
            compared_ok = true;
          }
          return fluent::flow::next;
        },
        second_raw, second_result, shm::status::ok, channel.handle, capacity,
        slot_size, backoff, spins);

    std::byte first_byte{};
    std::size_t found = fluent::borrow_ref::npos;
    bool starts = false;
    std::uint32_t crc = 0;
    std::uint64_t hash = 0;
    std::uint8_t loaded_byte = 0;
    auto pinned_order = std::strong_ordering::greater;
    bool at_threw = false;
    bool load_threw = false;
    bool over_load_threw = false;
    bool moved_at_threw = false;
    if (pinned.has_value()) {
      first_byte = pinned->at(0);
      found = pinned->find(std::byte{kByteB});
      starts = pinned->starts_with(byte_span("ab"));
      crc = pinned->crc32();
      hash = pinned->hash();
      loaded_byte = pinned->load<std::uint8_t>(0);
      pinned_order = pinned->compare(*pinned);
      try {
        (void)pinned->at(pinned->size());
      } catch (const std::out_of_range &) {
        at_threw = true;
      }
      try {
        (void)pinned->load<std::uint32_t>(pinned->size());
      } catch (const std::out_of_range &) {
        load_threw = true;
      }
      try {
        (void)pinned->load<std::uint8_t>(pinned->size() + 1);
      } catch (const std::out_of_range &) {
        over_load_threw = true;
      }
      fluent::pinned_borrow moved = std::move(*pinned);
      try {
        (void)pinned->at(0);
      } catch (const std::logic_error &) {
        moved_at_threw = true;
      }
      *pinned = std::move(moved);
      self_move_assign(*pinned, *pinned);
    }

    const shm::status released =
        pinned.has_value() ? pinned->release() : shm::status::invalid;
    const shm::status released_again =
        pinned.has_value() ? pinned->release() : shm::status::invalid;

    CHECK(!first_step.has_value());
    CHECK(!second_step.has_value());
    CHECK(compared_ok);
    CHECK(compared == std::strong_ordering::less);
    CHECK(first_byte == std::byte{kByteA});
    CHECK(found == 1);
    CHECK(starts);
    CHECK(crc == crc32_ref(byte_span("abc")));
    CHECK(hash == fnv1a(byte_span("abc")));
    CHECK(loaded_byte == std::uint8_t{kByteA});
    CHECK(pinned_order == std::strong_ordering::equal);
    CHECK(at_threw);
    CHECK(load_threw);
    CHECK(over_load_threw);
    CHECK(moved_at_threw);
    CHECK_STATUS(released, shm::status::ok);
    CHECK_STATUS(released_again, shm::status::invalid);

    /* A second pin on the same borrow and a pin after a simulated fork both
     * fail closed, and a raw load past the payload throws. */
    {
      native_send(channel.handle, "pin-twice");
      mpmc_shm_message twice_raw = native_recv(channel.handle);
      fluent::drain_result result;
      std::optional<fluent::pinned_borrow> doubled;
      bool second_pin_refused = false;
      bool borrow_over_load = false;
      const auto step = plan.handle_message(
          [&](fluent::borrow_ref &borrow) {
            try {
              (void)borrow.load<std::uint8_t>(borrow.size() + 1);
            } catch (const std::out_of_range &) {
              borrow_over_load = true;
            }
            doubled = std::move(borrow).pin();
            // NOLINTNEXTLINE(bugprone-use-after-move, hicpp-invalid-access-moved, clang-analyzer-cplusplus.Move): documented already-transferred borrow
            second_pin_refused = !std::move(borrow).pin().has_value();
            return fluent::flow::next;
          },
          twice_raw, result, shm::status::ok, channel.handle, capacity,
          slot_size, backoff, spins);
      if (doubled.has_value()) {
        CHECK_STATUS(doubled->release(), shm::status::ok);
      }
      CHECK(!step.has_value());
      CHECK(borrow_over_load);
      CHECK(second_pin_refused);
    }

    {
      native_send(channel.handle, "pin-forked");
      mpmc_shm_message pin_forked_raw = native_recv(channel.handle);
      fluent::drain_result result;
      bool forked_pin_refused = false;
      const auto step = plan.handle_message(
          [&](fluent::borrow_ref &borrow) {
            channel.state->epoch += 1;
            forked_pin_refused = !std::move(borrow).pin().has_value();
            return fluent::flow::next;
          },
          pin_forked_raw, result, shm::status::ok, channel.handle, capacity,
          slot_size, backoff, spins);
      channel.state->epoch -= 1;
      CHECK(step.has_value());
      CHECK(*step == fluent::drain_status::forked);
      CHECK(forked_pin_refused);
    }

    /* A failed native release is counted and the token is never retried. */
    native_send(channel.handle, "release-fail");
    mpmc_shm_message fail_raw = native_recv(channel.handle);
    fluent::drain_result fail_result;
    std::optional<fluent::pinned_borrow> failing;
    const auto fail_step = plan.handle_message(
        [&](fluent::borrow_ref &borrow) {
          failing = std::move(borrow).pin();
          return fluent::flow::next;
        },
        fail_raw, fail_result, shm::status::ok, channel.handle, capacity,
        slot_size, backoff, spins);
    const std::uint64_t recycles_before =
        channel.state->recycle_failures.load();
    mpmc_shm *const saved_handle = channel.state->handle;
    channel.state->handle = other.handle;
    const shm::status failed =
        failing.has_value() ? failing->release() : shm::status::invalid;
    channel.state->handle = saved_handle;
    const std::uint64_t recycles_after = channel.state->recycle_failures.load();
    CHECK(!fail_step.has_value());
    CHECK_STATUS(failed, shm::status::invalid);
    CHECK(recycles_after == recycles_before + 1);

    /* A forked handle abandons instead of recycling across the fork. */
    native_send(channel.handle, "forked-release");
    mpmc_shm_message forked_raw = native_recv(channel.handle);
    fluent::drain_result forked_result;
    std::optional<fluent::pinned_borrow> forked_pin;
    const auto forked_step = plan.handle_message(
        [&](fluent::borrow_ref &borrow) {
          forked_pin = std::move(borrow).pin();
          return fluent::flow::next;
        },
        forked_raw, forked_result, shm::status::ok, channel.handle, capacity,
        slot_size, backoff, spins);
    const std::uint64_t forked_recycles =
        channel.state->recycle_failures.load();
    channel.state->epoch += 1;
    const bool forked_valid =
        forked_pin.has_value() ? forked_pin->valid() : true;
    const shm::status forked_release =
        forked_pin.has_value() ? forked_pin->release() : shm::status::invalid;
    channel.state->epoch -= 1;
    CHECK(!forked_step.has_value());
    CHECK(!forked_valid);
    CHECK_STATUS(forked_release, shm::status::forked);
    CHECK(channel.state->recycle_failures.load() == forked_recycles + 1);
  }
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity): exhaustive probe table of independent boundary cases
void test_disposition_borrow_edges() {
  const std::string name = make_name("disposition-edges");
  {
    shm::channel producer = shm::channel::connect(
        name, make_config(kDefaultSlots, kSmallSlotBytes));
    const fluent::channel channel = fluent::channel::connect(
        name, make_config(kDefaultSlots, kSmallSlotBytes));
    send_text(producer, "dispatch");

    bool at_threw = false;
    bool load_threw = false;
    bool over_load_threw = false;
    bool starts_empty = false;
    bool starts_hit = false;
    std::uint32_t crc = 0;
    std::uint64_t hash = 0;
    std::size_t found = fluent::borrow_ref::npos;
    std::uint64_t visited = 0;
    const auto result = channel.consume().take(1).try_for_each_disposition(
        [&](fluent::disposition_borrow &borrow) {
          try {
            (void)borrow.at(borrow.size());
          } catch (const std::out_of_range &) {
            at_threw = true;
          }
          try {
            (void)borrow.load<std::uint32_t>(borrow.size());
          } catch (const std::out_of_range &) {
            load_threw = true;
          }
          try {
            (void)borrow.load<std::uint8_t>(borrow.size() + 1);
          } catch (const std::out_of_range &) {
            over_load_threw = true;
          }
          starts_empty = borrow.starts_with(std::span<const std::byte>{});
          starts_hit = borrow.starts_with(byte_span("disp"));
          crc = borrow.crc32();
          hash = borrow.hash();
          found = borrow.find(std::byte{kByteI});
          borrow.for_each_byte([&](std::byte value) {
            visited += std::to_integer<std::uint64_t>(value);
          });
          return fluent::disposition::ack;
        });

    CHECK(result.status == fluent::drain_status::completed);
    CHECK(at_threw);
    CHECK(load_threw);
    CHECK(over_load_threw);
    CHECK(starts_empty);
    CHECK(starts_hit);
    CHECK(crc == crc32_ref(byte_span("dispatch")));
    CHECK(hash == fnv1a(byte_span("dispatch")));
    CHECK(found == 1);
    CHECK(visited != 0);
  }
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity): exhaustive probe table of independent boundary cases
void test_recipe_builder_edges() {
  const std::string name = make_name("recipe-edges");
  {
    const fluent::channel channel = fluent::channel::connect(
        name, make_config(kDefaultSlots, kDefaultSlotBytes));
    const fluent::recipe base = channel.consume();

    bool negative_min = false;
    bool negative_range_min = false;
    bool negative_range_max = false;
    bool reversed_range = false;
    bool negative_take = false;
    bool negative_budget = false;
    try {
      (void)base.keep_if_length_at_least(-1);
    } catch (const std::invalid_argument &) {
      negative_min = true;
    }
    try {
      (void)base.keep_if_length_range(-1, 4);
    } catch (const std::invalid_argument &) {
      negative_range_min = true;
    }
    try {
      (void)base.keep_if_length_range(0, -1);
    } catch (const std::invalid_argument &) {
      negative_range_max = true;
    }
    try {
      (void)base.keep_if_length_range(kProbeBoundary, 4);
    } catch (const std::invalid_argument &) {
      reversed_range = true;
    }
    try {
      (void)base.take(-1);
    } catch (const std::invalid_argument &) {
      negative_take = true;
    }
    try {
      (void)base.attempt_budget(-1);
    } catch (const std::invalid_argument &) {
      negative_budget = true;
    }

    const std::vector<std::byte> bytes_ab = bytes_of("ab");
    const std::vector<std::byte> abc = bytes_of("abc");
    const std::vector<std::byte> bytes_ac = bytes_of("ac");

    const fluent::recipe merged = base.keep_if_length_at_least(2)
                                      .keep_if_length_range(1, 10)
                                      .keep_if_length_range(3, kProbeCount);
    const fluent::recipe first_conflict =
        base.keep_if_first_byte(std::byte{1}).keep_if_first_byte(std::byte{2});
    const fluent::recipe same_first =
        base.keep_if_first_byte(std::byte{1}).keep_if_first_byte(std::byte{1});
    const fluent::recipe extended =
        base.keep_if_prefix(bytes_ab).keep_if_prefix(abc);
    const fluent::recipe trimmed =
        base.keep_if_prefix(abc).keep_if_prefix(bytes_ab);
    const fluent::recipe prefix_conflict =
        base.keep_if_prefix(bytes_ab).keep_if_prefix(bytes_ac);
    const fluent::recipe empty_parts =
        base.keep_if_prefix(std::span<const std::byte>{})
            .keep_if_contains(std::span<const std::byte>{})
            .keep_if_contains(bytes_ab);

    const auto conflict_result = first_conflict.try_for_each_borrowed(
        [](fluent::borrow_ref &) { return fluent::flow::next; });
    const auto prefix_conflict_result = prefix_conflict.try_for_each_borrowed(
        [](fluent::borrow_ref &) { return fluent::flow::next; });
    const auto extended_result = extended.try_for_each_borrowed(
        [](fluent::borrow_ref &) { return fluent::flow::next; });
    const auto merged_result = merged.try_for_each_borrowed(
        [](fluent::borrow_ref &) { return fluent::flow::next; });
    const auto same_first_result = same_first.try_for_each_borrowed(
        [](fluent::borrow_ref &) { return fluent::flow::next; });
    const auto trimmed_result = trimmed.try_for_each_borrowed(
        [](fluent::borrow_ref &) { return fluent::flow::next; });

    CHECK(negative_min);
    CHECK(negative_range_min);
    CHECK(negative_range_max);
    CHECK(reversed_range);
    CHECK(negative_take);
    CHECK(negative_budget);
    CHECK(merged.valid());
    CHECK(empty_parts.valid());
    CHECK(conflict_result.status == fluent::drain_status::invalid);
    CHECK(prefix_conflict_result.status == fluent::drain_status::invalid);
    CHECK(extended_result.status == fluent::drain_status::empty);
    CHECK(merged_result.status == fluent::drain_status::empty);
    CHECK(same_first_result.status == fluent::drain_status::empty);
    CHECK(trimmed_result.status == fluent::drain_status::empty);
  }
}

void test_channel_edges() {
  const std::string name = make_name("channel-edges");
  {
    const shm::config config = make_config(kDefaultSlots, kDefaultSlotBytes);
    fluent::channel channel = fluent::channel::connect(name, config);
    self_move_assign(channel, channel);
    const bool self_valid = channel.valid();

    fluent::channel source;
    CHECK_STATUS(fluent::channel::try_connect(name, config, source),
                 shm::status::ok);
    fluent::channel target;
    target = std::move(source);
    // NOLINTNEXTLINE(bugprone-use-after-move, hicpp-invalid-access-moved, clang-analyzer-cplusplus.Move): documented moved-from state
    const bool source_valid = source.valid();
    const bool target_valid = target.valid();

    CHECK(self_valid);
    CHECK(!source_valid);
    CHECK(target_valid);
  }

  {
    const fluent::channel empty;
    const bool empty_recipe_valid = empty.consume().valid();
    const std::uint64_t empty_recycles = empty.recycle_failures();
    const std::uint64_t empty_outstanding = empty.outstanding();
    CHECK(!empty_recipe_valid);
    CHECK(empty_recycles == 0);
    CHECK(empty_outstanding == 0);
  }

  CHECK_STATUS(fluent::channel::remove(""), shm::status::invalid_name);
  CHECK_STATUS(fluent::channel::remove_if_generation("", shm::nonce{}),
               shm::status::invalid_name);

  const std::string allocation_name = make_name("channel-alloc");
  cleanup(allocation_name);
  const shm::config config = make_config(kDefaultSlots, kDefaultSlotBytes);
  fluent::channel untouched;
  shm::status allocation_status = shm::status::ok;
  bool threw_bad_alloc = false;
  {
    const fail_allocations_scope scope;
    allocation_status =
        fluent::channel::try_connect(allocation_name, config, untouched);
    try {
      (void)fluent::channel::connect(allocation_name, config);
    } catch (const std::bad_alloc &) {
      threw_bad_alloc = true;
    }
  }
  const bool untouched_valid = untouched.valid();

  CHECK_STATUS(allocation_status, shm::status::no_space);
  CHECK(threw_bad_alloc);
  CHECK(!untouched_valid);
  cleanup(allocation_name);
}

} // namespace

/* ------------------------------------------------------------------------- */

auto main() -> int {
  run_test("detail_primitives", test_detail_primitives);
  run_test("plan_config_and_filters", test_plan_config_and_filters);
  run_test("plan_control_edges", test_plan_control_edges);
  run_test("plan_release_requeue_edges", test_plan_release_requeue_edges);
  run_test("plan_corruption_edges", test_plan_corruption_edges);
  run_test("plan_message_edges", test_plan_message_edges);
  run_test("plan_disposition_edges", test_plan_disposition_edges);
  run_test("plan_run_budget_edges", test_plan_run_budget_edges);
  run_test("pinned_borrow_edges", test_pinned_borrow_edges);
  run_test("disposition_borrow_edges", test_disposition_borrow_edges);
  run_test("recipe_builder_edges", test_recipe_builder_edges);
  run_test("channel_edges", test_channel_edges);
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
