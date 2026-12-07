/*
 * Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
 * SPDX-License-Identifier: CPAL-1.0
 *
 * Adapter construction and supervisor-side cleanup.
 */

#ifndef LARGE_COMPARE_ADAPTERS_FACTORY_H // NOLINT(llvm-header-guard): the preferred guard embeds the checkout path
#define LARGE_COMPARE_ADAPTERS_FACTORY_H

#include "adapters/mpmc.h"
#include "adapters/nats.h"
#include "adapters/redis.h"
#include "common/worker_config.h"
#include "transport.h"

#include <memory>
#include <string>

namespace large_compare {

inline auto make_transport(const worker_config &config,
                           std::string &error) -> std::unique_ptr<transport> {
  if (config.adapter == "mpmc") {
    mpmc_transport::options options;
    options.data_name = config.data_name;
    options.ack_name = config.ack_name;
    options.slots = config.slots;
    options.slot_size = config.chunk + kHeaderBytes;
    options.open_deadline_ms = config.deadline_ms;
    options.first_touch = config.first_touch;
    return std::make_unique<mpmc_transport>(options);
  }
  if (config.adapter == "redis") {
    redis_transport::options options;
    options.socket_path = config.redis_socket;
    options.data_key = config.redis_data_key;
    options.ack_key = config.redis_ack_key;
    options.chunk = config.chunk;
    return std::make_unique<redis_transport>(options);
  }
  if (config.adapter == "nats") {
    nats_transport::options options;
    options.host = config.nats_host;
    options.port = config.nats_port;
    options.subject = config.nats_subject;
    options.ack_subject = config.nats_ack_subject;
    options.chunk = config.chunk;
    return std::make_unique<nats_transport>(options);
  }
  error = "adapter is not implemented in this build: " + config.adapter;
  return nullptr;
}

inline auto cleanup_adapter(const worker_config &config,
                            std::string &error) -> bool {
  if (config.adapter == "mpmc") {
    const mpmc::shm::status data = mpmc::shm::channel::remove(config.data_name);
    const mpmc::shm::status ack = mpmc::shm::channel::remove(config.ack_name);
    const auto acceptable = [](mpmc::shm::status status) {
      return status == mpmc::shm::status::ok ||
             status == mpmc::shm::status::not_found;
    };
    if (!acceptable(data) || !acceptable(ack)) {
      error = "mpmc cleanup failed";
      return false;
    }
    return true;
  }
  if (config.adapter == "redis") {
    if (config.redis_socket.empty()) {
      return true;
    }
    std::string local_error;
    const int descriptor = connect_unix(config.redis_socket, local_error);
    if (descriptor < 0) {
      error = "redis cleanup: " + local_error;
      return false;
    }
    const auto bulk = [](const std::string &value) {
      return "$" + std::to_string(value.size()) + "\r\n" + value + "\r\n";
    };
    const std::string command = "*3\r\n$3\r\nDEL\r\n" +
                                bulk(config.redis_data_key) +
                                bulk(config.redis_ack_key);
    const std::uint64_t deadline = now_ns() + UINT64_C(5000000000);
    bool succeeded = write_all(
        {descriptor, command.data(), command.size(), deadline}, error);
    if (succeeded) {
      socket_reader reader(descriptor);
      std::string line;
      const int result = reader.read_line(line, {4096, deadline}, error);
      succeeded = result == 1 && !line.empty() && line[0] == ':';
    }
    ::close(descriptor);
    if (!succeeded) {
      if (error.empty()) {
        error = "redis cleanup failed";
      }
      return false;
    }
    return true;
  }
  if (config.adapter == "nats" || config.adapter == "iceoryx2") {
    return true;
  }
  return true;
}

} // namespace large_compare

#endif // LARGE_COMPARE_ADAPTERS_FACTORY_H
