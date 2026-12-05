/*
 * Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
 * SPDX-License-Identifier: CPAL-1.0
 *
 * Adapter interface for the large-object comparison harness.
 */

#ifndef LARGE_COMPARE_TRANSPORT_H // NOLINT(llvm-header-guard): the preferred guard embeds the checkout path
#define LARGE_COMPARE_TRANSPORT_H

#include "common/frame.h"

#include <cstdint>
#include <functional>
#include <string>

namespace large_compare {

struct chunk_view {
  const std::uint8_t *data = nullptr;
  std::uint64_t size = 0;
  void *token = nullptr;
};

struct ack_send {
  std::uint64_t bytes;
  std::uint64_t deadline_ns;
};

/*
 * Fill exactly `len` bytes of the destination. The producer owns the header;
 * the callback may update `header.checksum` through its capture before the
 * adapter encodes the header. Called inside the transport's send path so a
 * shared-memory adapter can fill the slot in place.
 */
using fill_fn = std::function<void(std::uint8_t *, std::uint64_t)>;

class transport {
public:
  transport() = default;
  transport(const transport &) = default;
  auto operator=(const transport &) -> transport & = default;
  transport(transport &&) = default;
  auto operator=(transport &&) -> transport & = default;
  virtual ~transport() = default;

  [[nodiscard]] virtual auto name() const -> const char * = 0;
  [[nodiscard]] virtual auto is_shared_memory() const -> bool = 0;

  virtual auto producer_open(std::string &error) -> bool = 0;
  virtual auto consumer_open(std::string &error) -> bool = 0;

  /*
   * 1 = sent, 0 = retryable (no slot/backpressure), -1 = fatal.
   * The adapter encodes the header after `fill` returns.
   */
  virtual auto send(frame_header &header, std::uint64_t payload_len,
                    const fill_fn &fill, std::uint64_t deadline_ns,
                    std::string &error) -> int = 0;

  /* 1 = received, 0 = empty, -1 = fatal. The view is valid until release. */
  virtual auto receive(chunk_view &view, std::uint64_t deadline_ns,
                       std::string &error) -> int = 0;
  /* 1 = released, -1 = fatal. A release failure is a failed run. */
  virtual auto release(chunk_view &view, std::string &error) -> int = 0;

  /* Consumer -> producer credit return. 1 = queued, 0 = retry, -1 = fatal. */
  virtual auto send_ack(const ack_send &request, std::string &error) -> int = 0;

  /* Producer poll. 1 = one ack, 0 = none, -1 = fatal. */
  virtual auto poll_ack(std::uint64_t &bytes, std::uint64_t deadline_ns,
                        std::string &error) -> int = 0;

  virtual void close() = 0;

  /* Optional adapter-specific configuration for the result row. */
  [[nodiscard]] virtual auto config_json() const -> std::string { return "{}"; }

  /* Effective maximum framed chunk size, or zero when unbounded. */
  [[nodiscard]] virtual auto max_framed_chunk() const -> std::uint64_t {
    return 0;
  }
};

} // namespace large_compare

#endif // LARGE_COMPARE_TRANSPORT_H
