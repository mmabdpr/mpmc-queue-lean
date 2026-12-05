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
 * 03_ping_pong: two-process shared-memory ping-pong.
 *
 * Scenario: a parent process forks a child and the two exchange numbered
 * ping/pong messages.  Two unidirectional mpmc::shm::channel instances keep
 * each side from consuming its own message: the parent writes pings to the
 * "down" channel and reads pongs from the "up" channel, and the child does
 * the reverse.  Each side has a 5 second deadline and a bounded number of
 * empty polls, so a lost peer fails with a diagnostic instead of hanging
 * forever.  The child connects after fork (inherited handles are stale),
 * closes its own handles before _Exit, and the parent waits, closes, and
 * removes both channels.
 *
 * Build and run:
 *   bazel test //examples/cpp:03_ping_pong --test_output=errors
 */
#include "example_format.h"
#include "mpmc/shm.hpp"

#include <array>
#include <chrono>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <optional>

// NOLINTNEXTLINE(modernize-deprecated-headers, hicpp-deprecated-headers): kill is a POSIX symbol that the include model maps from <signal.h>
#include <signal.h>

#include <stdexcept>
#include <string>

// NOLINTNEXTLINE(misc-include-cleaner): macOS SDK model: <sys/types.h> provides pid_t/ssize_t/off_t it cannot map
#include <sys/types.h>

#include <sys/wait.h>
#include <thread>
#include <unistd.h>

