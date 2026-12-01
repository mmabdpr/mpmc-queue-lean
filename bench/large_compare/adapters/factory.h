/*
 * Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
 * SPDX-License-Identifier: CPAL-1.0
 *
 * Adapter construction and supervisor-side cleanup.
 */

#ifndef LARGE_COMPARE_ADAPTERS_FACTORY_H
#define LARGE_COMPARE_ADAPTERS_FACTORY_H

#include "adapters/mpmc.h"
#include "adapters/nats.h"
#include "adapters/redis.h"
#include "common/worker_config.h"
#include "transport.h"

#include <memory>
#include <string>

namespace large_compare {

inline std::unique_ptr<transport> make_transport(const worker_config &config,
                                                 std::string &error) {
  if (config.adapter == "mpmc") {
    mpmc_transport::options options;
    options.data_name = config.data_name;
    options.ack_name = config.ack_name;
    options.slots = config.slots;
    options.slot_size = config.chunk + kHeaderBytes;
    options.open_deadline_ms = config.deadline_ms;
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

inline bool cleanup_adapter(const worker_config &config, std::string &error) {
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
    /* The producer clears both lists before the run. The supervisor has no
     * Redis client, so it records cleanup as adapter-owned. */
    return true;
  }
  if (config.adapter == "nats" || config.adapter == "iceoryx2") {
    return true;
  }
  return true;
}

} // namespace large_compare

#endif /* LARGE_COMPARE_ADAPTERS_FACTORY_H */
