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
 *
 * AAA exception: expect_error is a fault-table assertion helper, so each
 * validation probe is one self-contained fault case that asserts its own
 * outcome.  The wraparound and fork-abort scenarios are stress and
 * fault-injection cases: every round records its outcomes before the helper
 * asserts them, and the child process reports its abort through waitpid.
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
// NOLINTNEXTLINE(misc-include-cleaner): macOS SDK model: <sys/types.h> provides pid_t it cannot map
#include <sys/types.h>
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
constexpr std::size_t kTooLargeBytes = 65;
constexpr std::size_t kZeroCopyBytes = 9;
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

/*
 * LLVM's instrumented runtime registers its profile writer with atexit, so a
 * process that calls abort() normally loses its counters.  The child process
 * in the debug close check dies by SIGABRT on purpose.  Interpose abort() so a
 * short-lived helper process exits normally and writes the profile copy before
 * the real process terminates by signal.  The waitpid keeps the write complete
 * before the observer sees the signal.
 */
} // namespace

extern "C" void abort() {
  // NOLINTNEXTLINE(concurrency-mt-unsafe, misc-include-cleaner): the replacement runs in single-threaded diagnostic code and the SDK model cannot map pid_t
  const pid_t writer = fork();
  if (writer == 0) {
    // NOLINTNEXTLINE(concurrency-mt-unsafe): single-threaded fork child exits to flush its profile
    std::exit(0);
  }
  if (writer > 0) {
    int helper_status = 0;
    // NOLINTNEXTLINE(cert-err33-c): the helper status is intentionally ignored
    (void)waitpid(writer, &helper_status, 0);
  }
  // NOLINTNEXTLINE(cert-err33-c): the signal disposition is set unconditionally
  std::signal(SIGABRT, SIG_DFL);
  // NOLINTNEXTLINE(cert-err33-c): the process is terminating either way
  std::raise(SIGABRT);
  std::_Exit(1);
}