namespace {

constexpr std::uint32_t kMagic = 0x50494E47U; // "PING"
constexpr std::uint32_t kPing = 1;
constexpr std::uint32_t kPong = 2;
constexpr std::uint64_t kRounds = 256;
constexpr std::uint64_t kSlots = 8;
constexpr std::uint64_t kSlotSize = 128;
constexpr std::chrono::milliseconds kReceiveTimeout{5000};
constexpr int kMaxEmptyPolls = 20000;
constexpr std::size_t kTextBytes = 32;
constexpr auto kPause = std::chrono::microseconds(250);

struct wire_message {
  std::uint32_t magic;
  std::uint32_t kind;
  std::uint64_t sequence;
  std::uint64_t sender;
  std::array<char, kTextBytes> text{};
};

struct message_fields {
  std::uint32_t kind;
  std::uint64_t sequence;
  std::uint64_t sender;
};

struct exchange_channels {
  mpmc::shm::channel *to_child = nullptr;
  mpmc::shm::channel *to_parent = nullptr;
};

static_assert(sizeof(wire_message) <= kSlotSize,
              "one ping/pong message must fit one slot");

auto make_name() -> std::string {
  const auto stamp =
      std::chrono::steady_clock::now().time_since_epoch().count();
  std::string name = example::format(
      "ex03-pingpong-{}-{}", static_cast<std::int64_t>(getpid()),
      example::hex(static_cast<std::uint64_t>(stamp)));
  if (name.empty() || name.size() >= MPMC_SHM_NAME_MAX) {
    throw std::runtime_error("generated channel name is too long");
  }
  return name;
}

auto make_config() -> mpmc::shm::config {
  return mpmc::shm::config{kSlots, kSlotSize, mpmc::shm::peers::same_uid};
}

auto make_message(const message_fields &fields) -> wire_message {
  wire_message message{};
  message.magic = kMagic;
  message.kind = fields.kind;
  message.sequence = fields.sequence;
  message.sender = fields.sender;
  example::copy_text(example::format("{}-{}",
                                     fields.kind == kPing ? "ping" : "pong",
                                     fields.sequence),
                     message.text);
  return message;
}

auto send_message(mpmc::shm::channel &channel, const wire_message &message,
                  const char *side) -> bool {
  const mpmc::shm::status status = channel.try_send(&message, sizeof(message));
  if (status != mpmc::shm::status::ok) {
    example::print(stderr, example::format("03_ping_pong: {} send failed: {}\n",
                                           side, mpmc::shm::strerror(status)));
    return false;
  }
  return true;
}

auto receive_message(mpmc::shm::channel &channel, wire_message &message,
                     const char *side) -> bool {
  const auto deadline = std::chrono::steady_clock::now() + kReceiveTimeout;
  int empty_polls = 0;
  while (std::chrono::steady_clock::now() < deadline &&
         empty_polls < kMaxEmptyPolls) {
    mpmc::shm::message received;
    const mpmc::shm::status status = channel.try_recv(received);
    if (status == mpmc::shm::status::ok) {
      if (received.size() != sizeof(message)) {
        example::print(
            stderr,
            example::format(
                "03_ping_pong: {} received a {}-byte message, expected {}\n",
                side, received.size(), sizeof(message)));
        return false;
      }
      std::memcpy(&message, received.data(), sizeof(message));
      return true; // `received` releases its slot at the end of this scope.
    }
    if (status != mpmc::shm::status::empty) {
      example::print(stderr,
                     example::format("03_ping_pong: {} receive failed: {}\n",
                                     side, mpmc::shm::strerror(status)));
      return false;
    }
    ++empty_polls;
    std::this_thread::sleep_for(kPause);
  }
  example::print(
      stderr,
      example::format(
          "03_ping_pong: {} timed out after {} empty polls ({} s)\n", side,
          empty_polls,
          example::fixed(std::chrono::duration<double>(kReceiveTimeout).count(),
                         1)));
  return false;
}

auto validate_message(const wire_message &message, std::uint32_t kind,
                      std::uint64_t sequence, const char *side) -> bool {
  std::array<char, sizeof(message.text)> expected{};
  example::copy_text(
      example::format("{}-{}", kind == kPing ? "ping" : "pong", sequence),
      expected);
  if (message.magic != kMagic || message.kind != kind ||
      message.sequence != sequence ||
      std::strcmp(message.text.data(), expected.data()) != 0) {
    example::print(
        stderr, example::format("03_ping_pong: {} received a malformed message "
                                "(kind={} sequence={} text='{}')\n",
                                side, message.kind, message.sequence,
                                message.text.data()));
    return false;
  }
  return true;
}

auto parent_exchange(
    const exchange_channels &channels,
    // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <sys/types.h> to pid_t
    pid_t child) -> bool {
  const auto self = static_cast<std::uint64_t>(getpid());
  for (std::uint64_t sequence = 0; sequence < kRounds; ++sequence) {
    if (!send_message(*channels.to_child, make_message({kPing, sequence, self}),
                      "parent")) {
      return false;
    }
    wire_message pong{};
    if (!receive_message(*channels.to_parent, pong, "parent")) {
      return false;
    }
    if (pong.sender != static_cast<std::uint64_t>(child)) {
      example::print(
          stderr,
          example::format(
              "03_ping_pong: parent got a reply from pid {}, expected {}\n",
              pong.sender, static_cast<std::uint64_t>(child)));
      return false;
    }
    if (!validate_message(pong, kPong, sequence, "parent")) {
      return false;
    }
  }
  return true;
}

auto child_exchange(const exchange_channels &channels, pid_t parent) -> bool {
  const auto self = static_cast<std::uint64_t>(getpid());
  for (std::uint64_t sequence = 0; sequence < kRounds; ++sequence) {
    wire_message ping{};
    if (!receive_message(*channels.to_child, ping, "child")) {
      return false;
    }
    if (ping.sender != static_cast<std::uint64_t>(parent)) {
      example::print(
          stderr,
          example::format(
              "03_ping_pong: child got a request from pid {}, expected {}\n",
              ping.sender, static_cast<std::uint64_t>(parent)));
      return false;
    }
    if (!validate_message(ping, kPing, sequence, "child")) {
      return false;
    }
    if (!send_message(*channels.to_parent,
                      make_message({kPong, sequence, self}), "child")) {
      return false;
    }
  }
  return true;
}

// Removes both channel names even when an exception unwinds the parent.  The
// child never runs this guard: it exits with _Exit and the parent owns
// cleanup.
struct name_guard {
  std::string to_child;
  std::string to_parent;

  name_guard() = default;
  name_guard(const name_guard &) = delete;
  auto operator=(const name_guard &) -> name_guard & = delete;
  name_guard(name_guard &&) = delete;
  auto operator=(name_guard &&) -> name_guard & = delete;

  ~name_guard() {
    (void)mpmc::shm::channel::remove(to_child);
    (void)mpmc::shm::channel::remove(to_parent);
  }
};

} // namespace

