/*
 * Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
 * SPDX-License-Identifier: CPAL-1.0
 *
 * Producer/consumer worker for the large-object comparison harness.
 */

#ifndef LARGE_COMPARE_COMMON_WORKER_H // NOLINT(llvm-header-guard): the preferred guard embeds the checkout path
#define LARGE_COMPARE_COMMON_WORKER_H

#include "adapters/factory.h"
#include "common/control.h"
#include "common/payload.h"
#include "common/stats.h"
#include "common/worker_config.h"
#include "transport.h"

#include <cstdint>
#include <cstring>
#include <fstream>
#include <functional>
#include <span>
#include <string>

namespace large_compare {

inline constexpr double kP50Quantile = 0.50;

struct worker_result {
  std::string role;
  bool measured = false;
  std::uint64_t start_ns = 0;
  std::uint64_t done_ns = 0;
  std::uint64_t sent = 0;
  std::uint64_t received = 0;
  std::uint64_t acked = 0;
  std::uint64_t payload_bytes = 0;
  std::uint64_t touch = 0;
  std::uint64_t missing_timestamps = 0;
  std::uint64_t cpu_ns = 0;
  std::uint64_t rss_bytes = 0;
  std::string transport_config;
  histogram fill_ns;
  histogram hash_ns;
  histogram send_ns;
  histogram receive_ns;
  histogram validate_ns;
  histogram payload_check_ns;
  histogram latency_ns;
  histogram validated_latency_ns;
  std::string error;
};

/*
 * Liveness sampling cadence, matched with the Rust adapter: abort is checked on
 * every call, while the clock and getppid syscalls run every 256th call. Both
 * measured send loops make one sampled check per chunk, so neither side pays a
 * syscall per chunk on its own. At the runner's deadlines this still notices a
 * killed supervisor or an expired deadline well before the transfer deadline.
 */
inline constexpr std::uint64_t kLivenessCheckInterval = 256;

inline auto worker_alive(control_region &control, std::uint64_t deadline_ns,
                         std::uint64_t &checks, std::string &error) -> bool {
  const bool sampled = (checks++ & (kLivenessCheckInterval - 1)) == 0;
  if (control.abort_requested()) {
    error = "supervisor requested abort";
    return false;
  }
  if (!sampled) {
    return true;
  }
  if (now_ns() > deadline_ns) {
    error = "worker deadline exceeded";
    return false;
  }
  const std::uint64_t expected = control.supervisor_pid();
  const auto parent = static_cast<std::uint64_t>(::getppid());
  if ((expected != 0 && parent != expected) || (expected == 0 && parent == 1)) {
    error = "supervisor exited";
    return false;
  }
  return true;
}

inline auto wait_for_start(control_region &control, std::uint64_t deadline_ns,
                           std::string &error) -> bool {
  std::uint64_t checks = 0;
  while (!control.started()) {
    if (!worker_alive(control, deadline_ns, checks, error)) {
      return false;
    }
    spin_pause();
  }
  return true;
}

/* One fill callback per producer stream, updated per chunk. Capturing only a
 * pointer keeps it inside std::function's small-object buffer, so the measured
 * send path allocates nothing. */
struct producer_fill_context {
  const worker_config *config = nullptr;
  control_region *control = nullptr;
  const geometry *geo = nullptr;
  std::uint64_t stream_id = 0;
  frame_header *header = nullptr;
  std::uint64_t published_index = 0;
  std::uint64_t hash = kHashOffset;
  bool ok = true;
  std::uint64_t fill_ns = 0;
  std::uint64_t hash_ns = 0;

  void begin(frame_header &next, std::uint64_t index) {
    header = &next;
    published_index = index;
    ok = true;
    fill_ns = 0;
    hash_ns = 0;
  }

