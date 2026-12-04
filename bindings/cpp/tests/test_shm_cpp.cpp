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

int failures = 0;
int name_counter = 0;

/* A failed diagnostic write would hide the failure itself; stop instead. */
void require_write(int result) {
  if (result < 0) {
    std::abort();
  }
}

/* Report and stop: a failed check invalidates every later prerequisite, and
 * `std::abort()` makes that path visibly non-continuing to static analysis. */
#define CHECK(cond)                                                            \
  do {                                                                         \
    if (!(cond)) {                                                             \
      require_write(std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__,         \
                                 __LINE__, #cond));                            \
      ++failures;                                                              \
      std::abort();                                                            \
    }                                                                          \
  } while (0)

#define CHECK_STATUS(expr, expected)                                           \
  do {                                                                         \
    const mpmc::shm::status status_ = (expr);                                  \
    if (status_ != (expected)) {                                               \
      const std::string status_text = mpmc::shm::strerror(status_);            \
      const std::string expected_text = mpmc::shm::strerror(expected);         \
      require_write(std::fprintf(                                              \
          stderr, "FAIL %s:%d: %s = %d (%s), expected %d (%s)\n", __FILE__,    \
          __LINE__, #expr, static_cast<int>(status_), status_text.c_str(),     \
          static_cast<int>(expected), expected_text.c_str()));                 \
      ++failures;                                                              \
      std::abort();                                                            \
    }                                                                          \
  } while (0)

auto make_name(const char *tag) -> std::string {
  std::array<char, 160> buffer{};
  const int written =
      std::snprintf(buffer.data(), buffer.size(), "shm-cpp-%ld-%d-%s",
                    static_cast<long>(getpid()), ++name_counter, tag);
  if (written < 0 || static_cast<std::size_t>(written) >= buffer.size()) {
    std::abort();
  }
  return {buffer.data()};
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
    callback();
    require_write(std::fprintf(
        stderr, "FAIL: expected error %d (%s), none thrown\n",
        static_cast<int>(expected), mpmc::shm::strerror(expected)));
    ++failures;
  } catch (const mpmc::shm::error &e) {
    if (e.code() != expected) {
      require_write(std::fprintf(
          stderr, "FAIL: error code %d (%s), expected %d (%s)\n",
          static_cast<int>(e.code()), e.what(), static_cast<int>(expected),
          mpmc::shm::strerror(expected)));
      ++failures;
    }
    if (std::strcmp(e.what(), mpmc::shm::strerror(expected)) != 0) {
      require_write(std::fprintf(stderr,
                                 "FAIL: error text '%s', expected '%s'\n",
                                 e.what(), mpmc::shm::strerror(expected)));
      ++failures;
    }
  } catch (const std::exception &e) {
    require_write(
        std::fprintf(stderr, "FAIL: wrong exception type: %s\n", e.what()));
    ++failures;
  }
}

template <typename F> void run_test(const char *name, F &&callback) {
  try {
    callback();
  } catch (const std::exception &e) {
    require_write(std::fprintf(stderr, "FAIL %s: unexpected exception: %s\n",
                               name, e.what()));
    ++failures;
  }
}