namespace {

void self_move_assign(mpmc::shm::channel &destination,
                      mpmc::shm::channel &source) {
  destination = std::move(source);
}

void self_move_assign(mpmc::shm::message &destination,
                      mpmc::shm::message &source) {
  destination = std::move(source);
}

void test_validation() {
  const mpmc::shm::config config =
      make_config(kStandardSlots, kStandardSlotBytes);

  /* Fault table: every probe asserts its own expected status. */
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

  std::uint64_t capacity = 0;
  std::uint64_t slot_size = 0;
  mpmc::shm::nonce generation{};
  {
    auto channel = mpmc::shm::channel::connect(name, config);
    capacity = channel.capacity();
    slot_size = channel.slot_size();
    generation = channel.generation();
  }

  const mpmc::shm::status removed = mpmc::shm::channel::remove(name);
  const mpmc::shm::status empty_name = mpmc::shm::channel::remove("");
  const mpmc::shm::status slash_name = mpmc::shm::channel::remove("a/b");
  const mpmc::shm::status missing =
      mpmc::shm::channel::remove(make_name("missing"));
  const char *const ok_text = mpmc::shm::strerror(mpmc::shm::status::ok);

  CHECK(capacity == 4);
  CHECK(slot_size == 64);
  // NOLINTNEXTLINE(readability-simplify-boolean-expr): CHECK() negates it.
  CHECK(generation.lo != 0 || generation.hi != 0);
  CHECK_STATUS(removed, mpmc::shm::status::not_found);
  CHECK_STATUS(empty_name, mpmc::shm::status::invalid_name);
  CHECK_STATUS(slash_name, mpmc::shm::status::invalid_name);
  CHECK_STATUS(missing, mpmc::shm::status::not_found);
  CHECK(std::strcmp(ok_text, "ok") == 0);
}

void send_initial_messages(mpmc::shm::channel &channel) {
  std::array<std::uint8_t, kTooLargeBytes> too_large{};
  const std::uint64_t zero = 0;
  const mpmc::shm::status hello = channel.try_send("hello", 5);
  const mpmc::shm::status world = channel.try_send(std::string_view("world"));
  const mpmc::shm::status empty = channel.try_send(nullptr, 0);
  const mpmc::shm::status oversized =
      channel.try_send(too_large.data(), too_large.size());
  const mpmc::shm::status four = channel.try_send("four", 4);
  const mpmc::shm::status full = channel.try_send(&zero, sizeof(zero));

  CHECK_STATUS(hello, mpmc::shm::status::ok);
  CHECK_STATUS(world, mpmc::shm::status::ok);
  CHECK_STATUS(empty, mpmc::shm::status::ok);
  CHECK_STATUS(oversized, mpmc::shm::status::too_large);
  CHECK_STATUS(four, mpmc::shm::status::ok);
  CHECK_STATUS(full, mpmc::shm::status::no_buffer);
}

void check_first_content(const mpmc::shm::message &first) {
  CHECK(first.valid());
  CHECK(first.size() == 5);
  CHECK(first.data() != nullptr);
  CHECK(std::memcmp(first.data(), "hello", 5) == 0);
}

void check_received_first(mpmc::shm::channel &channel) {
  mpmc::shm::message first;
  const mpmc::shm::status received = channel.try_recv(first);
  const std::uint8_t *const data = first.data();
  const bool head_ok = data != nullptr && first[0] == 'h';
  const bool tail_ok = data != nullptr && first[4] == 'o';
  const bool end_ok =
      data != nullptr && std::next(first.begin(), 5) == first.end();
  const bool not_empty = !first.empty();

  CHECK_STATUS(received, mpmc::shm::status::ok);
  check_first_content(first);
  CHECK(head_ok);
  CHECK(tail_ok);
  CHECK(end_ok);
  CHECK(not_empty);
}

void check_received_second(mpmc::shm::channel &channel) {
  mpmc::shm::message second;
  const mpmc::shm::status received = channel.try_recv(second);
  std::string text;
  if (second.data() != nullptr) {
    text.assign(second.begin(), second.end());
  }

  CHECK_STATUS(received, mpmc::shm::status::ok);
  CHECK(text == "world");
}

void check_received_empty(mpmc::shm::channel &channel) {
  mpmc::shm::message empty;
  const mpmc::shm::status received = channel.try_recv(empty);
  const bool valid = empty.valid();
  const bool zero_length = empty.empty();
  const std::uint8_t *const data = empty.data();
  const bool begin_is_end = empty.begin() == empty.end();

  CHECK_STATUS(received, mpmc::shm::status::ok);
  CHECK(valid);
  CHECK(zero_length);
  CHECK(data != nullptr);
  CHECK(begin_is_end);
}

void check_received_fourth(mpmc::shm::channel &channel) {
  mpmc::shm::message fourth;
  const mpmc::shm::status received = channel.try_recv(fourth);
  std::string text;
  if (fourth.data() != nullptr) {
    text.assign(fourth.begin(), fourth.end());
  }

  CHECK_STATUS(received, mpmc::shm::status::ok);
  CHECK(text == "four");
}

void check_channel_empty(mpmc::shm::channel &channel) {
  mpmc::shm::message none;
  const mpmc::shm::status received = channel.try_recv(none);
  const bool valid = none.valid();
  const bool zero_length = none.empty();
  const std::uint8_t *const data = none.data();
  const bool begin_is_end = none.begin() == none.end();

  CHECK_STATUS(received, mpmc::shm::status::empty);
  CHECK(!valid);
  CHECK(zero_length);
  CHECK(data == nullptr);
  CHECK(begin_is_end);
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
  const mpmc::shm::status sent = channel.send_with(
      [&](std::uint8_t *buffer, std::uint64_t capacity) -> std::uint64_t {
        seen_capacity = capacity;
        std::memcpy(buffer, "zero-copy", kZeroCopyBytes);
        return kZeroCopyBytes;
      });
  mpmc::shm::message msg;
  const mpmc::shm::status received = channel.try_recv(msg);
  std::string text;
  if (msg.data() != nullptr) {
    text.assign(msg.begin(), msg.end());
  }

  CHECK_STATUS(sent, mpmc::shm::status::ok);
  CHECK(seen_capacity == 32);
  CHECK_STATUS(received, mpmc::shm::status::ok);
  CHECK(text == "zero-copy");
}

void check_zero_length_callback(mpmc::shm::channel &channel) {
  const mpmc::shm::status sent = channel.send_with(
      [](std::uint8_t *, std::uint64_t) -> std::uint64_t { return 0; });
  mpmc::shm::message msg;
  const mpmc::shm::status received = channel.try_recv(msg);
  const bool zero_length = msg.empty();
  const std::uint8_t *const data = msg.data();

  CHECK_STATUS(sent, mpmc::shm::status::ok);
  CHECK_STATUS(received, mpmc::shm::status::ok);
  CHECK(zero_length);
  CHECK(data != nullptr);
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
  mpmc::shm::message msg;
  const mpmc::shm::status received = channel.try_recv(msg);

  CHECK(caught);
  CHECK_STATUS(received, mpmc::shm::status::empty);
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
  mpmc::shm::message msg;
  const mpmc::shm::status received = channel.try_recv(msg);

  CHECK(int_caught);
  CHECK_STATUS(received, mpmc::shm::status::empty);
}

void check_buffer_exhaustion(mpmc::shm::channel &channel) {
  const mpmc::shm::status sent_a = channel.try_send("a", 1);
  const mpmc::shm::status sent_b = channel.try_send("b", 1);
  const mpmc::shm::status sent_c = channel.try_send("c", 1);

  bool invoked = false;
  const mpmc::shm::status rejected =
      channel.send_with([&](std::uint8_t *, std::uint64_t) -> std::uint64_t {
        invoked = true;
        return 0;
      });

  mpmc::shm::message first_message;
  const mpmc::shm::status first_received = channel.try_recv(first_message);
  mpmc::shm::message second_message;
  const mpmc::shm::status second_received = channel.try_recv(second_message);

  CHECK_STATUS(sent_a, mpmc::shm::status::ok);
  CHECK_STATUS(sent_b, mpmc::shm::status::ok);
  CHECK_STATUS(sent_c, mpmc::shm::status::no_buffer);
  CHECK_STATUS(rejected, mpmc::shm::status::no_buffer);
  CHECK(!invoked);
  CHECK_STATUS(first_received, mpmc::shm::status::ok);
  CHECK_STATUS(second_received, mpmc::shm::status::ok);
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
  mpmc::shm::message msg;
  const mpmc::shm::status received = channel.try_recv(msg);

  /* The too-long reservation is recycled as well. */
  const mpmc::shm::status sent_a = channel.try_send("a", 1);
  const mpmc::shm::status sent_b = channel.try_send("b", 1);

  CHECK(caught);
  CHECK_STATUS(received, mpmc::shm::status::empty);
  CHECK_STATUS(sent_a, mpmc::shm::status::ok);
  CHECK_STATUS(sent_b, mpmc::shm::status::ok);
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
  const mpmc::shm::status first_received = channel.try_recv(state.first);
  const mpmc::shm::status second_received = channel.try_recv(state.second);
  std::string first_text;
  if (state.first.data() != nullptr) {
    first_text.assign(state.first.begin(), state.first.end());
  }
  std::string second_text;
  if (state.second.data() != nullptr) {
    second_text.assign(state.second.begin(), state.second.end());
  }

  CHECK_STATUS(first_received, mpmc::shm::status::ok);
  CHECK_STATUS(second_received, mpmc::shm::status::ok);
  CHECK(first_text == "first");
  CHECK(second_text == "second");
}

void check_duplicate_recv(mpmc::shm::channel &channel,
                          mpmc::shm::message &first) {
  const std::uint8_t *const before = first.data();
  const std::uint64_t size_before = first.size();
  const mpmc::shm::status received = channel.try_recv(first);
  const bool valid_after = first.valid();
  const std::uint8_t *const data_after = first.data();
  const std::uint64_t size_after = first.size();

  CHECK_STATUS(received, mpmc::shm::status::invalid);
  CHECK(valid_after);
  CHECK(data_after == before);
  CHECK(size_after == size_before);
}

void check_move_construct(message_state &state) {
  mpmc::shm::message moved(std::move(state.first));
  // NOLINTNEXTLINE(bugprone-use-after-move, hicpp-invalid-access-moved, clang-analyzer-cplusplus.Move): documented moved-from state
  const bool source_valid = state.first.valid();
  const bool source_empty = state.first.empty();
  const bool moved_valid = moved.valid();
  std::string moved_text;
  if (moved.data() != nullptr) {
    moved_text.assign(moved.begin(), moved.end());
  }
  state.third = std::move(moved);

  CHECK(!source_valid);
  CHECK(source_empty);
  CHECK(moved_valid);
  CHECK(moved_text == "first");
}

void check_move_assign(message_state &state) {
  state.fourth = std::move(state.third);
  // NOLINTNEXTLINE(bugprone-use-after-move, hicpp-invalid-access-moved, clang-analyzer-cplusplus.Move): documented moved-from state
  const bool third_valid = state.third.valid();
  const bool fourth_valid = state.fourth.valid();
  std::string fourth_text;
  if (state.fourth.data() != nullptr) {
    fourth_text.assign(state.fourth.begin(), state.fourth.end());
  }

  CHECK(!third_valid);
  CHECK(fourth_valid);
  CHECK(fourth_text == "first");
}

void check_full_after_receives(mpmc::shm::channel &channel) {
  const mpmc::shm::status sent = channel.try_send("x", 1);

  CHECK_STATUS(sent, mpmc::shm::status::no_buffer);
}

void check_release_second(mpmc::shm::channel &channel, message_state &state) {
  state.second = std::move(state.fourth); /* releases "second", takes "first" */
  // NOLINTNEXTLINE(bugprone-use-after-move, hicpp-invalid-access-moved, clang-analyzer-cplusplus.Move): documented moved-from state
  const bool fourth_valid = state.fourth.valid();
  std::string second_text;
  if (state.second.data() != nullptr) {
    second_text.assign(state.second.begin(), state.second.end());
  }
  const mpmc::shm::status sent_x = channel.try_send("x", 1);
  const mpmc::shm::status sent_y = channel.try_send("y", 1);

  CHECK(!fourth_valid);
  CHECK(second_text == "first");
  CHECK_STATUS(sent_x, mpmc::shm::status::ok);
  CHECK_STATUS(sent_y, mpmc::shm::status::no_buffer);
}

void check_destructor_release(mpmc::shm::channel &channel,
                              message_state &state) {
  {
    mpmc::shm::message released;
    released = std::move(state.second); /* released's destructor frees slot */
  }
  // NOLINTNEXTLINE(bugprone-use-after-move, hicpp-invalid-access-moved, clang-analyzer-cplusplus.Move): documented moved-from state
  const bool second_valid = state.second.valid();
  const mpmc::shm::status sent = channel.try_send("y", 1);

  CHECK(!second_valid);
  CHECK_STATUS(sent, mpmc::shm::status::ok);
}

void check_explicit_release(mpmc::shm::channel &channel) {
  mpmc::shm::message message_x;
  const mpmc::shm::status received_x = channel.try_recv(message_x);
  std::string text_x;
  if (message_x.data() != nullptr) {
    text_x.assign(message_x.begin(), message_x.end());
  }
  const mpmc::shm::status released_x = message_x.release();
  const bool valid_after_release = message_x.valid();
  const mpmc::shm::status released_again = message_x.release();
  const mpmc::shm::status sent_z = channel.try_send("z", 1);
  mpmc::shm::message message_y;
  const mpmc::shm::status received_y = channel.try_recv(message_y);
  std::string text_y;
  if (message_y.data() != nullptr) {
    text_y.assign(message_y.begin(), message_y.end());
  }

  CHECK_STATUS(received_x, mpmc::shm::status::ok);
  CHECK(text_x == "x");
  CHECK_STATUS(released_x, mpmc::shm::status::ok);
  CHECK(!valid_after_release);
  CHECK_STATUS(released_again, mpmc::shm::status::invalid);
  CHECK_STATUS(sent_z, mpmc::shm::status::ok);
  CHECK_STATUS(received_y, mpmc::shm::status::ok);
  CHECK(text_y == "y");
}

void test_messages() {
  const std::string name = make_name("messages");
  {
    auto channel = mpmc::shm::channel::connect(
        name, make_config(kTwoSlots, kTinySlotBytes));
    const mpmc::shm::status sent_first = channel.try_send("first", 5);
    const mpmc::shm::status sent_second = channel.try_send("second", 6);

    message_state state;
    receive_two(channel, state);
    check_duplicate_recv(channel, state.first);
    check_move_construct(state);
    check_move_assign(state);
    check_full_after_receives(channel);
    check_release_second(channel, state);
    check_destructor_release(channel, state);
    check_explicit_release(channel);

    CHECK_STATUS(sent_first, mpmc::shm::status::ok);
    CHECK_STATUS(sent_second, mpmc::shm::status::ok);
  }
  cleanup(name);
}

auto requeue_alpha(mpmc::shm::channel &channel) -> const std::uint8_t * {
  const mpmc::shm::status sent_alpha = channel.try_send("alpha", 5);
  const mpmc::shm::status sent_beta = channel.try_send("beta", 4);

  mpmc::shm::message alpha;
  const mpmc::shm::status received = channel.try_recv(alpha);
  const std::uint8_t *const original_data = alpha.data();
  std::string text;
  if (alpha.data() != nullptr) {
    text.assign(alpha.begin(), alpha.end());
  }
  const mpmc::shm::status requeued = alpha.requeue();
  const bool valid_after = alpha.valid();
  const bool empty_after = alpha.empty();
  const mpmc::shm::status requeued_again = alpha.requeue();

  CHECK_STATUS(sent_alpha, mpmc::shm::status::ok);
  CHECK_STATUS(sent_beta, mpmc::shm::status::ok);
  CHECK_STATUS(received, mpmc::shm::status::ok);
  CHECK(text == "alpha");
  CHECK_STATUS(requeued, mpmc::shm::status::ok);
  CHECK(!valid_after);
  CHECK(empty_after);
  CHECK_STATUS(requeued_again, mpmc::shm::status::invalid);
  return original_data;
}

void check_beta_after_requeue(mpmc::shm::channel &channel) {
  /* Requeue is a new publication event: beta is first, alpha is last. */
  mpmc::shm::message beta;
  const mpmc::shm::status received = channel.try_recv(beta);
  std::string text;
  if (beta.data() != nullptr) {
    text.assign(beta.begin(), beta.end());
  }
  const mpmc::shm::status released = beta.release();

  CHECK_STATUS(received, mpmc::shm::status::ok);
  CHECK(text == "beta");
  CHECK_STATUS(released, mpmc::shm::status::ok);
}

void check_alpha_after_requeue(mpmc::shm::channel &channel,
                               const std::uint8_t *original_data) {
  mpmc::shm::message again;
  const mpmc::shm::status received = channel.try_recv(again);
  const std::uint8_t *const data = again.data();
  std::string text;
  if (again.data() != nullptr) {
    text.assign(again.begin(), again.end());
  }
  const mpmc::shm::status released = again.release();

  CHECK_STATUS(received, mpmc::shm::status::ok);
  CHECK(data == original_data);
  CHECK(text == "alpha");
  CHECK_STATUS(released, mpmc::shm::status::ok);
}

void requeue_empty(mpmc::shm::channel &channel) {
  const mpmc::shm::status sent = channel.try_send(nullptr, 0);
  mpmc::shm::message empty;
  const mpmc::shm::status received = channel.try_recv(empty);
  const bool valid = empty.valid();
  const bool zero_length = empty.empty();
  const mpmc::shm::status requeued = empty.requeue();
  const bool valid_after = empty.valid();

  CHECK_STATUS(sent, mpmc::shm::status::ok);
  CHECK_STATUS(received, mpmc::shm::status::ok);
  CHECK(valid);
  CHECK(zero_length);
  CHECK_STATUS(requeued, mpmc::shm::status::ok);
  CHECK(!valid_after);
}

void check_empty_requeued(mpmc::shm::channel &channel) {
  mpmc::shm::message empty_again;
  const mpmc::shm::status received = channel.try_recv(empty_again);
  const bool valid = empty_again.valid();
  const bool zero_length = empty_again.empty();
  const mpmc::shm::status released = empty_again.release();

  CHECK_STATUS(received, mpmc::shm::status::ok);
  CHECK(valid);
  CHECK(zero_length);
  CHECK_STATUS(released, mpmc::shm::status::ok);
}

void check_empty_requeue(mpmc::shm::channel &channel) {
  requeue_empty(channel);
  check_empty_requeued(channel);
}

void check_retired_requeue(mpmc::shm::channel &channel,
                           const std::string &name) {
  /* Requeue is allowed after retirement, like release. */
  const mpmc::shm::status sent = channel.try_send("retired", 7);
  mpmc::shm::message retired;
  const mpmc::shm::status received = channel.try_recv(retired);
  const mpmc::shm::status removed = mpmc::shm::channel::remove(name);
  const mpmc::shm::status requeued = retired.requeue();
  mpmc::shm::message after_remove;
  const mpmc::shm::status received_after = channel.try_recv(after_remove);
  std::string text;
  if (after_remove.data() != nullptr) {
    text.assign(after_remove.begin(), after_remove.end());
  }
  const mpmc::shm::status released = after_remove.release();
  mpmc::shm::message removed_message;
  const mpmc::shm::status received_removed = channel.try_recv(removed_message);

  CHECK_STATUS(sent, mpmc::shm::status::ok);
  CHECK_STATUS(received, mpmc::shm::status::ok);
  CHECK_STATUS(removed, mpmc::shm::status::ok);
  CHECK_STATUS(requeued, mpmc::shm::status::ok);
  CHECK_STATUS(received_after, mpmc::shm::status::ok);
  CHECK(text == "retired");
  CHECK_STATUS(released, mpmc::shm::status::ok);
  CHECK_STATUS(received_removed, mpmc::shm::status::removed);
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
  const bool generation_changed = new_generation != old_generation;
  const mpmc::shm::status fenced_old =
      mpmc::shm::channel::remove_if_generation(name, old_generation);
  const mpmc::shm::status sent = replacement.try_send("alive", 5);
  mpmc::shm::message alive;
  const mpmc::shm::status received = replacement.try_recv(alive);
  std::string text;
  if (alive.data() != nullptr) {
    text.assign(alive.begin(), alive.end());
  }
  const mpmc::shm::status fenced_new =
      mpmc::shm::channel::remove_if_generation(name, new_generation);

  CHECK(generation_changed);
  CHECK_STATUS(fenced_old, mpmc::shm::status::mismatch);
  CHECK_STATUS(sent, mpmc::shm::status::ok);
  CHECK_STATUS(received, mpmc::shm::status::ok);
  CHECK(text == "alive");
  CHECK_STATUS(fenced_new, mpmc::shm::status::ok);
}

void test_generation_fenced_remove() {
  const std::string name = make_name("generation");
  mpmc::shm::nonce old_generation{};
  bool generation_nonzero = false;
  mpmc::shm::status removed_initial = mpmc::shm::status::ok;
  {
    auto channel = mpmc::shm::channel::connect(
        name, make_config(kStandardSlots, kTinySlotBytes));
    old_generation = channel.generation();
    generation_nonzero = old_generation.lo != 0 || old_generation.hi != 0;
    removed_initial =
        mpmc::shm::channel::remove_if_generation(name, old_generation);
  }
  check_replacement_generation(name, old_generation);
  const mpmc::shm::status removed_old =
      mpmc::shm::channel::remove_if_generation(name, old_generation);
  const mpmc::shm::status removed_empty =
      mpmc::shm::channel::remove_if_generation("", old_generation);
  const mpmc::shm::status removed_missing =
      mpmc::shm::channel::remove_if_generation(make_name("missing"),
                                               old_generation);
  cleanup(name);

  CHECK(generation_nonzero);
  CHECK_STATUS(removed_initial, mpmc::shm::status::ok);
  CHECK_STATUS(removed_old, mpmc::shm::status::not_found);
  CHECK_STATUS(removed_empty, mpmc::shm::status::invalid_name);
  CHECK_STATUS(removed_missing, mpmc::shm::status::not_found);
}

void test_atomic_backend() {
  const mpmc::shm::atomic_backend backend = mpmc::shm::atomic_backend_class();
  const int backend_class = mpmc_shm_atomic_backend_class();

  CHECK(backend != mpmc::shm::atomic_backend::unavailable);
  CHECK(static_cast<int>(backend) == static_cast<int>(backend_class));
}

auto connect_moved_channel(const std::string &name) -> mpmc::shm::channel {
  auto channel_a = mpmc::shm::channel::connect(
      name, make_config(kStandardSlots, kMinSlotBytes));
  const mpmc::shm::status sent = channel_a.try_send("a", 1);

  mpmc::shm::channel moved(std::move(channel_a));
  // NOLINTNEXTLINE(bugprone-use-after-move, hicpp-invalid-access-moved, clang-analyzer-cplusplus.Move): documented moved-from state
  const std::uint64_t source_capacity = channel_a.capacity();
  const std::uint64_t source_slot_size = channel_a.slot_size();
  const mpmc::shm::nonce source_generation = channel_a.generation();
  const mpmc::shm::status source_send = channel_a.try_send("x", 1);
  const std::uint64_t moved_capacity = moved.capacity();

  CHECK_STATUS(sent, mpmc::shm::status::ok);
  CHECK(source_capacity == 0);
  CHECK(source_slot_size == 0);
  CHECK(source_generation == mpmc::shm::nonce{});
  CHECK_STATUS(source_send, mpmc::shm::status::invalid);
  CHECK(moved_capacity == 4);
  return moved;
}

auto assign_moved_channel(const std::string &name,
                          mpmc::shm::channel &moved) -> mpmc::shm::channel {
  auto channel_b =
      mpmc::shm::channel::connect(name, make_config(kTwoSlots, kMinSlotBytes));
  channel_b = std::move(moved);
  // NOLINTNEXTLINE(bugprone-use-after-move, hicpp-invalid-access-moved, clang-analyzer-cplusplus.Move): documented moved-from state
  const std::uint64_t moved_capacity = moved.capacity();
  const std::uint64_t channel_capacity = channel_b.capacity();
  const mpmc::shm::status sent_b = channel_b.try_send("b", 1);
  const mpmc::shm::status sent_c = channel_b.try_send("c", 1);

  CHECK(moved_capacity == 0);
  CHECK(channel_capacity == 4);
  CHECK_STATUS(sent_b, mpmc::shm::status::ok);
  CHECK_STATUS(sent_c, mpmc::shm::status::ok);
  return channel_b;
}

void check_assigned_messages(mpmc::shm::channel &channel) {
  mpmc::shm::message first;
  const mpmc::shm::status first_received = channel.try_recv(first);
  std::string first_text;
  if (first.data() != nullptr) {
    first_text.assign(first.begin(), first.end());
  }
  mpmc::shm::message second;
  const mpmc::shm::status second_received = channel.try_recv(second);
  std::string second_text;
  if (second.data() != nullptr) {
    second_text.assign(second.begin(), second.end());
  }
  mpmc::shm::message third;
  const mpmc::shm::status third_received = channel.try_recv(third);
  std::string third_text;
  if (third.data() != nullptr) {
    third_text.assign(third.begin(), third.end());
  }

  CHECK_STATUS(first_received, mpmc::shm::status::ok);
  CHECK(first_text == "a");
  CHECK_STATUS(second_received, mpmc::shm::status::ok);
  CHECK(second_text == "b");
  CHECK_STATUS(third_received, mpmc::shm::status::ok);
  CHECK(third_text == "c");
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
  std::array<mpmc::shm::status, kWrapValues> sent{};
  for (std::uint64_t i = 0; i < kWrapValues; ++i) {
    const std::uint64_t value = round * kWrapValues + i;
    // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-constant-array-index): loop index is bounded by the array extent
    sent[i] = channel.try_send(&value, sizeof(value));
  }
  const std::uint64_t zero = 0;
  const mpmc::shm::status overflow = channel.try_send(&zero, sizeof(zero));

  for (std::uint64_t i = 0; i < kWrapValues; ++i) {
    // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-constant-array-index): loop index is bounded by the array extent
    CHECK_STATUS(sent[i], mpmc::shm::status::ok);
  }
  CHECK_STATUS(overflow, mpmc::shm::status::no_buffer);
}

void drain_wrap_round(mpmc::shm::channel &channel, std::uint64_t round) {
  std::array<mpmc::shm::status, kWrapValues> received{};
  std::array<bool, kWrapValues> size_ok{};
  std::array<bool, kWrapValues> value_ok{};
  for (std::uint64_t i = 0; i < kWrapValues; ++i) {
    mpmc::shm::message msg;
    // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-constant-array-index): loop index is bounded by the array extent
    received[i] = channel.try_recv(msg);
    // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-constant-array-index): loop index is bounded by the array extent
    size_ok[i] = msg.size() == sizeof(std::uint64_t);
    std::uint64_t value = 0;
    if (msg.data() != nullptr) {
      std::memcpy(&value, msg.data(), sizeof(value));
    }
    // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-constant-array-index): loop index is bounded by the array extent
    value_ok[i] = msg.data() != nullptr && value == round * kWrapValues + i;
  }
  mpmc::shm::message none;
  const mpmc::shm::status empty = channel.try_recv(none);

  for (std::uint64_t i = 0; i < kWrapValues; ++i) {
    // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-constant-array-index): loop index is bounded by the array extent
    CHECK_STATUS(received[i], mpmc::shm::status::ok);
    // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-constant-array-index): loop index is bounded by the array extent
    CHECK(size_ok[i]);
    // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-constant-array-index): loop index is bounded by the array extent
    CHECK(value_ok[i]);
  }
  CHECK_STATUS(empty, mpmc::shm::status::empty);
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
  const bool same_generation = channel_a.generation() == channel_b.generation();
  const mpmc::shm::status sent_one = channel_a.try_send("one", 3);
  const mpmc::shm::status sent_two = channel_a.try_send("two", 3);
  expect_error(mpmc::shm::status::mismatch, [&] {
    (void)mpmc::shm::channel::connect(name,
                                      make_config(kWrapSlots, kWrapSlotBytes));
  });
  const mpmc::shm::status removed = mpmc::shm::channel::remove(name);
  const mpmc::shm::status sent_late = channel_a.try_send("late", 4);

  CHECK(same_generation);
  CHECK_STATUS(sent_one, mpmc::shm::status::ok);
  CHECK_STATUS(sent_two, mpmc::shm::status::ok);
  CHECK_STATUS(removed, mpmc::shm::status::ok);
  CHECK_STATUS(sent_late, mpmc::shm::status::removed);
}

void check_removed_two(mpmc::shm::channel &channel) {
  mpmc::shm::message one;
  const mpmc::shm::status one_received = channel.try_recv(one);
  std::string one_text;
  if (one.data() != nullptr) {
    one_text.assign(one.begin(), one.end());
  }
  mpmc::shm::message two;
  const mpmc::shm::status two_received = channel.try_recv(two);
  std::string two_text;
  if (two.data() != nullptr) {
    two_text.assign(two.begin(), two.end());
  }
  mpmc::shm::message none;
  const mpmc::shm::status none_received = channel.try_recv(none);

  CHECK_STATUS(one_received, mpmc::shm::status::ok);
  CHECK(one_text == "one");
  CHECK_STATUS(two_received, mpmc::shm::status::ok);
  CHECK(two_text == "two");
  CHECK_STATUS(none_received, mpmc::shm::status::removed);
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
  const mpmc::shm::status removed = mpmc::shm::channel::remove(name);

  CHECK_STATUS(removed, mpmc::shm::status::not_found);
}

void test_helper_and_lifecycle_edges() {
  const mpmc::shm::nonce base{7, 9};
  const mpmc::shm::nonce same{7, 9};
  const mpmc::shm::nonce other_low{8, 9};
  const mpmc::shm::nonce other_high{7, 10};

  const bool equal = base == same;
  const bool different_low = base != other_low;
  const bool different_high = base != other_high;

  mpmc::shm::detail::live_count count;
  mpmc::shm::detail::live_count_acquire(&count);
  mpmc::shm::detail::live_count_acquire(nullptr);
  mpmc::shm::detail::live_count_release(&count);
  mpmc::shm::detail::live_count_release(nullptr);
  mpmc::shm::detail::live_count_check_closed(&count);
  mpmc::shm::detail::live_count_check_closed(nullptr);
  const std::int64_t outstanding = count.outstanding.load();

  const mpmc::shm::status invalid_recover =
      mpmc::shm::channel::recover(std::string_view{});
  const mpmc::shm::status missing_recover =
      mpmc::shm::channel::recover(make_name("missing-recover"));
  const mpmc::shm::status embedded_nul =
      mpmc::shm::channel::remove(std::string_view("a\0b", 3));

  CHECK(equal);
  CHECK(different_low);
  CHECK(different_high);
  CHECK(outstanding == 0);
  CHECK_STATUS(invalid_recover, mpmc::shm::status::invalid_name);
  CHECK_STATUS(missing_recover, mpmc::shm::status::not_found);
  CHECK_STATUS(embedded_nul, mpmc::shm::status::invalid_name);
}

void test_self_move_assignment() {
  const std::string name = make_name("self-move");
  mpmc::shm::channel channel =
      mpmc::shm::channel::connect(name, make_config(kTwoSlots, kTinySlotBytes));
  const std::uint64_t before = channel.capacity();
  const mpmc::shm::status sent = channel.try_send("a", 1);

  self_move_assign(channel, channel);

  mpmc::shm::message message;
  const mpmc::shm::status received = channel.try_recv(message);
  const bool valid_before = message.valid();

  self_move_assign(message, message);

  const bool valid_after = message.valid();
  const mpmc::shm::status released = message.release();
  const std::uint64_t after = channel.capacity();

  CHECK(before == kTwoSlots);
  CHECK_STATUS(sent, mpmc::shm::status::ok);
  CHECK_STATUS(received, mpmc::shm::status::ok);
  CHECK(valid_before);
  CHECK(valid_after);
  CHECK_STATUS(released, mpmc::shm::status::ok);
  CHECK(after == before);
  cleanup(name);
}

void test_invalid_send_and_receive() {
  const std::string name = make_name("invalid-edge");
  const std::string moved_name = make_name("invalid-moved");
  mpmc::shm::channel moved_source = mpmc::shm::channel::connect(
      moved_name, make_config(kTwoSlots, kTinySlotBytes));
  const mpmc::shm::channel moved = std::move(moved_source);
  bool invoked = false;
  // NOLINTNEXTLINE(bugprone-use-after-move, hicpp-invalid-access-moved, clang-analyzer-cplusplus.Move): documented moved-from state
  const mpmc::shm::status null_send = moved_source.send_with(
      [&](std::uint8_t *, std::uint64_t) -> std::uint64_t {
        invoked = true;
        return 0;
      });
  mpmc::shm::message null_out;
  // NOLINTNEXTLINE(bugprone-use-after-move, hicpp-invalid-access-moved, clang-analyzer-cplusplus.Move): documented moved-from state
  const mpmc::shm::status null_receive = moved_source.try_recv(null_out);

  mpmc::shm::channel channel =
      mpmc::shm::channel::connect(name, make_config(kTwoSlots, kTinySlotBytes));
  const mpmc::shm::status sent_first = channel.try_send("a", 1);
  const mpmc::shm::status sent_second = channel.try_send("b", 1);
  mpmc::shm::message occupied;
  const mpmc::shm::status received_first = channel.try_recv(occupied);
  const mpmc::shm::status duplicate = channel.try_recv(occupied);
  const bool occupied_valid = occupied.valid();

  mpmc::shm::channel reassigned = std::move(channel);
  mpmc::shm::message moved_out;
  // NOLINTNEXTLINE(bugprone-use-after-move, hicpp-invalid-access-moved, clang-analyzer-cplusplus.Move): documented moved-from state
  const mpmc::shm::status moved_receive = channel.try_recv(moved_out);
  const mpmc::shm::status drained_by_moved = reassigned.try_recv(moved_out);
  const mpmc::shm::status occupied_release = occupied.release();
  const mpmc::shm::status moved_release = moved_out.release();

  CHECK(!invoked);
  CHECK_STATUS(null_send, mpmc::shm::status::invalid);
  CHECK_STATUS(null_receive, mpmc::shm::status::invalid);
  CHECK_STATUS(sent_first, mpmc::shm::status::ok);
  CHECK_STATUS(sent_second, mpmc::shm::status::ok);
  CHECK_STATUS(received_first, mpmc::shm::status::ok);
  CHECK_STATUS(duplicate, mpmc::shm::status::invalid);
  CHECK(occupied_valid);
  CHECK_STATUS(moved_receive, mpmc::shm::status::invalid);
  CHECK_STATUS(drained_by_moved, mpmc::shm::status::ok);
  CHECK_STATUS(occupied_release, mpmc::shm::status::ok);
  CHECK_STATUS(moved_release, mpmc::shm::status::ok);
  cleanup(name);
  cleanup(moved_name);
}

void test_send_with_publish_after_fork() {
  const std::string name = make_name("send-with-fork");
  mpmc::shm::channel channel =
      mpmc::shm::channel::connect(name, make_config(kTwoSlots, kTinySlotBytes));

  pid_t pid = -1;
  const mpmc::shm::status sent = channel.send_with(
      [&](std::uint8_t *buffer, std::uint64_t capacity) -> std::uint64_t {
        if (capacity == 0) {
          return 0;
        }
        *buffer = static_cast<std::uint8_t>('f');
        // NOLINTNEXTLINE(concurrency-mt-unsafe): the fork exercises the inherited-handle path
        pid = fork();
        return 1;
      });

  if (pid == 0) {
    // NOLINTNEXTLINE(concurrency-mt-unsafe): single-threaded fork child exits to flush its profile
    std::exit(sent == mpmc::shm::status::forked ? 0 : 1);
  }

  int child_status = 0;
  const pid_t waited = pid > 0 ? waitpid(pid, &child_status, 0) : pid_t{-1};
  // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <sys/wait.h> to WIFEXITED
  const bool exited = WIFEXITED(child_status);
  // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <sys/wait.h> to WEXITSTATUS
  const int exit_code = exited ? WEXITSTATUS(child_status) : -1;
  mpmc::shm::message received;
  const mpmc::shm::status received_status = channel.try_recv(received);
  const bool payload_ok =
      received.data() != nullptr && received.size() == 1 && received[0] == 'f';

  CHECK(pid > 0);
  CHECK(waited == pid);
  CHECK(exited);
  CHECK(exit_code == 0);
  CHECK_STATUS(sent, mpmc::shm::status::ok);
  CHECK_STATUS(received_status, mpmc::shm::status::ok);
  CHECK(payload_ok);
  cleanup(name);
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
  const pid_t waited = waitpid(pid, &child_status, 0);
  const bool signaled = WIFSIGNALED(child_status);
  const int term_signal = signaled ? WTERMSIG(child_status) : 0;

  CHECK(waited == pid);
  CHECK(signaled);
  if (signaled) {
    CHECK(term_signal == SIGABRT);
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
  run_test("helper_and_lifecycle_edges", test_helper_and_lifecycle_edges);
  run_test("self_move_assignment", test_self_move_assignment);
  run_test("invalid_send_and_receive", test_invalid_send_and_receive);
  run_test("send_with_publish_after_fork", test_send_with_publish_after_fork);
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
