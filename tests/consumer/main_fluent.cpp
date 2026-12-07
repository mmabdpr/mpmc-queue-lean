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
/* Installed-package smoke test for the C++20 fluent interface target. */
#include <mpmc/shm.hpp>
#include <mpmc/shm_fluent.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <string>

#include <unistd.h>

constexpr std::uint64_t kSlots = 4;
constexpr std::uint64_t kSlotBytes = 64;
constexpr std::byte kPayloadByte = std::byte{0xff};
constexpr int kExitRemoveFailed = 5;

auto main() -> int try {
  namespace fluent = mpmc::shm::fluent;
  const std::string name = "mpmc-consumer-fluent-" +
                           std::to_string(static_cast<std::int64_t>(getpid()));

  auto producer = mpmc::shm::channel::connect(
      name, {kSlots, kSlotBytes, mpmc::shm::peers::same_uid});
  auto channel = fluent::channel::connect(
      name, {kSlots, kSlotBytes, mpmc::shm::peers::same_uid});

  const std::array<std::byte, 4> payload = {std::byte{0x00}, kPayloadByte,
                                            std::byte{0x01}, std::byte{0x02}};
  if (producer.try_send(payload.data(), payload.size()) !=
      mpmc::shm::status::ok) {
    (void)std::fputs("consumer-fluent: send failed\n", stderr);
    return 1;
  }

  bool seen = false;
  const auto result = channel.consume().take(1).try_for_each_borrowed(
      [&](fluent::borrow_ref &borrow) {
        if (borrow.size() != sizeof(payload) || borrow[0] != std::byte{0x00} ||
            borrow[1] != kPayloadByte) {
          return fluent::flow::stop;
        }
        seen = true;
        return fluent::flow::next;
      });
  if (!result.ok() || result.receives != 1 || result.releases != 1 || !seen ||
      channel.outstanding() != 0) {
    (void)std::fputs("consumer-fluent: terminal failed\n", stderr);
    return 2;
  }

  if (producer.try_send("x", 1) != mpmc::shm::status::ok) {
    (void)std::fputs("consumer-fluent: second send failed\n", stderr);
    return 3;
  }
  const auto second = channel.consume().take(1).try_for_each_borrowed(
      [](fluent::borrow_ref &borrow) {
        return borrow.size() == 1 ? fluent::flow::next : fluent::flow::stop;
      });
  if (second.status != fluent::drain_status::completed ||
      second.releases != 1) {
    (void)std::fputs("consumer-fluent: reuse failed\n", stderr);
    return 4;
  }

  if (fluent::channel::remove(name) != mpmc::shm::status::ok) {
    (void)std::fputs("consumer-fluent: remove failed\n", stderr);
    return kExitRemoveFailed;
  }
  std::puts("consumer-fluent: ok");
  return 0;
} catch (const std::exception &e) {
  (void)std::fputs("consumer-fluent: uncaught exception: ", stderr);
  (void)std::fputs(e.what(), stderr);
  (void)std::fputs("\n", stderr);
  return 1;
} catch (...) {
  (void)std::fputs("consumer-fluent: uncaught unknown exception\n", stderr);
  return 1;
}
