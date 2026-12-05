/*
 * Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
 * SPDX-License-Identifier: CPAL-1.0
 *
 * mpmc_shm adapter: one zero-copy data channel and one small reverse ack
 * channel per stream. The data channel is a dedicated 1P1C stream.
 */

#ifndef LARGE_COMPARE_ADAPTERS_MPMC_H // NOLINT(llvm-header-guard): the preferred guard embeds the checkout path
#define LARGE_COMPARE_ADAPTERS_MPMC_H

#include "common/stats.h"
#include "transport.h"

#include "mpmc/shm.hpp"

#include <array>
#include <cstddef>
#include <cstdio>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>

namespace large_compare {

inline constexpr int kDefaultOpenDeadlineMs = 30000;
inline constexpr std::size_t kConfigJsonBytes = 512;

class mpmc_transport final : public transport {
public:
  struct options {
    std::string data_name;
    std::string ack_name;
    std::uint64_t slots = 2;
    std::uint64_t slot_size = 0;
    std::uint64_t open_deadline_ms = kDefaultOpenDeadlineMs;
    std::string first_touch = "unknown";
  };

  explicit mpmc_transport(options opts) : opts_(std::move(opts)) {}

  mpmc_transport(const mpmc_transport &) = delete;
  auto operator=(const mpmc_transport &) -> mpmc_transport & = delete;
  mpmc_transport(mpmc_transport &&) = delete;
  auto operator=(mpmc_transport &&) -> mpmc_transport & = delete;

  ~mpmc_transport() override { close(); }

  [[nodiscard]] auto name() const -> const char * override { return "mpmc"; }
  [[nodiscard]] auto is_shared_memory() const -> bool override { return true; }

  auto producer_open(std::string &error) -> bool override {
    return open_common(error);
  }
  auto consumer_open(std::string &error) -> bool override {
    return open_common(error);
  }

  auto send(frame_header &header, std::uint64_t payload_len,
            const fill_fn &fill, std::uint64_t deadline_ns,
            std::string &error) -> int override {
    (void)deadline_ns;
    if (!data_) {
      error = "mpmc data channel is not open";
      return -1;
    }
    if (payload_len + kHeaderBytes > opts_.slot_size) {
      error = "mpmc slot is too small for the framed chunk";
      return -1;
    }
    try {
      const mpmc::shm::status status =
          data_->send_with([&](std::uint8_t *buffer, std::uint64_t capacity) {
            if (capacity < kHeaderBytes + payload_len) {
              throw std::runtime_error("mpmc slot is too small");
            }
            const std::span<std::uint8_t> slot(
                buffer, static_cast<std::size_t>(capacity));
            fill(slot.subspan(kHeaderBytes).data(), payload_len);
            encode_header(slot, header);
            return kHeaderBytes + payload_len;
          });
      if (status == mpmc::shm::status::ok) {
        return 1;
      }
      if (status == mpmc::shm::status::no_buffer) {
        return 0;
      }
      error = std::string("mpmc send: ") + mpmc::shm::strerror(status);
      return -1;
    } catch (const std::exception &failure) {
      error = std::string("mpmc send: ") + failure.what();
      return -1;
    }
  }

  auto receive(chunk_view &view, std::uint64_t deadline_ns,
               std::string &error) -> int override {
    (void)deadline_ns;
    if (!data_) {
      error = "mpmc data channel is not open";
      return -1;
    }
    if (current_.valid()) {
      error = "mpmc receive called with an unreleased message";
      return -1;
    }
    const mpmc::shm::status status = data_->try_recv(current_);
    if (status == mpmc::shm::status::empty) {
      return 0;
    }
    if (status != mpmc::shm::status::ok) {
      error = std::string("mpmc receive: ") + mpmc::shm::strerror(status);
      return -1;
    }
    view.data = current_.data();
    view.size = current_.size();
    view.token = nullptr;
    return 1;
  }

  auto release(chunk_view &view, std::string &error) -> int override {
    (void)view;
    if (!current_.valid()) {
      return 1;
    }
    const mpmc::shm::status status = current_.release();
    if (status != mpmc::shm::status::ok) {
      error = std::string("mpmc release: ") + mpmc::shm::strerror(status);
      return -1;
    }
    return 1;
  }

  auto send_ack(const ack_send &request, std::string &error) -> int override {
    const std::uint64_t bytes = request.bytes;
    const std::uint64_t deadline_ns = request.deadline_ns;
    (void)deadline_ns;
    if (!ack_) {
      error = "mpmc ack channel is not open";
      return -1;
    }
    std::array<std::uint8_t, kWordBytes> payload{};
    put_u64(payload, bytes);
    const mpmc::shm::status status =
        ack_->try_send(payload.data(), payload.size());
    if (status == mpmc::shm::status::ok) {
      return 1;
    }
    if (status == mpmc::shm::status::no_buffer) {
      return 0;
    }
    error = std::string("mpmc ack: ") + mpmc::shm::strerror(status);
    return -1;
  }

