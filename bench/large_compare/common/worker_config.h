/*
 * Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
 * SPDX-License-Identifier: CPAL-1.0
 *
 * Worker configuration shared by the supervisor and the forked workers.
 * The supervisor writes one key=value file per role; the worker reads it.
 */

#ifndef LARGE_COMPARE_COMMON_WORKER_CONFIG_H // NOLINT(llvm-header-guard): the preferred guard embeds the checkout path
#define LARGE_COMPARE_COMMON_WORKER_CONFIG_H

#include "common/frame.h"
#include "common/stats.h"

#include <cstdint>
#include <fstream>
#include <map>
#include <string>

namespace large_compare {

struct worker_config {
  std::string adapter = "mpmc";
  bool producer = false;
  std::string run_id;
  std::string control_name;

  std::string data_name;
  std::string ack_name;

  std::string redis_socket;
  std::string redis_data_key;
  std::string redis_ack_key;

  std::string nats_host = "127.0.0.1";
  int nats_port = kDefaultNatsPort;
  std::string nats_subject;
  std::string nats_ack_subject;

  std::string iceoryx_service;
  std::string iceoryx_ack_service;

  std::uint64_t bytes = 0;
  std::uint64_t chunk = 0;
  std::uint64_t stream_id = 0;
  std::uint64_t window = 0;
  std::uint64_t slots = 0;
  std::uint64_t warmup_bytes = 0;
  std::uint64_t warmup_stream_id = 0;
  std::uint64_t deadline_ms = kDefaultDeadlineMs;
  std::uint16_t kind = kKindDocument;
  std::string track = "object";
  bool prezero = false;
  std::string first_touch = "unknown";
  std::string stats_path;
};

inline auto worker_config_map(const worker_config &config)
    -> std::map<std::string, std::string> {
  std::map<std::string, std::string> fields;
  fields["adapter"] = config.adapter;
  fields["role"] = config.producer ? "producer" : "consumer";
  fields["run_id"] = config.run_id;
  fields["control_name"] = config.control_name;
  fields["data_name"] = config.data_name;
  fields["ack_name"] = config.ack_name;
  fields["redis_socket"] = config.redis_socket;
  fields["redis_data_key"] = config.redis_data_key;
  fields["redis_ack_key"] = config.redis_ack_key;
  fields["nats_host"] = config.nats_host;
  fields["nats_port"] = std::to_string(config.nats_port);
  fields["nats_subject"] = config.nats_subject;
  fields["nats_ack_subject"] = config.nats_ack_subject;
  fields["iceoryx_service"] = config.iceoryx_service;
  fields["iceoryx_ack_service"] = config.iceoryx_ack_service;
  fields["bytes"] = std::to_string(config.bytes);
  fields["chunk"] = std::to_string(config.chunk);
  fields["stream_id"] = std::to_string(config.stream_id);
  fields["window"] = std::to_string(config.window);
  fields["slots"] = std::to_string(config.slots);
  fields["warmup_bytes"] = std::to_string(config.warmup_bytes);
  fields["warmup_stream_id"] = std::to_string(config.warmup_stream_id);
  fields["deadline_ms"] = std::to_string(config.deadline_ms);
  fields["kind"] = kind_name(config.kind);
  fields["track"] = config.track;
  fields["prezero"] = config.prezero ? "1" : "0";
  fields["first_touch"] = config.first_touch;
  fields["stats_path"] = config.stats_path;
  return fields;
}

inline auto write_worker_config(const std::string &path,
                                const worker_config &config,
                                std::string &error) -> bool {
  std::ofstream out(path);
  if (!out) {
    error = "could not open worker config";
    return false;
  }
  for (const auto &field : worker_config_map(config)) {
    out << field.first << '=' << field.second << '\n';
  }
  if (!out) {
    error = "could not write worker config";
    return false;
  }
  return true;
}

inline auto read_worker_config(const std::string &path, worker_config &config,
                               std::string &error) -> bool {
  std::ifstream input(path);
  if (!input) {
    error = "could not open worker config";
    return false;
  }
  std::map<std::string, std::string> fields;
  std::string line;
  while (std::getline(input, line)) {
    if (line.empty() || line[0] == '#') {
      continue;
    }
    const std::size_t equals = line.find('=');
    if (equals == std::string::npos) {
      error = "malformed worker config line";
      return false;
    }
    fields[line.substr(0, equals)] = line.substr(equals + 1);
  }

  const auto get = [&](const char *key, std::string &out) {
    const auto found = fields.find(key);
    if (found == fields.end()) {
      error = std::string("missing worker config field: ") + key;
      return false;
    }
    out = found->second;
    return true;
  };
  const auto get_u64 = [&](const char *key, std::uint64_t &out) {
    std::string text;
    if (!get(key, text)) {
      return false;
    }
    bool succeeded = false;
    out = parse_u64_arg(text.c_str(), succeeded);
    if (!succeeded) {
      error = std::string("invalid worker config field: ") + key;
      return false;
    }
    return true;
  };

  std::string role;
  std::string kind_text;
  if (!get("adapter", config.adapter) || !get("role", role) ||
      !get("run_id", config.run_id) ||
      !get("control_name", config.control_name) ||
      !get("data_name", config.data_name) ||
      !get("ack_name", config.ack_name) ||
      !get("redis_socket", config.redis_socket) ||
      !get("redis_data_key", config.redis_data_key) ||
      !get("redis_ack_key", config.redis_ack_key) ||
      !get("nats_host", config.nats_host) ||
      !get("nats_subject", config.nats_subject) ||
      !get("nats_ack_subject", config.nats_ack_subject) ||
      !get("iceoryx_service", config.iceoryx_service) ||
      !get("iceoryx_ack_service", config.iceoryx_ack_service) ||
      !get_u64("bytes", config.bytes) || !get_u64("chunk", config.chunk) ||
      !get_u64("stream_id", config.stream_id) ||
      !get_u64("window", config.window) || !get_u64("slots", config.slots) ||
      !get_u64("warmup_bytes", config.warmup_bytes) ||
      !get_u64("warmup_stream_id", config.warmup_stream_id) ||
      !get_u64("deadline_ms", config.deadline_ms) || !get("kind", kind_text) ||
      !get("track", config.track) || !get("stats_path", config.stats_path)) {
    return false;
  }
  std::uint64_t prezero = 0;
  if (!get_u64("prezero", prezero) || prezero > 1) {
    error = "invalid worker prezero field";
    return false;
  }
  config.prezero = prezero != 0;
  const auto first_touch = fields.find("first_touch");
  if (first_touch != fields.end()) {
    config.first_touch = first_touch->second;
  }
  if (!parse_kind(kind_text, config.kind)) {
    error = "invalid worker payload kind";
    return false;
  }
  if (role == "producer") {
    config.producer = true;
  } else if (role == "consumer") {
    config.producer = false;
  } else {
    error = "invalid worker role";
    return false;
  }
  std::uint64_t port = 0;
  if (!get_u64("nats_port", port) || port > UINT16_MAX) {
    error = "invalid nats port";
    return false;
  }
  config.nats_port = static_cast<int>(port);
  return true;
}

} // namespace large_compare

#endif // LARGE_COMPARE_COMMON_WORKER_CONFIG_H
