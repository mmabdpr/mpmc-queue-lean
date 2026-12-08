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
 * Cross-language demo: the C++ creator and participant.
 *
 * The C++ process runs first and creates all three inbox channels.  It then
 * announces readiness on stdout so the runner can start the C# and Rust
 * processes, which attach to the same names.  Every participant sends one
 * hello and one echo to each other participant's inbox, and reads only its
 * own inbox.  A single FIFO cannot address three consumers deterministically,
 * so the creator establishes one named channel per receiver.
 *
 * Usage:
 *   cpp_node --role creator --base NAME
 *   cpp_node --role cleanup --base NAME
 */

#include "mpmc/shm.hpp"

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace {

constexpr std::uint64_t kSlots = 16;
constexpr std::uint64_t kSlotSize = 128;
constexpr std::chrono::seconds kTimeout{20};
constexpr std::chrono::milliseconds kPollPause{1};

struct participant {
  std::string_view name;
  int id;
};

constexpr std::array<participant, 3> kParticipants = {
    {{"cpp", 1}, {"csharp", 2}, {"rust", 3}}};
constexpr std::size_t kSelf = 0;
constexpr int kTotal = 6;
constexpr std::size_t kExchangeCount = (kParticipants.size() - 1) * 2;

auto now() -> std::chrono::steady_clock::time_point {
  return std::chrono::steady_clock::now();
}

auto config() -> mpmc::shm::config {
  return {kSlots, kSlotSize, mpmc::shm::peers::same_uid};
}

auto channel_name(const std::string &base,
                  std::string_view language) -> std::string {
  std::string name(base);
  name.append("-to-").append(language);
  if (name.size() >= MPMC_SHM_NAME_MAX) {
    throw std::runtime_error("channel name is outside the public limit");
  }
  return name;
}

auto connect_retry(std::string_view name,
                   std::chrono::steady_clock::time_point deadline)
    -> mpmc::shm::channel {
  for (;;) {
    try {
      return mpmc::shm::channel::connect(name, config());
    } catch (const mpmc::shm::error &error) {
      const mpmc::shm::status code = error.code();
      if ((code != mpmc::shm::status::busy &&
           code != mpmc::shm::status::timeout) ||
          now() >= deadline) {
        throw;
      }
      std::this_thread::sleep_for(kPollPause);
    }
  }
}

auto message(std::string_view source, std::string_view destination,
             std::string_view phase, int step, int value) -> std::string {
  std::string text = "mpmc-xlang/1 ";
  text.append(source)
      .append(" ")
      .append(destination)
      .append(" ")
      .append(phase)
      .append(" ")
      .append(std::to_string(step))
      .append(" ")
      .append(std::to_string(value));
  return text;
}

auto expected_message(std::size_t peer, std::string_view phase,
                      int step) -> std::string {
  const int value = phase == "hello" ? kParticipants.at(peer).id : kTotal;
  return message(kParticipants.at(peer).name, kParticipants.at(kSelf).name,
                 phase, step, value);
}

void send_with_deadline(mpmc::shm::channel &channel, std::string_view payload,
                        std::chrono::steady_clock::time_point deadline) {
  for (;;) {
    const mpmc::shm::status status = channel.try_send(payload);
    if (status == mpmc::shm::status::ok) {
      return;
    }
    if (status == mpmc::shm::status::no_buffer && now() < deadline) {
      std::this_thread::sleep_for(kPollPause);
      continue;
    }
    throw std::runtime_error("send failed: " +
                             std::string(mpmc::shm::strerror(status)));
  }
}

auto receive_with_deadline(mpmc::shm::channel &channel,
                           std::chrono::steady_clock::time_point deadline)
    -> std::string {
  for (;;) {
    mpmc::shm::message received;
    const mpmc::shm::status status = channel.try_recv(received);
    if (status == mpmc::shm::status::ok) {
      std::string payload(received.begin(), received.end());
      const mpmc::shm::status released = received.release();
      if (released != mpmc::shm::status::ok) {
        throw std::runtime_error("release failed: " +
                                 std::string(mpmc::shm::strerror(released)));
      }
      return payload;
    }
    if (status == mpmc::shm::status::empty && now() < deadline) {
      std::this_thread::sleep_for(kPollPause);
      continue;
    }
    if (status == mpmc::shm::status::empty) {
      throw std::runtime_error("timed out waiting for a message");
    }
    throw std::runtime_error("receive failed: " +
                             std::string(mpmc::shm::strerror(status)));
  }
}

void expect_exchange(mpmc::shm::channel &inbox,
                     std::chrono::steady_clock::time_point deadline) {
  std::array<std::string, kExchangeCount> expected;
  std::size_t next = 0;
  for (std::size_t peer = 0; peer < kParticipants.size(); ++peer) {
    if (peer == kSelf) {
      continue;
    }
    expected.at(next) = expected_message(peer, "hello", 0);
    ++next;
    expected.at(next) = expected_message(peer, "echo", 1);
    ++next;
  }

  std::array<bool, kExchangeCount> seen{};
  for (std::size_t count = 0; count < kExchangeCount; ++count) {
    const std::string received = receive_with_deadline(inbox, deadline);
    bool matched = false;
    for (std::size_t index = 0; index < expected.size(); ++index) {
      if (!seen.at(index) && received == expected.at(index)) {
        seen.at(index) = true;
        matched = true;
        break;
      }
    }
    if (!matched) {
      throw std::runtime_error("unexpected or duplicate exchange payload: " +
                               received);
    }
  }
}

auto run_creator(const std::string &base) -> int {
  const auto deadline = now() + kTimeout;
  std::vector<mpmc::shm::channel> channels;
  channels.reserve(kParticipants.size());
  for (const participant &peer : kParticipants) {
    channels.push_back(connect_retry(channel_name(base, peer.name), deadline));
  }

  std::cout << "cross_language: ready\n";
  std::cout.flush();

  for (std::size_t peer = 0; peer < kParticipants.size(); ++peer) {
    if (peer == kSelf) {
      continue;
    }
    send_with_deadline(channels.at(peer),
                       message(kParticipants.at(kSelf).name,
                               kParticipants.at(peer).name, "hello", 0,
                               kParticipants.at(kSelf).id),
                       deadline);
  }

  for (std::size_t peer = 0; peer < kParticipants.size(); ++peer) {
    if (peer == kSelf) {
      continue;
    }
    send_with_deadline(channels.at(peer),
                       message(kParticipants.at(kSelf).name,
                               kParticipants.at(peer).name, "echo", 1, kTotal),
                       deadline);
  }
  expect_exchange(channels.at(kSelf), deadline);

  for (const participant &peer : kParticipants) {
    (void)mpmc::shm::channel::remove(channel_name(base, peer.name));
  }

  std::cout << "cross_language: cpp sent=4 received=4 "
               "peers=cpp:0,csharp:2,rust:2\n";
  return 0;
}

auto run_cleanup(const std::string &base) -> int {
  for (const participant &peer : kParticipants) {
    (void)mpmc::shm::channel::remove(channel_name(base, peer.name));
  }
  return 0;
}

struct arguments {
  bool cleanup{};
  std::string base;
};

auto parse_arguments(int argc, char **argv) -> arguments {
  arguments parsed;
  std::optional<bool> cleanup;
  std::optional<std::string> base;
  int index = 1;
  while (index < argc) {
    // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-pointer-arithmetic): main's argv is a raw pointer array with no C++17 span interface
    const std::string_view flag(argv[index]);
    ++index;
    if (index >= argc) {
      throw std::runtime_error(std::string(flag) + " needs a value");
    }
    // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-pointer-arithmetic): main's argv is a raw pointer array with no C++17 span interface
    const std::string_view value(argv[index]);
    if (flag == "--role") {
      if (value == "creator") {
        cleanup = false;
      } else if (value == "cleanup") {
        cleanup = true;
      } else {
        throw std::runtime_error("unknown role: " + std::string(value));
      }
    } else if (flag == "--base") {
      base = std::string(value);
    } else {
      throw std::runtime_error("unknown argument: " + std::string(flag));
    }
    ++index;
  }
  if (!cleanup || !base) {
    throw std::runtime_error(
        "usage: cpp_node --role creator|cleanup --base NAME");
  }
  parsed.cleanup = cleanup.value();
  parsed.base = base.value();
  return parsed;
}

} // namespace

auto main(int argc, char **argv) -> int {
  try {
    const arguments parsed = parse_arguments(argc, argv);
    return parsed.cleanup ? run_cleanup(parsed.base) : run_creator(parsed.base);
  } catch (const std::exception &error) {
    std::cerr << "cross_language cpp failed: " << error.what() << '\n';
    return 1;
  }
}
