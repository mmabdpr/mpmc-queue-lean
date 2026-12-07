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
 * C++ wrapper tests: validation statuses, send/try_send/zero-length,
 * send_with exception cleanup, message move/RAII release, live-message
 * rejection, move-only channel, wraparound, two handles/remove, and the
 * debug close-with-live-message abort.
 */
#include "mpmc/shm.hpp"

#include <array>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <iterator>
#include <stdexcept>
#include <string>
#include <string_view>
// NOLINTNEXTLINE(misc-include-cleaner): macOS SDK model: <sys/wait.h> provides waitpid it cannot map
#include <sys/wait.h>
#include <type_traits>
#include <unistd.h>
#include <utility>

static_assert(std::is_nothrow_move_constructible_v<mpmc::shm::channel>,
              "channel must be nothrow move constructible");
static_assert(std::is_nothrow_move_assignable_v<mpmc::shm::channel>,
              "channel must be nothrow move assignable");
static_assert(!std::is_copy_constructible_v<mpmc::shm::channel>,
              "channel must be move-only");
static_assert(!std::is_copy_assignable_v<mpmc::shm::channel>,
              "channel must be move-only");
static_assert(std::is_nothrow_destructible_v<mpmc::shm::channel>,
              "channel destructor must be noexcept");

static_assert(std::is_nothrow_move_constructible_v<mpmc::shm::message>,
              "message must be nothrow move constructible");
static_assert(std::is_nothrow_move_assignable_v<mpmc::shm::message>,
              "message must be nothrow move assignable");
static_assert(!std::is_copy_constructible_v<mpmc::shm::message>,
              "message must be move-only");
static_assert(!std::is_copy_assignable_v<mpmc::shm::message>,
              "message must be move-only");
static_assert(std::is_nothrow_destructible_v<mpmc::shm::message>,
              "message destructor must be noexcept");
static_assert(noexcept(std::declval<mpmc::shm::message &>().release()),
              "checked release must not throw");
static_assert(noexcept(std::declval<mpmc::shm::message &>().requeue()),
              "checked requeue must not throw");
static_assert(noexcept(mpmc::shm::channel::remove_if_generation(
                  std::declval<std::string_view>(),
                  std::declval<mpmc::shm::nonce>())),
              "remove_if_generation must not throw");
static_assert(noexcept(mpmc::shm::atomic_backend_class()),
              "backend observation must not throw");

static_assert(noexcept(std::declval<mpmc::shm::channel &>().try_send(
                  std::declval<const void *>(), 0)),
              "try_send must not throw");
static_assert(noexcept(std::declval<mpmc::shm::channel &>().try_send(
                  std::declval<std::string_view>())),
              "try_send(string_view) must not throw");
static_assert(noexcept(std::declval<mpmc::shm::channel &>().try_recv(
                  std::declval<mpmc::shm::message &>())),
              "try_recv must not throw");
static_assert(noexcept(std::declval<mpmc::shm::channel &>().capacity()),
              "capacity must not throw");
static_assert(noexcept(mpmc::shm::channel::remove(std::string_view{})),
              "remove must not throw");