  auto poll_ack(std::uint64_t &bytes, std::uint64_t deadline_ns,
                std::string &error) -> int override {
    (void)deadline_ns;
    if (!ack_) {
      error = "mpmc ack channel is not open";
      return -1;
    }
    mpmc::shm::message message;
    const mpmc::shm::status status = ack_->try_recv(message);
    if (status == mpmc::shm::status::empty) {
      return 0;
    }
    if (status != mpmc::shm::status::ok) {
      error = std::string("mpmc ack receive: ") + mpmc::shm::strerror(status);
      return -1;
    }
    if (message.size() != kWordBytes) {
      error = "mpmc ack has the wrong size";
      return -1;
    }
    bytes =
        get_u64(std::span<const std::uint8_t>(message.data(), message.size()));
    const mpmc::shm::status released = message.release();
    if (released != mpmc::shm::status::ok) {
      error = std::string("mpmc ack release: ") + mpmc::shm::strerror(released);
      return -1;
    }
    return 1;
  }

  /*
   * Close local handles only. The supervisor owns retirement so that one
   * worker exiting early cannot unlink the generation under its peer.
   */
  void close() override {
    current_ = mpmc::shm::message();
    data_.reset();
    ack_.reset();
  }

  [[nodiscard]] auto config_json() const -> std::string override {
    std::array<char, kConfigJsonBytes> buffer{};
    (void)std::snprintf(
        buffer.data(), buffer.size(),
        "{\"data\":\"%s\",\"ack\":\"%s\",\"slots\":%llu,"
        "\"slot_size\":%llu,\"subscriber_slots\":0,"
        "\"pool_slots\":%llu,\"initial_slice_bytes\":0,"
        "\"first_touch\":\"%s\",\"page_coverage\":\"not_asserted\"}",
        json_escape(opts_.data_name).c_str(),
        json_escape(opts_.ack_name).c_str(),
        static_cast<unsigned long long>(opts_.slots),
        static_cast<unsigned long long>(opts_.slot_size),
        static_cast<unsigned long long>(opts_.slots),
        json_escape(opts_.first_touch).c_str());
    return {buffer.data()};
  }

  [[nodiscard]] auto max_framed_chunk() const -> std::uint64_t override {
    return opts_.slot_size > kHeaderBytes ? opts_.slot_size - kHeaderBytes : 0;
  }

private:
  static auto connect_retry(const std::string &name,
                            const mpmc::shm::config &config,
                            std::unique_ptr<mpmc::shm::channel> &out,
                            const char *what, std::string &error,
                            std::uint64_t deadline) -> bool {
    for (;;) {
      try {
        out = std::make_unique<mpmc::shm::channel>(
            mpmc::shm::channel::connect(name, config));
        return true;
      } catch (const mpmc::shm::error &failure) {
        const bool transient =
            failure.code() == mpmc::shm::status::busy ||
            failure.code() == mpmc::shm::status::not_found ||
            failure.code() == mpmc::shm::status::name_collision;
        if (transient && now_ns() < deadline) {
          spin_pause();
          continue;
        }
        error = std::string("mpmc connect ") + what + ": " + failure.what();
        return false;
      } catch (const std::exception &failure) {
        error = std::string("mpmc connect ") + what + ": " + failure.what();
        return false;
      }
    }
  }

  auto open_common(std::string &error) -> bool {
    const std::uint64_t deadline =
        now_ns() + opts_.open_deadline_ms * UINT64_C(1000000);
    const mpmc::shm::config data_config{opts_.slots, opts_.slot_size,
                                        mpmc::shm::peers::same_uid};
    const mpmc::shm::config ack_config{64, 8, mpmc::shm::peers::same_uid};
    if (!connect_retry(opts_.data_name, data_config, data_, "data", error,
                       deadline)) {
      return false;
    }
    if (!connect_retry(opts_.ack_name, ack_config, ack_, "ack", error,
                       deadline)) {
      data_.reset();
      return false;
    }
    return true;
  }

  options opts_;
  std::unique_ptr<mpmc::shm::channel> data_;
  std::unique_ptr<mpmc::shm::channel> ack_;
  mpmc::shm::message current_;
};

} // namespace large_compare

#endif // LARGE_COMPARE_ADAPTERS_MPMC_H