  void operator()(std::uint8_t *destination, std::uint64_t length) {
    const std::span<std::uint8_t> bytes(destination,
                                        static_cast<std::size_t>(length));
    if (config->prezero && config->adapter == "mpmc") {
      std::memset(bytes.data(), 0, bytes.size());
    }
    const std::uint64_t fill_started = now_ns();
    ok = fill_payload(geo->kind, {stream_id, header->offset}, bytes);
    const std::uint64_t fill_done = now_ns();
    if (config->track == "object") {
      hash = hash_update(hash, bytes);
      header->checksum = hash;
    }
    const std::uint64_t hash_done = now_ns();
    /* The timestamp is visible before the publish/first socket write. */
    control_store(control->published_slot(published_index), hash_done,
                  __ATOMIC_RELEASE);
    fill_ns = fill_done - fill_started;
    hash_ns = hash_done - fill_done;
  }
};

struct producer_state {
  transport *channel;
  control_region *control;
  const worker_config *config;
  const geometry *geo;
  std::uint64_t stream_id;
  bool measured;
  worker_result *result;
  std::string *error;
  std::uint64_t sent = 0;
  std::uint64_t acked = 0;
  std::uint64_t checks = 0;
  std::uint64_t deadline = 0;
  producer_fill_context fill_context;

  producer_state(transport &channel_arg, control_region &control_arg,
                 const worker_config &config_arg, const geometry &geo_arg,
                 std::uint64_t stream_id_arg, bool measured_arg,
                 worker_result &result_arg, std::string &error_arg)
      : channel(&channel_arg), control(&control_arg), config(&config_arg),
        geo(&geo_arg), stream_id(stream_id_arg), measured(measured_arg),
        result(&result_arg), error(&error_arg),
        deadline(now_ns() + config_arg.deadline_ms * UINT64_C(1000000)) {
    fill_context.config = &config_arg;
    fill_context.control = &control_arg;
    fill_context.geo = &geo_arg;
    fill_context.stream_id = stream_id_arg;
  }
};

inline void refresh_deadline(producer_state &state) {
  state.deadline = now_ns() + state.config->deadline_ms * UINT64_C(1000000);
}

enum class ack_step : std::uint8_t { retry, done, failed };

inline auto apply_ack(producer_state &state, std::uint64_t count,
                      bool blocking) -> ack_step {
  if (count == 0) {
    *state.error = "zero ack count";
    return ack_step::failed;
  }
  if (count <= state.acked) {
    /* A duplicate is harmless, but it must not bypass liveness. */
    if (!worker_alive(*state.control, state.deadline, state.checks,
                      *state.error)) {
      return ack_step::failed;
    }
    return ack_step::retry;
  }
  if (count > state.sent) {
    *state.error = "ack received for an unsent chunk";
    return ack_step::failed;
  }
  if (count != state.acked + 1) {
    *state.error = "ack gap";
    return ack_step::failed;
  }
  state.acked = count;
  if (state.measured) {
    state.result->acked = state.acked;
  }
  /* Match the Rust worker: any validated chunk renews the deadline, whether
   * the poll was blocking or non-blocking. */
  refresh_deadline(state);
  return blocking ? ack_step::done : ack_step::retry;
}

inline auto poll_acks(producer_state &state, bool blocking) -> bool {
  for (;;) {
    std::uint64_t count = 0;
    const int status =
        state.channel->poll_ack(count, state.deadline, *state.error);
    if (status < 0) {
      return false;
    }
    if (status == 1) {
      const ack_step step = apply_ack(state, count, blocking);
      if (step == ack_step::failed) {
        return false;
      }
      if (step == ack_step::done) {
        return true;
      }
      continue;
    }
    if (!blocking) {
      return true;
    }
    if (!worker_alive(*state.control, state.deadline, state.checks,
                      *state.error)) {
      return false;
    }
    spin_pause();
  }
}

inline auto make_chunk_header(const producer_state &state,
                              std::uint64_t payload_len) -> frame_header {
  frame_header header{};
  header.stream_id = state.stream_id;
  header.total_bytes = state.geo->total_bytes;
  header.offset = state.sent * state.geo->chunk_bytes;
  header.payload_bytes = static_cast<std::uint32_t>(payload_len);
  header.chunk_index = static_cast<std::uint32_t>(state.sent);
  header.chunk_count = static_cast<std::uint32_t>(state.geo->chunk_count);
  header.kind = state.geo->kind;
  header.flags = state.sent + 1 == state.geo->chunk_count
                     ? static_cast<std::uint16_t>(kFlagLast)
                     : 0;
  header.checksum = 0;
  return header;
}

enum class send_step : std::uint8_t { retry, sent, failed };

inline auto send_chunk(producer_state &state) -> send_step {
  const std::uint64_t payload_len = chunk_payload(
      {state.geo->total_bytes, state.geo->chunk_bytes}, state.sent);
  frame_header header = make_chunk_header(state, payload_len);
  state.fill_context.begin(header, state.sent);

  const std::uint64_t send_started = now_ns();
  const fill_fn fill = std::ref(state.fill_context);
  const int status = state.channel->send(header, payload_len, fill,
                                         state.deadline, *state.error);
  const std::uint64_t send_elapsed = now_ns() - send_started;
  if (status < 0) {
    return send_step::failed;
  }
  if (!state.fill_context.ok) {
    *state.error = "payload fill rejected the chunk geometry";
    return send_step::failed;
  }
  if (status == 0) {
    /* No slot: the callback was not called, so no state was committed. */
    if (!worker_alive(*state.control, state.deadline, state.checks,
                      *state.error)) {
      return send_step::failed;
    }
    if (!poll_acks(state, false)) {
      return send_step::failed;
    }
    spin_pause();
    return send_step::retry;
  }
  if (state.measured) {
    state.result->fill_ns.add(state.fill_context.fill_ns);
    state.result->hash_ns.add(state.fill_context.hash_ns);
    const std::uint64_t overhead =
        state.fill_context.fill_ns + state.fill_context.hash_ns;
    state.result->send_ns.add(send_elapsed > overhead ? send_elapsed - overhead
                                                      : 0);
  }
  ++state.sent;
  if (state.measured) {
    state.result->sent = state.sent;
  }
  if (!poll_acks(state, false)) {
    return send_step::failed;
  }
  return send_step::sent;
}

inline auto wait_for_window(producer_state &state) -> bool {
  while (state.sent - state.acked >= state.config->window) {
    if (!poll_acks(state, true)) {
      return false;
    }
  }
  return true;
}

inline auto drain_acks(producer_state &state) -> bool {
  while (state.acked < state.geo->chunk_count) {
    if (!poll_acks(state, true)) {
      return false;
    }
  }
  return true;
}

inline auto run_producer_stream(transport &channel, control_region &control,
                                const worker_config &config,
                                const geometry &geo, std::uint64_t stream_id,
                                bool measured, worker_result &result,
                                std::string &error) -> bool {
  producer_state state{channel,   control,  config, geo,
                       stream_id, measured, result, error};
  while (state.sent < geo.chunk_count) {
    if (!wait_for_window(state)) {
      return false;
    }

    /* Matched with the Rust adapter: sampled liveness outside the measured
     * send interval, once per chunk attempt. */
    if (!worker_alive(control, state.deadline, state.checks, error)) {
      return false;
    }

    const send_step step = send_chunk(state);
    if (step == send_step::failed) {
      return false;
    }
  }

  /* Keep the endpoint alive and drain every credit return. */
  if (!drain_acks(state)) {
    return false;
  }
  if (measured) {
    result.acked = state.acked;
  }
  return true;
}

struct consumer_state {
  transport *channel;
  control_region *control;
  const worker_config *config;
  const geometry *geo;
  std::uint64_t stream_id;
  bool measured;
  worker_result *result;
  std::string *error;
  std::uint64_t received = 0;
  std::uint64_t hash = kHashOffset;
  std::uint64_t touch = 0;
  std::uint64_t checks = 0;
  std::uint64_t deadline = 0;