namespace {

struct test_counters {
  static inline int failures = 0;
  static inline int name_counter = 0;
};

constexpr std::size_t kNameBufferBytes = 160;
constexpr std::uint64_t kStandardSlots = 4;
constexpr std::uint64_t kStandardSlotBytes = 64;
constexpr std::uint64_t kInvalidSlots = 3;
constexpr std::uint64_t kTwoSlots = 2;
constexpr std::uint64_t kSmallSlotBytes = 32;
constexpr std::uint64_t kTinySlotBytes = 16;
constexpr std::uint64_t kMinSlotBytes = 8;
constexpr std::uint64_t kWrapSlots = 8;
constexpr std::uint64_t kWrapSlotBytes = 16;
constexpr std::uint64_t kWrapValues = 8;
constexpr std::uint64_t kWrapRounds = 200;
constexpr std::size_t kShortNameBytes = 5;
constexpr int kExceptionValue = 7;

/* A failed diagnostic write would hide the failure itself; stop instead. */
void require_write(int result) {
  if (result < 0) {
    std::abort();
  }
}

void write_text(const std::string &message) {
  require_write(std::fputs(message.c_str(), stderr));
}

void report_failure(const char *file, int line, const char *expression) {
  std::string message = "FAIL ";
  message += file;
  message += ':';
  message += std::to_string(line);
  message += ": ";
  message += expression;
  message += '\n';
  write_text(message);
}

void report_status_failure(const char *file, int line, const char *expression,
                           mpmc::shm::status status,
                           mpmc::shm::status expected) {
  std::string message = "FAIL ";
  message += file;
  message += ':';
  message += std::to_string(line);
  message += ": ";
  message += expression;
  message += " = ";
  message += std::to_string(static_cast<int>(status));
  message += " (";
  message += mpmc::shm::strerror(status);
  message += "), expected ";
  message += std::to_string(static_cast<int>(expected));
  message += " (";
  message += mpmc::shm::strerror(expected);
  message += ")\n";
  write_text(message);
}

/* Report and stop: a failed check invalidates every later prerequisite, and
 * `std::abort()` makes that path visibly non-continuing to static analysis. */
// NOLINTNEXTLINE(cppcoreguidelines-macro-usage): assertion macro preserves __FILE__, __LINE__, and expression text; C++17 has no source_location
#define CHECK(cond)                                                            \
  [&] {                                                                        \
    if (!(cond)) {                                                             \
      report_failure(__FILE__, __LINE__, #cond);                               \
      ++test_counters::failures;                                               \
      std::abort();                                                            \
    }                                                                          \
  }()

// NOLINTNEXTLINE(cppcoreguidelines-macro-usage): assertion macro preserves __FILE__, __LINE__, and expression text; C++17 has no source_location
#define CHECK_STATUS(expr, expected)                                           \
  [&] {                                                                        \
    const mpmc::shm::status status_ = (expr);                                  \
    if (status_ != (expected)) {                                               \
      report_status_failure(__FILE__, __LINE__, #expr, status_, expected);     \
      ++test_counters::failures;                                               \
      std::abort();                                                            \
    }                                                                          \
  }()

auto make_name(const char *tag) -> std::string {
  std::string name = "shm-cpp-";
  name += std::to_string(static_cast<std::int64_t>(getpid()));
  name += '-';
  name += std::to_string(++test_counters::name_counter);
  name += '-';
  name += tag;
  if (name.size() >= kNameBufferBytes) {
    std::abort();
  }
  return name;
}

auto make_config(std::uint64_t slots,
                 std::uint64_t slot_size) -> mpmc::shm::config {
  return mpmc::shm::config{slots, slot_size, mpmc::shm::peers::same_uid};
}

void cleanup(const std::string &name) {
  (void)mpmc::shm::channel::remove(name);
}

template <typename F>
void expect_error(mpmc::shm::status expected, F &&callback) {
  try {
    std::forward<F>(callback)();
    std::string message = "FAIL: expected error ";
    message += std::to_string(static_cast<int>(expected));
    message += " (";
    message += mpmc::shm::strerror(expected);
    message += "), none thrown\n";
    write_text(message);
    ++test_counters::failures;
  } catch (const mpmc::shm::error &e) {
    if (e.code() != expected) {
      std::string message = "FAIL: error code ";
      message += std::to_string(static_cast<int>(e.code()));
      message += " (";
      message += e.what();
      message += "), expected ";
      message += std::to_string(static_cast<int>(expected));
      message += " (";
      message += mpmc::shm::strerror(expected);
      message += ")\n";
      write_text(message);
      ++test_counters::failures;
    }
    if (std::strcmp(e.what(), mpmc::shm::strerror(expected)) != 0) {
      std::string message = "FAIL: error text '";
      message += e.what();
      message += "', expected '";
      message += mpmc::shm::strerror(expected);
      message += "'\n";
      write_text(message);
      ++test_counters::failures;
    }
  } catch (const std::exception &e) {
    std::string message = "FAIL: wrong exception type: ";
    message += e.what();
    message += '\n';
    write_text(message);
    ++test_counters::failures;
  }
}

template <typename F> void run_test(const char *name, F &&callback) {
  try {
    std::forward<F>(callback)();
  } catch (const std::exception &e) {
    std::string message = "FAIL ";
    message += name;
    message += ": unexpected exception: ";
    message += e.what();
    message += '\n';
    write_text(message);
    ++test_counters::failures;
  }
}

void test_validation() {
  const mpmc::shm::config config =
      make_config(kStandardSlots, kStandardSlotBytes);

  expect_error(mpmc::shm::status::invalid_name,
               [&] { (void)mpmc::shm::channel::connect("", config); });
  expect_error(mpmc::shm::status::invalid_name,
               [&] { (void)mpmc::shm::channel::connect("a/b", config); });
  expect_error(mpmc::shm::status::invalid_name,
               [&] { (void)mpmc::shm::channel::connect(".", config); });
  expect_error(mpmc::shm::status::invalid_name,
               [&] { (void)mpmc::shm::channel::connect("..", config); });
  expect_error(mpmc::shm::status::invalid_name, [&] {
    (void)mpmc::shm::channel::connect(std::string(MPMC_SHM_NAME_MAX + 1, 'a'),
                                      config);
  });
  expect_error(mpmc::shm::status::invalid_name, [&] {
    (void)mpmc::shm::channel::connect(
        std::string_view("ab\0cd", kShortNameBytes), config);
  });

  const std::string name = make_name("validation");
  expect_error(mpmc::shm::status::trust_not_declared, [&] {
    (void)mpmc::shm::channel::connect(
        name, {kStandardSlots, kStandardSlotBytes, mpmc::shm::peers::none});
  });
  expect_error(mpmc::shm::status::invalid_config, [&] {
    (void)mpmc::shm::channel::connect(
        name, make_config(kInvalidSlots, kStandardSlotBytes));
  });
  expect_error(mpmc::shm::status::invalid_config, [&] {
    (void)mpmc::shm::channel::connect(name, make_config(kStandardSlots, 0));
  });
  expect_error(mpmc::shm::status::invalid_config, [&] {
    (void)mpmc::shm::channel::connect(
        name, make_config(4, MPMC_SHM_MAX_SLOT_SIZE + 1));
  });

  {
    auto channel = mpmc::shm::channel::connect(name, config);
    CHECK(channel.capacity() == 4);
    CHECK(channel.slot_size() == 64);
    const mpmc::shm::nonce generation = channel.generation();
    // NOLINTNEXTLINE(readability-simplify-boolean-expr): CHECK() negates it.
    CHECK(generation.lo != 0 || generation.hi != 0);
  }

  CHECK_STATUS(mpmc::shm::channel::remove(name), mpmc::shm::status::not_found);
  CHECK_STATUS(mpmc::shm::channel::remove(""), mpmc::shm::status::invalid_name);
  CHECK_STATUS(mpmc::shm::channel::remove("a/b"),
               mpmc::shm::status::invalid_name);
  CHECK_STATUS(mpmc::shm::channel::remove(make_name("missing")),
               mpmc::shm::status::not_found);
  CHECK(std::strcmp(mpmc::shm::strerror(mpmc::shm::status::ok), "ok") == 0);
}

void send_initial_messages(mpmc::shm::channel &channel) {
  CHECK_STATUS(channel.try_send("hello", 5), mpmc::shm::status::ok);
  CHECK_STATUS(channel.try_send(std::string_view("world")),
               mpmc::shm::status::ok);
  CHECK_STATUS(channel.try_send(nullptr, 0), mpmc::shm::status::ok);

  std::array<std::uint8_t, 65> too_large{};
  CHECK_STATUS(channel.try_send(too_large.data(), too_large.size()),
               mpmc::shm::status::too_large);
  CHECK_STATUS(channel.try_send("four", 4), mpmc::shm::status::ok);
  const std::uint64_t zero = 0;
  CHECK_STATUS(channel.try_send(&zero, sizeof(zero)),
               mpmc::shm::status::no_buffer);
}

void check_first_content(const mpmc::shm::message &first) {
  CHECK(first.valid());
  CHECK(first.size() == 5);
  CHECK(first.data() != nullptr);
  CHECK(std::memcmp(first.data(), "hello", 5) == 0);
}

void check_received_first(mpmc::shm::channel &channel) {
  mpmc::shm::message first;
  CHECK_STATUS(channel.try_recv(first), mpmc::shm::status::ok);
  check_first_content(first);
  CHECK(first[0] == 'h');
  CHECK(first[4] == 'o');
  CHECK(std::next(first.begin(), 5) == first.end());
  CHECK(!first.empty());
}

void check_received_second(mpmc::shm::channel &channel) {
  mpmc::shm::message second;
  CHECK_STATUS(channel.try_recv(second), mpmc::shm::status::ok);
  CHECK(std::string(second.begin(), second.end()) == "world");
}

void check_received_empty(mpmc::shm::channel &channel) {
  mpmc::shm::message empty;
  CHECK_STATUS(channel.try_recv(empty), mpmc::shm::status::ok);
  CHECK(empty.valid());
  CHECK(empty.empty());
  CHECK(empty.data() != nullptr);
  CHECK(empty.begin() == empty.end());
}

void check_received_fourth(mpmc::shm::channel &channel) {
  mpmc::shm::message fourth;
  CHECK_STATUS(channel.try_recv(fourth), mpmc::shm::status::ok);
  CHECK(std::string(fourth.begin(), fourth.end()) == "four");
}

void check_channel_empty(mpmc::shm::channel &channel) {
  mpmc::shm::message none;
  CHECK_STATUS(channel.try_recv(none), mpmc::shm::status::empty);
  CHECK(!none.valid());
  CHECK(none.empty());
  CHECK(none.data() == nullptr);
  CHECK(none.begin() == none.end());
}

void test_send_receive() {
  const std::string name = make_name("send");
  {
    auto channel = mpmc::shm::channel::connect(
        name, make_config(kStandardSlots, kStandardSlotBytes));
    send_initial_messages(channel);
    check_received_first(channel);
    check_received_second(channel);
    check_received_empty(channel);
    check_received_fourth(channel);
    check_channel_empty(channel);
  }
  cleanup(name);
}

void check_payload_callback(mpmc::shm::channel &channel) {
  std::uint64_t seen_capacity = 0;
  CHECK_STATUS(channel.send_with([&](std::uint8_t *buffer,
                                     std::uint64_t capacity) -> std::uint64_t {
    seen_capacity = capacity;
    std::memcpy(buffer, "zero-copy", 9);
    return 9;
  }),
               mpmc::shm::status::ok);
  CHECK(seen_capacity == 32);
  mpmc::shm::message msg;
  CHECK_STATUS(channel.try_recv(msg), mpmc::shm::status::ok);
  CHECK(std::string(msg.begin(), msg.end()) == "zero-copy");
}

void check_zero_length_callback(mpmc::shm::channel &channel) {
  CHECK_STATUS(
      channel.send_with(
          [](std::uint8_t *, std::uint64_t) -> std::uint64_t { return 0; }),
      mpmc::shm::status::ok);
  mpmc::shm::message msg;
  CHECK_STATUS(channel.try_recv(msg), mpmc::shm::status::ok);
  CHECK(msg.empty());
  CHECK(msg.data() != nullptr);
}

void check_runtime_exception_callback(mpmc::shm::channel &channel) {
  bool caught = false;
  try {
    (void)channel.send_with([](std::uint8_t *, std::uint64_t) -> std::uint64_t {
      throw std::runtime_error("callback failed");
    });
  } catch (const std::runtime_error &e) {
    caught = std::string(e.what()) == "callback failed";
  }
  CHECK(caught);
  mpmc::shm::message msg;
  CHECK_STATUS(channel.try_recv(msg), mpmc::shm::status::empty);
}

void check_int_exception_callback(mpmc::shm::channel &channel) {
  bool int_caught = false;
  try {
    (void)channel.send_with(
        // NOLINTNEXTLINE(bugprone-std-exception-baseclass, hicpp-exception-baseclass): deliberately non-std exception tests propagation and cleanup
        [](std::uint8_t *, std::uint64_t) -> std::uint64_t {
          // NOLINTNEXTLINE(cert-err09-cpp, cert-err61-cpp, misc-throw-by-value-catch-by-reference, hicpp-exception-baseclass): deliberately non-std exception tests propagation and cleanup
          throw kExceptionValue;
        });
  } catch (int value) {
    int_caught = value == kExceptionValue;
  }
  CHECK(int_caught);
  mpmc::shm::message msg;
  CHECK_STATUS(channel.try_recv(msg), mpmc::shm::status::empty);
}

void check_buffer_exhaustion(mpmc::shm::channel &channel) {
  /* The cancelled reservations are back on the free queue. */
  CHECK_STATUS(channel.try_send("a", 1), mpmc::shm::status::ok);
  CHECK_STATUS(channel.try_send("b", 1), mpmc::shm::status::ok);
  CHECK_STATUS(channel.try_send("c", 1), mpmc::shm::status::no_buffer);

  bool invoked = false;
  CHECK_STATUS(
      channel.send_with([&](std::uint8_t *, std::uint64_t) -> std::uint64_t {
        invoked = true;
        return 0;
      }),
      mpmc::shm::status::no_buffer);
  CHECK(!invoked);

  for (int i = 0; i < 2; ++i) {
    mpmc::shm::message msg;
    CHECK_STATUS(channel.try_recv(msg), mpmc::shm::status::ok);
  }
}

void check_length_error_callback(mpmc::shm::channel &channel) {
  bool caught = false;
  try {
    (void)channel.send_with(
        [](std::uint8_t *, std::uint64_t capacity) -> std::uint64_t {
          return capacity + 1;
        });
  } catch (const std::length_error &) {
    caught = true;
  }
  CHECK(caught);
  mpmc::shm::message msg;
  CHECK_STATUS(channel.try_recv(msg), mpmc::shm::status::empty);

  /* The too-long reservation is recycled as well. */
  CHECK_STATUS(channel.try_send("a", 1), mpmc::shm::status::ok);
  CHECK_STATUS(channel.try_send("b", 1), mpmc::shm::status::ok);
}

void test_send_with() {
  const std::string name = make_name("send-with");
  {
    auto channel = mpmc::shm::channel::connect(
        name, make_config(kTwoSlots, kSmallSlotBytes));
    check_payload_callback(channel);
    check_zero_length_callback(channel);
    check_runtime_exception_callback(channel);
    check_int_exception_callback(channel);
    check_buffer_exhaustion(channel);
    check_length_error_callback(channel);
  }
  cleanup(name);
}

struct message_state {
  mpmc::shm::message first;
  mpmc::shm::message second;
  mpmc::shm::message third;
  mpmc::shm::message fourth;
};

void receive_two(mpmc::shm::channel &channel, message_state &state) {
  CHECK_STATUS(channel.try_recv(state.first), mpmc::shm::status::ok);
  CHECK_STATUS(channel.try_recv(state.second), mpmc::shm::status::ok);
  CHECK(std::string(state.first.begin(), state.first.end()) == "first");
  CHECK(std::string(state.second.begin(), state.second.end()) == "second");
}

void check_duplicate_recv(mpmc::shm::channel &channel,
                          mpmc::shm::message &first) {
  const std::uint8_t *before = first.data();
  const std::uint64_t size_before = first.size();
  CHECK_STATUS(channel.try_recv(first), mpmc::shm::status::invalid);
  CHECK(first.valid());
  CHECK(first.data() == before);
  CHECK(first.size() == size_before);
}

void check_move_construct(message_state &state) {
  mpmc::shm::message moved(std::move(state.first));
  // NOLINTNEXTLINE(bugprone-use-after-move, hicpp-invalid-access-moved, clang-analyzer-cplusplus.Move): documented moved-from state
  CHECK(!state.first.valid());
  CHECK(state.first.empty());
  CHECK(moved.valid());
  CHECK(std::string(moved.begin(), moved.end()) == "first");
  state.third = std::move(moved);
}

void check_move_assign(message_state &state) {
  state.fourth = std::move(state.third);
  // NOLINTNEXTLINE(bugprone-use-after-move, hicpp-invalid-access-moved, clang-analyzer-cplusplus.Move): documented moved-from state
  CHECK(!state.third.valid());
  CHECK(state.fourth.valid());
  CHECK(std::string(state.fourth.begin(), state.fourth.end()) == "first");
}

void check_full_after_receives(mpmc::shm::channel &channel) {
  CHECK_STATUS(channel.try_send("x", 1), mpmc::shm::status::no_buffer);
}

void check_release_second(mpmc::shm::channel &channel, message_state &state) {
  state.second = std::move(state.fourth); /* releases "second", takes "first" */
  // NOLINTNEXTLINE(bugprone-use-after-move, hicpp-invalid-access-moved, clang-analyzer-cplusplus.Move): documented moved-from state
  CHECK(!state.fourth.valid());
  CHECK(std::string(state.second.begin(), state.second.end()) == "first");
  CHECK_STATUS(channel.try_send("x", 1), mpmc::shm::status::ok);
  CHECK_STATUS(channel.try_send("y", 1), mpmc::shm::status::no_buffer);
}

void check_destructor_release(mpmc::shm::channel &channel,
                              message_state &state) {
  {
    mpmc::shm::message released;
    released = std::move(state.second); /* released's destructor frees slot */
  }
  // NOLINTNEXTLINE(bugprone-use-after-move, hicpp-invalid-access-moved, clang-analyzer-cplusplus.Move): documented moved-from state
  CHECK(!state.second.valid());
  CHECK_STATUS(channel.try_send("y", 1), mpmc::shm::status::ok);
}

void check_explicit_release(mpmc::shm::channel &channel) {
  mpmc::shm::message message_x;
  CHECK_STATUS(channel.try_recv(message_x), mpmc::shm::status::ok);
  CHECK(std::string(message_x.begin(), message_x.end()) == "x");
  CHECK_STATUS(message_x.release(), mpmc::shm::status::ok);
  CHECK(!message_x.valid());
  CHECK_STATUS(message_x.release(), mpmc::shm::status::invalid);
  CHECK_STATUS(channel.try_send("z", 1), mpmc::shm::status::ok);
  mpmc::shm::message message_y;
  CHECK_STATUS(channel.try_recv(message_y), mpmc::shm::status::ok);
  CHECK(std::string(message_y.begin(), message_y.end()) == "y");
}

void test_messages() {
  const std::string name = make_name("messages");
  {
    auto channel = mpmc::shm::channel::connect(
        name, make_config(kTwoSlots, kTinySlotBytes));
    CHECK_STATUS(channel.try_send("first", 5), mpmc::shm::status::ok);
    CHECK_STATUS(channel.try_send("second", 6), mpmc::shm::status::ok);

    message_state state;
    receive_two(channel, state);
    check_duplicate_recv(channel, state.first);
    check_move_construct(state);
    check_move_assign(state);
    check_full_after_receives(channel);
    check_release_second(channel, state);
    check_destructor_release(channel, state);
    check_explicit_release(channel);
  }
  cleanup(name);
}

auto requeue_alpha(mpmc::shm::channel &channel) -> const std::uint8_t * {
  CHECK_STATUS(channel.try_send("alpha", 5), mpmc::shm::status::ok);
  CHECK_STATUS(channel.try_send("beta", 4), mpmc::shm::status::ok);

  mpmc::shm::message alpha;
  CHECK_STATUS(channel.try_recv(alpha), mpmc::shm::status::ok);
  const std::uint8_t *const original_data = alpha.data();
  CHECK(std::string(alpha.begin(), alpha.end()) == "alpha");
  CHECK_STATUS(alpha.requeue(), mpmc::shm::status::ok);
  CHECK(!alpha.valid());
  CHECK(alpha.empty());
  CHECK_STATUS(alpha.requeue(), mpmc::shm::status::invalid);
  return original_data;
}

void check_beta_after_requeue(mpmc::shm::channel &channel) {
  /* Requeue is a new publication event: beta is first, alpha is last. */
  mpmc::shm::message beta;
  CHECK_STATUS(channel.try_recv(beta), mpmc::shm::status::ok);
  CHECK(std::string(beta.begin(), beta.end()) == "beta");
  CHECK_STATUS(beta.release(), mpmc::shm::status::ok);
}

void check_alpha_after_requeue(mpmc::shm::channel &channel,
                               const std::uint8_t *original_data) {
  mpmc::shm::message again;
  CHECK_STATUS(channel.try_recv(again), mpmc::shm::status::ok);
  CHECK(again.data() == original_data);
  CHECK(std::string(again.begin(), again.end()) == "alpha");
  CHECK_STATUS(again.release(), mpmc::shm::status::ok);
}

void requeue_empty(mpmc::shm::channel &channel) {
  CHECK_STATUS(channel.try_send(nullptr, 0), mpmc::shm::status::ok);
  mpmc::shm::message empty;
  CHECK_STATUS(channel.try_recv(empty), mpmc::shm::status::ok);
  CHECK(empty.valid());
  CHECK(empty.empty());
  CHECK_STATUS(empty.requeue(), mpmc::shm::status::ok);
  CHECK(!empty.valid());
}

void check_empty_requeued(mpmc::shm::channel &channel) {
  mpmc::shm::message empty_again;
  CHECK_STATUS(channel.try_recv(empty_again), mpmc::shm::status::ok);
  CHECK(empty_again.valid());
  CHECK(empty_again.empty());
  CHECK_STATUS(empty_again.release(), mpmc::shm::status::ok);
}

void check_empty_requeue(mpmc::shm::channel &channel) {
  requeue_empty(channel);
  check_empty_requeued(channel);
}

void check_retired_requeue(mpmc::shm::channel &channel,
                           const std::string &name) {
  /* Requeue is allowed after retirement, like release. */
  CHECK_STATUS(channel.try_send("retired", 7), mpmc::shm::status::ok);
  mpmc::shm::message retired;
  CHECK_STATUS(channel.try_recv(retired), mpmc::shm::status::ok);
  CHECK_STATUS(mpmc::shm::channel::remove(name), mpmc::shm::status::ok);
  CHECK_STATUS(retired.requeue(), mpmc::shm::status::ok);
  mpmc::shm::message after_remove;
  CHECK_STATUS(channel.try_recv(after_remove), mpmc::shm::status::ok);
  CHECK(std::string(after_remove.begin(), after_remove.end()) == "retired");
  CHECK_STATUS(after_remove.release(), mpmc::shm::status::ok);
  mpmc::shm::message removed;
  CHECK_STATUS(channel.try_recv(removed), mpmc::shm::status::removed);
}

void test_message_requeue() {
  const std::string name = make_name("requeue");
  {
    auto channel = mpmc::shm::channel::connect(
        name, make_config(kStandardSlots, kStandardSlotBytes));
    const std::uint8_t *const original_data = requeue_alpha(channel);
    check_beta_after_requeue(channel);
    check_alpha_after_requeue(channel, original_data);
    check_empty_requeue(channel);
    check_retired_requeue(channel, name);
  }
  cleanup(name);
}

void check_replacement_generation(const std::string &name,
                                  mpmc::shm::nonce old_generation) {
  auto replacement = mpmc::shm::channel::connect(
      name, make_config(kStandardSlots, kTinySlotBytes));
  const mpmc::shm::nonce new_generation = replacement.generation();
  CHECK(new_generation != old_generation);
  CHECK_STATUS(mpmc::shm::channel::remove_if_generation(name, old_generation),
               mpmc::shm::status::mismatch);
  CHECK_STATUS(replacement.try_send("alive", 5), mpmc::shm::status::ok);
  mpmc::shm::message alive;
  CHECK_STATUS(replacement.try_recv(alive), mpmc::shm::status::ok);
  CHECK(std::string(alive.begin(), alive.end()) == "alive");
  CHECK_STATUS(mpmc::shm::channel::remove_if_generation(name, new_generation),
               mpmc::shm::status::ok);
}

void test_generation_fenced_remove() {
  const std::string name = make_name("generation");
  mpmc::shm::nonce old_generation;
  {
    auto channel = mpmc::shm::channel::connect(
        name, make_config(kStandardSlots, kTinySlotBytes));
    old_generation = channel.generation();
    // NOLINTNEXTLINE(readability-simplify-boolean-expr): CHECK() negates it.
    CHECK(old_generation.lo != 0 || old_generation.hi != 0);
    CHECK_STATUS(mpmc::shm::channel::remove_if_generation(name, old_generation),
                 mpmc::shm::status::ok);
  }
  check_replacement_generation(name, old_generation);
  CHECK_STATUS(mpmc::shm::channel::remove_if_generation(name, old_generation),
               mpmc::shm::status::not_found);
  CHECK_STATUS(mpmc::shm::channel::remove_if_generation("", old_generation),
               mpmc::shm::status::invalid_name);
  CHECK_STATUS(mpmc::shm::channel::remove_if_generation(make_name("missing"),
                                                        old_generation),
               mpmc::shm::status::not_found);
  cleanup(name);
}

void test_atomic_backend() {
  const mpmc::shm::atomic_backend backend = mpmc::shm::atomic_backend_class();
  CHECK(backend != mpmc::shm::atomic_backend::unavailable);
  CHECK(static_cast<int>(backend) ==
        static_cast<int>(mpmc_shm_atomic_backend_class()));
}

auto connect_moved_channel(const std::string &name) -> mpmc::shm::channel {
  auto channel_a = mpmc::shm::channel::connect(
      name, make_config(kStandardSlots, kMinSlotBytes));
  CHECK_STATUS(channel_a.try_send("a", 1), mpmc::shm::status::ok);

  mpmc::shm::channel moved(std::move(channel_a));
  // NOLINTNEXTLINE(bugprone-use-after-move, hicpp-invalid-access-moved, clang-analyzer-cplusplus.Move): documented moved-from state
  CHECK(channel_a.capacity() == 0);
  CHECK(channel_a.slot_size() == 0);
  CHECK(channel_a.generation() == mpmc::shm::nonce{});
  CHECK_STATUS(channel_a.try_send("x", 1), mpmc::shm::status::invalid);
  CHECK(moved.capacity() == 4);
  return moved;
}

auto assign_moved_channel(const std::string &name,
                          mpmc::shm::channel &moved) -> mpmc::shm::channel {
  auto channel_b =
      mpmc::shm::channel::connect(name, make_config(kTwoSlots, kMinSlotBytes));
  channel_b = std::move(moved);
  // NOLINTNEXTLINE(bugprone-use-after-move, hicpp-invalid-access-moved, clang-analyzer-cplusplus.Move): documented moved-from state
  CHECK(moved.capacity() == 0);
  CHECK(channel_b.capacity() == 4);
  CHECK_STATUS(channel_b.try_send("b", 1), mpmc::shm::status::ok);
  CHECK_STATUS(channel_b.try_send("c", 1), mpmc::shm::status::ok);
  return channel_b;
}

void check_assigned_messages(mpmc::shm::channel &channel) {
  mpmc::shm::message first;
  CHECK_STATUS(channel.try_recv(first), mpmc::shm::status::ok);
  CHECK(std::string(first.begin(), first.end()) == "a");
  mpmc::shm::message second;
  CHECK_STATUS(channel.try_recv(second), mpmc::shm::status::ok);
  CHECK(std::string(second.begin(), second.end()) == "b");
  mpmc::shm::message third;
  CHECK_STATUS(channel.try_recv(third), mpmc::shm::status::ok);
  CHECK(std::string(third.begin(), third.end()) == "c");
}

void test_channel_move() {
  const std::string name_a = make_name("move-a");
  const std::string name_b = make_name("move-b");
  {
    auto moved = connect_moved_channel(name_a);
    auto channel_b = assign_moved_channel(name_b, moved);
    check_assigned_messages(channel_b);
  }
  cleanup(name_a);
  cleanup(name_b);
}

void send_wrap_round(mpmc::shm::channel &channel, std::uint64_t round) {
  for (std::uint64_t i = 0; i < kWrapValues; ++i) {
    const std::uint64_t value = round * kWrapValues + i;
    CHECK_STATUS(channel.try_send(&value, sizeof(value)),
                 mpmc::shm::status::ok);
  }
  const std::uint64_t zero = 0;
  CHECK_STATUS(channel.try_send(&zero, sizeof(zero)),
               mpmc::shm::status::no_buffer);
}

void drain_wrap_round(mpmc::shm::channel &channel, std::uint64_t round) {
  for (std::uint64_t i = 0; i < kWrapValues; ++i) {
    mpmc::shm::message msg;
    CHECK_STATUS(channel.try_recv(msg), mpmc::shm::status::ok);
    CHECK(msg.size() == sizeof(std::uint64_t));
    std::uint64_t value = 0;
    std::memcpy(&value, msg.data(), sizeof(value));
    CHECK(value == round * kWrapValues + i);
  }
  mpmc::shm::message msg;
  CHECK_STATUS(channel.try_recv(msg), mpmc::shm::status::empty);
}

void test_wraparound() {
  const std::string name = make_name("wrap");
  {
    auto channel = mpmc::shm::channel::connect(
        name, make_config(kWrapSlots, kWrapSlotBytes));
    for (std::uint64_t round = 0; round < kWrapRounds; ++round) {
      send_wrap_round(channel, round);
      drain_wrap_round(channel, round);
    }
  }
  cleanup(name);
}

void check_two_handles(mpmc::shm::channel &channel_a,
                       mpmc::shm::channel &channel_b, const std::string &name) {
  CHECK(channel_a.generation() == channel_b.generation());
  CHECK_STATUS(channel_a.try_send("one", 3), mpmc::shm::status::ok);
  CHECK_STATUS(channel_a.try_send("two", 3), mpmc::shm::status::ok);
  expect_error(mpmc::shm::status::mismatch, [&] {
    (void)mpmc::shm::channel::connect(name,
                                      make_config(kWrapSlots, kWrapSlotBytes));
  });
  CHECK_STATUS(mpmc::shm::channel::remove(name), mpmc::shm::status::ok);
  CHECK_STATUS(channel_a.try_send("late", 4), mpmc::shm::status::removed);
}

void check_removed_two(mpmc::shm::channel &channel) {
  mpmc::shm::message one;
  CHECK_STATUS(channel.try_recv(one), mpmc::shm::status::ok);
  CHECK(std::string(one.begin(), one.end()) == "one");
  mpmc::shm::message two;
  CHECK_STATUS(channel.try_recv(two), mpmc::shm::status::ok);
  CHECK(std::string(two.begin(), two.end()) == "two");
  mpmc::shm::message none;
  CHECK_STATUS(channel.try_recv(none), mpmc::shm::status::removed);
}

void test_two_handles_remove() {
  const std::string name = make_name("two");
  {
    auto channel_a = mpmc::shm::channel::connect(
        name, make_config(kStandardSlots, kTinySlotBytes));
    auto channel_b = mpmc::shm::channel::connect(
        name, make_config(kStandardSlots, kTinySlotBytes));
    check_two_handles(channel_a, channel_b, name);
    check_removed_two(channel_b);
  }
  CHECK_STATUS(mpmc::shm::channel::remove(name), mpmc::shm::status::not_found);
}

#if !defined(NDEBUG)
static void test_debug_close_with_live_message() {
  const std::string name = make_name("debug-close");
  const mpmc::shm::config config = make_config(kTwoSlots, kMinSlotBytes);

  const pid_t pid = fork();
  if (pid < 0) {
    ++test_counters::failures;
    return;
  }
  if (pid == 0) {
    try {
      mpmc::shm::message live;
      {
        auto ch = mpmc::shm::channel::connect(name, config);
        if (ch.try_send("x", 1) != mpmc::shm::status::ok) {
          _exit(2);
        }
        if (ch.try_recv(live) != mpmc::shm::status::ok) {
          _exit(3);
        }
      } /* closing the channel with `live` alive must abort */
      _exit(0);
    } catch (...) {
      _exit(4);
    }
  }

  int child_status = 0;
  CHECK(waitpid(pid, &child_status, 0) == pid);
  CHECK(WIFSIGNALED(child_status));
  if (WIFSIGNALED(child_status)) {
    CHECK(WTERMSIG(child_status) == SIGABRT);
  }
  cleanup(name);
}
#endif

} // namespace

auto main() -> int {
  run_test("validation", test_validation);
  run_test("send_receive", test_send_receive);
  run_test("send_with", test_send_with);
  run_test("messages", test_messages);
  run_test("message_requeue", test_message_requeue);
  run_test("generation_fenced_remove", test_generation_fenced_remove);
  run_test("atomic_backend", test_atomic_backend);
  run_test("channel_move", test_channel_move);
  run_test("wraparound", test_wraparound);
  run_test("two_handles_remove", test_two_handles_remove);
#if !defined(NDEBUG)
  run_test("debug_close_with_live_message", test_debug_close_with_live_message);
#endif

  if (test_counters::failures != 0) {
    write_text(std::to_string(test_counters::failures) +
               " shm C++ failure(s)\n");
    return 1;
  }
  std::puts("shm_cpp: ok");
  return 0;
}