auto main() -> int try {
  std::string name;
  try {
    name = make_name();
  } catch (const std::exception &e) {
    example::print(stderr, example::format("03_ping_pong: {}\n", e.what()));
    return 1;
  }

  const std::string to_child = name + "-down";
  const std::string to_parent = name + "-up";
  name_guard guard{to_child, to_parent};
  const mpmc::shm::config config = make_config();
  pid_t child = -1;
  int failures = 0;
  std::optional<mpmc::shm::channel> down;
  std::optional<mpmc::shm::channel> uplink;

  try {
    // Create both channels before fork.  A concurrent creator is briefly
    // visible without a committed object, so letting the child race the
    // parent in connect() can return not_found; creating first lets the
    // child attach to a stable generation.
    down.emplace(mpmc::shm::channel::connect(to_child, config));
    uplink.emplace(mpmc::shm::channel::connect(to_parent, config));

    child = fork();
    if (child < 0) {
      std::perror("03_ping_pong: fork");
      return 1;
    }

    if (child == 0) {
      int result = 1;
      try {
        // Inherited handles are stale in the child.  This process is still
        // single-threaded, so the documented close-and-reconnect pattern is
        // safe: drop the copies, attach to the parent's generation, use only
        // the fresh handles, and close them before _Exit skips destructors.
        down.reset();
        uplink.reset();
        down.emplace(mpmc::shm::channel::connect(to_child, config));
        uplink.emplace(mpmc::shm::channel::connect(to_parent, config));
        result = child_exchange({&*down, &*uplink}, getppid()) ? 0 : 1;
      } catch (const std::exception &e) {
        example::print(stderr,
                       example::format("03_ping_pong: child: {}\n", e.what()));
        result = 1;
      }
      down.reset();
      uplink.reset();
      std::_Exit(result);
    }

    if (!parent_exchange({&*down, &*uplink}, child)) {
      ++failures;
      // Do not leave a peer blocked in receive while this run unwinds.
      (void)kill(child, SIGTERM);
    }

    int status = 0;
    if (waitpid(child, &status, 0) != child) {
      std::perror("03_ping_pong: waitpid");
      ++failures;
      // NOLINTNEXTLINE(misc-include-cleaner): Linux 18.1.8 glibc header model does not map <sys/wait.h> to WEXITSTATUS
    } else if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
      // NOLINTNEXTLINE(misc-include-cleaner): Linux 18.1.8 glibc header model does not map <sys/wait.h> to WIFSIGNALED
      if (WIFSIGNALED(status)) {
        example::print(
            stderr,
            example::format(
                "03_ping_pong: child killed by signal {}\n",
                // NOLINTNEXTLINE(misc-include-cleaner): Linux 18.1.8 glibc header model does not map <sys/wait.h> to WTERMSIG
                WTERMSIG(status)));
      } else {
        example::print(
            stderr,
            example::format("03_ping_pong: child exited with status {}\n",
                            WEXITSTATUS(status)));
      }
      ++failures;
    }

    // Close the parent handles before removing the names.  The guard below
    // also covers early errors.
    down.reset();
    uplink.reset();
  } catch (const std::exception &e) {
    example::print(stderr, example::format("03_ping_pong: {}\n", e.what()));
    if (child > 0) {
      (void)kill(child, SIGTERM);
      int status = 0;
      (void)waitpid(child, &status, 0);
    }
    return 1;
  }

  for (const std::string &channel_name : {to_child, to_parent}) {
    const mpmc::shm::status removed = mpmc::shm::channel::remove(channel_name);
    if (removed != mpmc::shm::status::ok &&
        removed != mpmc::shm::status::not_found) {
      example::print(
          stderr, example::format("03_ping_pong: remove({}) failed: {}\n",
                                  channel_name, mpmc::shm::strerror(removed)));
      ++failures;
    }
  }

  if (failures != 0) {
    example::print(stderr,
                   example::format("03_ping_pong: {} failure(s)\n", failures));
    return 1;
  }

  std::puts("03_ping_pong: ok (2 processes, 256 ping/pong rounds, both "
            "channels removed)");
  return 0;
} catch (const std::exception &e) {
  example::print(
      stderr,
      example::format("03_ping_pong: uncaught exception: {}\n", e.what()));
  return 1;
} catch (...) {
  example::print(stderr, "03_ping_pong: uncaught unknown exception\n");
  return 1;
}