  consumer_state(transport &channel_arg, control_region &control_arg,
                 const worker_config &config_arg, const geometry &geo_arg,
                 std::uint64_t stream_id_arg, bool measured_arg,
                 worker_result &result_arg, std::string &error_arg)
      : channel(&channel_arg), control(&control_arg), config(&config_arg),
        geo(&geo_arg), stream_id(stream_id_arg), measured(measured_arg),
        result(&result_arg), error(&error_arg),
        deadline(now_ns() + config_arg.deadline_ms * UINT64_C(1000000)) {}
};

struct received_chunk {
  chunk_view view;
  std::uint64_t index = 0;
  std::uint64_t received_at = 0;
  std::uint64_t elapsed = 0;
};

enum class receive_step : std::uint8_t { retry, received, failed };

inline auto receive_chunk(consumer_state &state,
                          received_chunk &chunk) -> receive_step {
  chunk.index = state.received;
  const std::uint64_t receive_started = now_ns();
  const int status =
      state.channel->receive(chunk.view, state.deadline, *state.error);
  chunk.elapsed = now_ns() - receive_started;
  if (status < 0) {
    return receive_step::failed;
  }
  if (status == 0) {
    if (!worker_alive(*state.control, state.deadline, state.checks,
                      *state.error)) {
      return receive_step::failed;
    }
    spin_pause();
    return receive_step::retry;
  }
  chunk.received_at = now_ns();
  return receive_step::received;
}

inline auto validate_chunk(consumer_state &state, const chunk_view &view,
                           std::uint64_t received,
                           frame_header &header) -> bool {
  if (view.size < kHeaderBytes) {
    *state.error = "short framed chunk";
    return false;
  }
  const std::span<const std::uint8_t> bytes(view.data, view.size);
  if (!decode_header(bytes, header) ||
      view.size != kHeaderBytes + header.payload_bytes ||
      !validate_header(header, *state.geo, state.stream_id) ||
      header.chunk_index != received) {
    *state.error = "invalid chunk header or frame size";
    return false;
  }
  if (state.config->track == "transport" && header.checksum != 0) {
    *state.error = "transport chunk carries a nonzero checksum";
    return false;
  }
  return true;
}

struct payload_measurement {
  bool valid = true;
  std::uint64_t hash_elapsed = 0;
  std::uint64_t payload_check_elapsed = 0;
};

inline auto measure_payload(consumer_state &state, const chunk_view &view,
                            const frame_header &header) -> payload_measurement {
  payload_measurement measurement;
  const std::span<const std::uint8_t> bytes(view.data, view.size);
  const std::span<const std::uint8_t> payload =
      bytes.subspan(kHeaderBytes, header.payload_bytes);
  if (state.config->track == "object") {
    const std::uint64_t hash_started = now_ns();
    state.hash = hash_update(state.hash, payload);
    measurement.hash_elapsed = now_ns() - hash_started;
    if (state.hash != header.checksum) {
      *state.error = "cumulative checksum mismatch";
      measurement.valid = false;
      return measurement;
    }
    const std::uint64_t check_started = now_ns();
    measurement.valid = check_payload(
        state.geo->kind, {state.stream_id, header.offset}, payload);
    measurement.payload_check_elapsed = now_ns() - check_started;
    return measurement;
  }
  const std::uint64_t check_started = now_ns();
  state.touch ^= touch_payload(payload);
  measurement.payload_check_elapsed = now_ns() - check_started;
  return measurement;
}

inline void record_latency(consumer_state &state, const received_chunk &chunk,
                           std::uint64_t validate_finished) {
  const std::uint64_t published = control_load(
      state.control->published_slot(chunk.index), __ATOMIC_ACQUIRE);
  if (published != 0 && chunk.received_at >= published) {
    if (state.measured) {
      state.result->latency_ns.add(chunk.received_at - published);
      if (validate_finished >= published) {
        state.result->validated_latency_ns.add(validate_finished - published);
      }
    }
    return;
  }
  if (state.measured) {
    ++state.result->missing_timestamps;
  }
}

inline auto release_chunk(consumer_state &state,
                          received_chunk &chunk) -> bool {
  if (state.channel->release(chunk.view, *state.error) < 0) {
    return false;
  }
  if (state.measured && chunk.index + 1 == state.geo->chunk_count) {
    /* Object completion is the final validation and release, before the
     * credit return. Ack drain is measured separately. */
    state.result->done_ns = now_ns();
  }
  return true;
}

inline auto acknowledge_chunk(consumer_state &state,
                              const received_chunk &chunk) -> bool {
  for (;;) {
    const int ack_rc = state.channel->send_ack(
        {chunk.index + 1, state.deadline}, *state.error);
    if (ack_rc < 0) {
      return false;
    }
    if (ack_rc == 1) {
      return true;
    }
    if (!worker_alive(*state.control, state.deadline, state.checks,
                      *state.error)) {
      return false;
    }
    spin_pause();
  }
}

inline void account_chunk(consumer_state &state, const received_chunk &chunk,
                          const payload_measurement &measurement,
                          std::uint64_t validate_elapsed) {
  if (!state.measured) {
    return;
  }
  state.result->receive_ns.add(chunk.elapsed);
  state.result->hash_ns.add(measurement.hash_elapsed);
  state.result->validate_ns.add(validate_elapsed);
  state.result->payload_check_ns.add(measurement.payload_check_elapsed);
}

inline auto finish_chunk(consumer_state &state, received_chunk &chunk) -> bool {
  frame_header header{};
  if (!validate_chunk(state, chunk.view, chunk.index, header)) {
    return false;
  }

  const std::uint64_t validate_started = now_ns();
  const payload_measurement measurement =
      measure_payload(state, chunk.view, header);
  const std::uint64_t validate_finished = now_ns();
  const std::uint64_t validate_elapsed = validate_finished - validate_started;
  if (!measurement.valid) {
    return false;
  }

  record_latency(state, chunk, validate_finished);
  if (!release_chunk(state, chunk)) {
    return false;
  }
  if (!acknowledge_chunk(state, chunk)) {
    return false;
  }
  account_chunk(state, chunk, measurement, validate_elapsed);
  ++state.received;
  if (state.measured) {
    state.result->received = state.received;
    state.result->payload_bytes += header.payload_bytes;
    state.result->touch ^= state.touch;
  }
  state.deadline = now_ns() + state.config->deadline_ms * UINT64_C(1000000);
  return true;
}

inline auto run_consumer_stream(transport &channel, control_region &control,
                                const worker_config &config,
                                const geometry &geo, std::uint64_t stream_id,
                                bool measured, worker_result &result,
                                std::string &error) -> bool {
  consumer_state state{channel,   control,  config, geo,
                       stream_id, measured, result, error};
  while (state.received < geo.chunk_count) {
    received_chunk chunk;
    const receive_step step = receive_chunk(state, chunk);
    if (step == receive_step::failed) {
      return false;
    }
    if (step == receive_step::retry) {
      continue;
    }
    if (!finish_chunk(state, chunk)) {
      return false;
    }
  }
  control_store(control.word(kCtlTouchSink), state.touch, __ATOMIC_RELAXED);
  return true;
}

inline auto write_histogram(std::ofstream &out, const char *name,
                            const histogram &values) -> bool {
  out << '[' << name << "]\n";
  for (const std::uint64_t value : values.samples) {
    out << value << '\n';
  }
  return static_cast<bool>(out);
}

inline auto write_worker_stats(const std::string &path,
                               const worker_result &result,
                               std::string &error) -> bool {
  std::ofstream out(path);
  if (!out) {
    error = "could not open worker stats";
    return false;
  }
  out << "role=" << result.role << '\n'
      << "measured=" << (result.measured ? 1 : 0) << '\n'
      << "start_ns=" << result.start_ns << '\n'
      << "done_ns=" << result.done_ns << '\n'
      << "sent=" << result.sent << '\n'
      << "received=" << result.received << '\n'
      << "acked=" << result.acked << '\n'
      << "payload_bytes=" << result.payload_bytes << '\n'
      << "touch=" << result.touch << '\n'
      << "missing_timestamps=" << result.missing_timestamps << '\n'
      << "cpu_ns=" << result.cpu_ns << '\n'
      << "rss_bytes=" << result.rss_bytes << '\n'
      << "transport_config=" << result.transport_config << '\n'
      << "error=" << json_escape(result.error) << '\n';
  const auto write_summary = [&](const char *name, const histogram &values) {
    out << name << "_p50_ns=" << values.percentile(kP50Quantile) << '\n'
        << name << "_p99_ns=" << values.reported_p99() << '\n'
        << name << "_max_ns=" << values.max() << '\n'
        << name << "_samples=" << values.count() << '\n'
        << name << "_retained=" << values.retained() << '\n';
  };
  write_summary("fill", result.fill_ns);
  write_summary("hash", result.hash_ns);
  write_summary("send", result.send_ns);
  write_summary("receive", result.receive_ns);
  write_summary("validate", result.validate_ns);
  write_summary("payload_check", result.payload_check_ns);
  write_summary("latency", result.latency_ns);
  write_summary("validated_latency", result.validated_latency_ns);
  out.flush();
  if (!out) {
    error = "could not write worker stats";
    return false;
  }
  out.close();
  if (!out) {
    error = "could not close worker stats";
    return false;
  }

  std::ofstream samples(path + ".samples");
  if (!samples) {
    error = "could not open worker samples";
    return false;
  }
  if (!write_histogram(samples, "fill_ns", result.fill_ns) ||
      !write_histogram(samples, "hash_ns", result.hash_ns) ||
      !write_histogram(samples, "send_ns", result.send_ns) ||
      !write_histogram(samples, "receive_ns", result.receive_ns) ||
      !write_histogram(samples, "validate_ns", result.validate_ns) ||
      !write_histogram(samples, "payload_check_ns", result.payload_check_ns) ||
      !write_histogram(samples, "latency_ns", result.latency_ns) ||
      !write_histogram(samples, "validated_latency_ns",
                       result.validated_latency_ns)) {
    error = "could not write worker samples";
    return false;
  }
  samples.flush();
  if (!samples) {
    error = "could not flush worker samples";
    return false;
  }
  samples.close();
  if (!samples) {
    error = "could not close worker samples";
    return false;
  }
  return true;
}

inline auto run_worker(const worker_config &config, std::string &error) -> int {
  geometry geo;
  if (!make_geometry(config.bytes, config.chunk, config.kind, geo, error)) {
    return 1;
  }
  if (config.window == 0 || config.window > kMaxCreditWindow) {
    error = "invalid credit window";
    return 1;
  }

  control_region control;
  if (!control.open(config.control_name, geo.chunk_count, config.window,
                    error)) {
    return 1;
  }

  std::unique_ptr<transport> channel = make_transport(config, error);
  if (!channel) {
    control.set_error(config.producer, error);
    return 1;
  }
  const bool opened = config.producer ? channel->producer_open(error)
                                      : channel->consumer_open(error);
  if (!opened) {
    control.set_error(config.producer, error);
    (void)write_worker_stats(config.stats_path, worker_result{}, error);
    return 1;
  }

  worker_result result;
  result.role = config.producer ? "producer" : "consumer";
  result.transport_config = channel->config_json();

  const std::uint64_t deadline =
      now_ns() + config.deadline_ms * UINT64_C(1000000);

  /* The peer's transport endpoint must exist before either side warms up.
   * Redis clears its lists and NATS confirms its subscription here. */
  control.mark_endpoint_ready(config.producer);
  if (!control.wait_endpoint_ready(!config.producer, deadline, error)) {
    control.set_error(config.producer, error);
    channel->close();
    return 1;
  }

  /* Warmup uses the same endpoint and a separate stream. */
  if (config.warmup_bytes != 0) {
    geometry warmup;
    if (!make_geometry(config.warmup_bytes, config.chunk, config.kind, warmup,
                       error)) {
      control.set_error(config.producer, error);
      return 1;
    }
    const bool warmed =
        config.producer
            ? run_producer_stream(*channel, control, config, warmup,
                                  config.warmup_stream_id, false, result, error)
            : run_consumer_stream(*channel, control, config, warmup,
                                  config.warmup_stream_id, false, result,
                                  error);
    if (!warmed) {
      control.set_error(config.producer, error);
      channel->close();
      return 1;
    }
  }

  control.mark_ready(config.producer);
  if (!wait_for_start(control, deadline, error)) {
    control.set_error(config.producer, error);
    channel->close();
    return 1;
  }

  const std::uint64_t worker_start = now_ns();
  control.mark_worker_start(config.producer, worker_start);
  const usage usage_start = self_usage();
  result.measured = true;
  result.start_ns = worker_start;

  const bool ran =
      config.producer
          ? run_producer_stream(*channel, control, config, geo,
                                config.stream_id, true, result, error)
          : run_consumer_stream(*channel, control, config, geo,
                                config.stream_id, true, result, error);
  if (result.done_ns == 0) {
    result.done_ns = now_ns();
  }
  const usage usage_end = self_usage();
  result.cpu_ns = usage_end.cpu_ns > usage_start.cpu_ns
                      ? usage_end.cpu_ns - usage_start.cpu_ns
                      : 0;
  result.rss_bytes = usage_end.rss_bytes;

  if (!ran) {
    result.error = error;
    control.set_error(config.producer, error);
    (void)write_worker_stats(config.stats_path, result, error);
    channel->close();
    return 1;
  }

  if (config.producer) {
    control.store(kCtlProducerAcks, result.acked, __ATOMIC_RELEASE);
  } else {
    control.store(kCtlConsumerAcks, result.received, __ATOMIC_RELEASE);
    control.store(kCtlCompletedChunks, result.received, __ATOMIC_RELEASE);
    control.store(kCtlValidatedBytes, result.payload_bytes, __ATOMIC_RELEASE);
  }
  control.mark_done(config.producer, result.done_ns);

  if (!write_worker_stats(config.stats_path, result, error)) {
    control.set_error(config.producer, error);
    channel->close();
    return 1;
  }
  channel->close();
  return 0;
}

} // namespace large_compare

#endif // LARGE_COMPARE_COMMON_WORKER_H