void test_validation() {
  const mpmc::shm::config config = make_config(4, 64);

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
    (void)mpmc::shm::channel::connect(std::string_view("ab\0cd", 5), config);
  });

  const std::string name = make_name("validation");
  expect_error(mpmc::shm::status::trust_not_declared, [&] {
    (void)mpmc::shm::channel::connect(name, {4, 64, mpmc::shm::peers::none});
  });
  expect_error(mpmc::shm::status::invalid_config, [&] {
    (void)mpmc::shm::channel::connect(name, make_config(3, 64));
  });
  expect_error(mpmc::shm::status::invalid_config, [&] {
    (void)mpmc::shm::channel::connect(name, make_config(4, 0));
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

void test_send_receive() {
  const std::string name = make_name("send");
  {
    auto channel = mpmc::shm::channel::connect(name, make_config(4, 64));

    CHECK_STATUS(channel.try_send("hello", 5), mpmc::shm::status::ok);
    CHECK_STATUS(channel.try_send(std::string_view("world")),
                 mpmc::shm::status::ok);
    CHECK_STATUS(channel.try_send(nullptr, 0), mpmc::shm::status::ok);

    std::array<std::uint8_t, 65> too_large{};
    CHECK_STATUS(channel.try_send(too_large.data(), too_large.size()),
                 mpmc::shm::status::too_large);
    CHECK_STATUS(channel.try_send("four", 4), mpmc::shm::status::ok);
    {
      const std::uint64_t zero = 0;
      CHECK_STATUS(channel.try_send(&zero, sizeof(zero)),
                   mpmc::shm::status::no_buffer);
    }

    mpmc::shm::message first;
    CHECK_STATUS(channel.try_recv(first), mpmc::shm::status::ok);
    CHECK(first.valid());
    CHECK(first.size() == 5);
    CHECK(first.data() != nullptr);
    CHECK(std::memcmp(first.data(), "hello", 5) == 0);
    CHECK(first[0] == 'h');
    CHECK(first[4] == 'o');
    CHECK(first.begin() + 5 == first.end());
    CHECK(!first.empty());

    mpmc::shm::message second;
    CHECK_STATUS(channel.try_recv(second), mpmc::shm::status::ok);
    CHECK(std::string(second.begin(), second.end()) == "world");

    mpmc::shm::message empty;
    CHECK_STATUS(channel.try_recv(empty), mpmc::shm::status::ok);
    CHECK(empty.valid());
    CHECK(empty.empty());
    CHECK(empty.data() != nullptr);
    CHECK(empty.begin() == empty.end());

    mpmc::shm::message fourth;
    CHECK_STATUS(channel.try_recv(fourth), mpmc::shm::status::ok);
    CHECK(std::string(fourth.begin(), fourth.end()) == "four");

    mpmc::shm::message none;
    CHECK_STATUS(channel.try_recv(none), mpmc::shm::status::empty);
    CHECK(!none.valid());
    CHECK(none.empty());
    CHECK(none.data() == nullptr);
    CHECK(none.begin() == none.end());
  }
  cleanup(name);
}

void test_send_with() {
  const std::string name = make_name("send-with");
  {
    auto channel = mpmc::shm::channel::connect(name, make_config(2, 32));

    std::uint64_t seen_capacity = 0;
    CHECK_STATUS(
        channel.send_with(
            [&](std::uint8_t *buffer, std::uint64_t capacity) -> std::uint64_t {
              seen_capacity = capacity;
              std::memcpy(buffer, "zero-copy", 9);
              return 9;
            }),
        mpmc::shm::status::ok);
    CHECK(seen_capacity == 32);
    {
      mpmc::shm::message msg;
      CHECK_STATUS(channel.try_recv(msg), mpmc::shm::status::ok);
      CHECK(std::string(msg.begin(), msg.end()) == "zero-copy");
    }

    CHECK_STATUS(
        channel.send_with(
            [](std::uint8_t *, std::uint64_t) -> std::uint64_t { return 0; }),
        mpmc::shm::status::ok);
    {
      mpmc::shm::message msg;
      CHECK_STATUS(channel.try_recv(msg), mpmc::shm::status::ok);
      CHECK(msg.empty());
      CHECK(msg.data() != nullptr);
    }

    bool caught = false;
    try {
      (void)channel.send_with(
          [](std::uint8_t *, std::uint64_t) -> std::uint64_t {
            throw std::runtime_error("callback failed");
          });
    } catch (const std::runtime_error &e) {
      caught = std::string(e.what()) == "callback failed";
    }
    CHECK(caught);
    {
      mpmc::shm::message msg;
      CHECK_STATUS(channel.try_recv(msg), mpmc::shm::status::empty);
    }

    bool int_caught = false;
    try {
      (void)channel.send_with(
          // NOLINTNEXTLINE(bugprone-std-exception-baseclass): deliberately non-std exception tests propagation and cleanup
          [](std::uint8_t *, std::uint64_t) -> std::uint64_t { throw 7; });
    } catch (int value) {
      int_caught = value == 7;
    }
    CHECK(int_caught);
    {
      mpmc::shm::message msg;
      CHECK_STATUS(channel.try_recv(msg), mpmc::shm::status::empty);
    }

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

    caught = false;
    try {
      (void)channel.send_with(
          [](std::uint8_t *, std::uint64_t capacity) -> std::uint64_t {
            return capacity + 1;
          });
    } catch (const std::length_error &) {
      caught = true;
    }
    CHECK(caught);
    {
      mpmc::shm::message msg;
      CHECK_STATUS(channel.try_recv(msg), mpmc::shm::status::empty);
    }

    /* The too-long reservation is recycled as well. */
    CHECK_STATUS(channel.try_send("a", 1), mpmc::shm::status::ok);
    CHECK_STATUS(channel.try_send("b", 1), mpmc::shm::status::ok);
  }
  cleanup(name);
}

void test_messages() {
  const std::string name = make_name("messages");
  {
    auto channel = mpmc::shm::channel::connect(name, make_config(2, 16));
    CHECK_STATUS(channel.try_send("first", 5), mpmc::shm::status::ok);
    CHECK_STATUS(channel.try_send("second", 6), mpmc::shm::status::ok);

    mpmc::shm::message message_a;
    CHECK_STATUS(channel.try_recv(message_a), mpmc::shm::status::ok);
    mpmc::shm::message message_b;
    CHECK_STATUS(channel.try_recv(message_b), mpmc::shm::status::ok);
    CHECK(std::string(message_a.begin(), message_a.end()) == "first");
    CHECK(std::string(message_b.begin(), message_b.end()) == "second");

    const std::uint8_t *before = message_a.data();
    const std::uint64_t size_before = message_a.size();
    CHECK_STATUS(channel.try_recv(message_a), mpmc::shm::status::invalid);
    CHECK(message_a.valid());
    CHECK(message_a.data() == before);
    CHECK(message_a.size() == size_before);

    mpmc::shm::message message_c(std::move(message_a));
    // NOLINTNEXTLINE(bugprone-use-after-move, clang-analyzer-cplusplus.Move): documented moved-from state
    CHECK(!message_a.valid());
    CHECK(message_a.empty());
    CHECK(message_c.valid());
    CHECK(std::string(message_c.begin(), message_c.end()) == "first");

    mpmc::shm::message message_d;
    message_d = std::move(message_c);
    // NOLINTNEXTLINE(bugprone-use-after-move, clang-analyzer-cplusplus.Move): documented moved-from state
    CHECK(!message_c.valid());
    CHECK(message_d.valid());
    CHECK(std::string(message_d.begin(), message_d.end()) == "first");

    CHECK_STATUS(channel.try_send("x", 1), mpmc::shm::status::no_buffer);

    message_b = std::move(message_d); /* releases "second", takes "first" */
    // NOLINTNEXTLINE(bugprone-use-after-move, clang-analyzer-cplusplus.Move): documented moved-from state
    CHECK(!message_d.valid());
    CHECK(std::string(message_b.begin(), message_b.end()) == "first");
    CHECK_STATUS(channel.try_send("x", 1), mpmc::shm::status::ok);
    CHECK_STATUS(channel.try_send("y", 1), mpmc::shm::status::no_buffer);

    {
      mpmc::shm::message released;
      released =
          std::move(message_b); /* released's destructor frees the slot */
    }
    // NOLINTNEXTLINE(bugprone-use-after-move, clang-analyzer-cplusplus.Move): documented moved-from state
    CHECK(!message_b.valid());
    CHECK_STATUS(channel.try_send("y", 1), mpmc::shm::status::ok);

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
  cleanup(name);
}

void test_message_requeue() {
  const std::string name = make_name("requeue");
  {
    auto channel = mpmc::shm::channel::connect(name, make_config(4, 64));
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

    /* Requeue is a new publication event: beta is first, alpha is last. */
    mpmc::shm::message beta;
    CHECK_STATUS(channel.try_recv(beta), mpmc::shm::status::ok);
    CHECK(std::string(beta.begin(), beta.end()) == "beta");
    CHECK_STATUS(beta.release(), mpmc::shm::status::ok);

    mpmc::shm::message again;
    CHECK_STATUS(channel.try_recv(again), mpmc::shm::status::ok);
    CHECK(again.data() == original_data);
    CHECK(std::string(again.begin(), again.end()) == "alpha");
    CHECK_STATUS(again.release(), mpmc::shm::status::ok);

    CHECK_STATUS(channel.try_send(nullptr, 0), mpmc::shm::status::ok);
    mpmc::shm::message empty;
    CHECK_STATUS(channel.try_recv(empty), mpmc::shm::status::ok);
    CHECK(empty.valid());
    CHECK(empty.empty());
    CHECK_STATUS(empty.requeue(), mpmc::shm::status::ok);
    CHECK(!empty.valid());
    mpmc::shm::message empty_again;
    CHECK_STATUS(channel.try_recv(empty_again), mpmc::shm::status::ok);
    CHECK(empty_again.valid());
    CHECK(empty_again.empty());
    CHECK_STATUS(empty_again.release(), mpmc::shm::status::ok);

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
  cleanup(name);
}

void test_generation_fenced_remove() {
  const std::string name = make_name("generation");
  mpmc::shm::nonce old_generation;
  {
    auto channel = mpmc::shm::channel::connect(name, make_config(4, 16));
    old_generation = channel.generation();
    // NOLINTNEXTLINE(readability-simplify-boolean-expr): CHECK() negates it.
    CHECK(old_generation.lo != 0 || old_generation.hi != 0);
    CHECK_STATUS(mpmc::shm::channel::remove_if_generation(name, old_generation),
                 mpmc::shm::status::ok);
  }
  {
    auto replacement = mpmc::shm::channel::connect(name, make_config(4, 16));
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

void test_channel_move() {
  const std::string name_a = make_name("move-a");
  const std::string name_b = make_name("move-b");
  {
    auto channel_a = mpmc::shm::channel::connect(name_a, make_config(4, 8));
    CHECK_STATUS(channel_a.try_send("a", 1), mpmc::shm::status::ok);

    mpmc::shm::channel moved(std::move(channel_a));
    // NOLINTNEXTLINE(bugprone-use-after-move, clang-analyzer-cplusplus.Move): documented moved-from state
    CHECK(channel_a.capacity() == 0);
    CHECK(channel_a.slot_size() == 0);
    CHECK(channel_a.generation() == mpmc::shm::nonce{});
    CHECK_STATUS(channel_a.try_send("x", 1), mpmc::shm::status::invalid);
    CHECK(moved.capacity() == 4);

    auto channel_b = mpmc::shm::channel::connect(name_b, make_config(2, 8));
    channel_b = std::move(moved);
    // NOLINTNEXTLINE(bugprone-use-after-move, clang-analyzer-cplusplus.Move): documented moved-from state
    CHECK(moved.capacity() == 0);
    CHECK(channel_b.capacity() == 4);

    CHECK_STATUS(channel_b.try_send("b", 1), mpmc::shm::status::ok);
    CHECK_STATUS(channel_b.try_send("c", 1), mpmc::shm::status::ok);

    mpmc::shm::message first;
    CHECK_STATUS(channel_b.try_recv(first), mpmc::shm::status::ok);
    CHECK(std::string(first.begin(), first.end()) == "a");
    mpmc::shm::message second;
    CHECK_STATUS(channel_b.try_recv(second), mpmc::shm::status::ok);
    CHECK(std::string(second.begin(), second.end()) == "b");
    mpmc::shm::message third;
    CHECK_STATUS(channel_b.try_recv(third), mpmc::shm::status::ok);
    CHECK(std::string(third.begin(), third.end()) == "c");
  }
  cleanup(name_a);
  cleanup(name_b);
}

void test_wraparound() {
  const std::string name = make_name("wrap");
  {
    auto channel = mpmc::shm::channel::connect(name, make_config(8, 16));
    for (std::uint64_t round = 0; round < 200; ++round) {
      for (std::uint64_t i = 0; i < 8; ++i) {
        const std::uint64_t value = round * 8 + i;
        CHECK_STATUS(channel.try_send(&value, sizeof(value)),
                     mpmc::shm::status::ok);
      }
      {
        const std::uint64_t zero = 0;
        CHECK_STATUS(channel.try_send(&zero, sizeof(zero)),
                     mpmc::shm::status::no_buffer);
      }
      for (std::uint64_t i = 0; i < 8; ++i) {
        mpmc::shm::message msg;
        CHECK_STATUS(channel.try_recv(msg), mpmc::shm::status::ok);
        CHECK(msg.size() == sizeof(std::uint64_t));
        std::uint64_t value = 0;
        std::memcpy(&value, msg.data(), sizeof(value));
        CHECK(value == round * 8 + i);
      }
      {
        mpmc::shm::message msg;
        CHECK_STATUS(channel.try_recv(msg), mpmc::shm::status::empty);
      }
    }
  }
  cleanup(name);
}

void test_two_handles_remove() {
  const std::string name = make_name("two");
  {
    auto channel_a = mpmc::shm::channel::connect(name, make_config(4, 16));
    auto channel_b = mpmc::shm::channel::connect(name, make_config(4, 16));
    CHECK(channel_a.generation() == channel_b.generation());

    CHECK_STATUS(channel_a.try_send("one", 3), mpmc::shm::status::ok);
    CHECK_STATUS(channel_a.try_send("two", 3), mpmc::shm::status::ok);
    expect_error(mpmc::shm::status::mismatch, [&] {
      (void)mpmc::shm::channel::connect(name, make_config(8, 16));
    });

    CHECK_STATUS(mpmc::shm::channel::remove(name), mpmc::shm::status::ok);
    CHECK_STATUS(channel_a.try_send("late", 4), mpmc::shm::status::removed);

    mpmc::shm::message one;
    CHECK_STATUS(channel_b.try_recv(one), mpmc::shm::status::ok);
    CHECK(std::string(one.begin(), one.end()) == "one");
    mpmc::shm::message two;
    CHECK_STATUS(channel_b.try_recv(two), mpmc::shm::status::ok);
    CHECK(std::string(two.begin(), two.end()) == "two");
    mpmc::shm::message none;
    CHECK_STATUS(channel_b.try_recv(none), mpmc::shm::status::removed);
  }
  CHECK_STATUS(mpmc::shm::channel::remove(name), mpmc::shm::status::not_found);
}

#if !defined(NDEBUG)
static void test_debug_close_with_live_message() {
  const std::string name = make_name("debug-close");
  const mpmc::shm::config config = make_config(2, 8);

  const pid_t pid = fork();
  if (pid < 0) {
    ++failures;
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

  if (failures != 0) {
    require_write(std::fprintf(stderr, "%d shm C++ failure(s)\n", failures));
    return 1;
  }
  std::puts("shm_cpp: ok");
  return 0;
}
