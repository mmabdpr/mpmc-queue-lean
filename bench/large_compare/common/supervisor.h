/*
 * Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
 * SPDX-License-Identifier: CPAL-1.0
 *
 * Supervisor: creates the control region, forks one producer and one consumer,
 * releases the start barrier, enforces deadlines, collects metrics, and emits
 * one JSONL row per attempt.
 */

#ifndef LARGE_COMPARE_COMMON_SUPERVISOR_H // NOLINT(llvm-header-guard): the preferred guard embeds the checkout path
#define LARGE_COMPARE_COMMON_SUPERVISOR_H

#include "adapters/factory.h"
#include "common/barrier.h"
#include "common/control.h"
#include "common/frame.h"
#include "common/stats.h"
#include "common/worker_config.h"

#include <array>
#include <cerrno>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <map>
#include <sstream>
#include <string>
#include <sys/wait.h>
#include <unistd.h>

#if defined(__linux__)
#include <sys/statvfs.h>
#endif

namespace large_compare {

inline volatile std::sig_atomic_t g_supervisor_interrupted = 0;

struct run_config {
  std::string self_path;
  std::string adapter = "mpmc";
  std::uint64_t bytes = UINT64_C(64) << 20U;
  std::uint64_t chunk = UINT64_C(4) << 20U;
  std::uint16_t kind = kKindDocument;
  std::string track = "object";
  bool prezero = false;
  std::uint32_t rep_index = 0;
  std::uint32_t reps = 5;
  std::uint32_t warmup_reps = 1;
  std::uint64_t window_override = 0;
  std::uint64_t slots_override = 0;
  std::uint64_t deadline_ms = 120000;
  std::uint64_t stream_id = 0;
  std::string jsonl_path;
  std::string artifact_dir;
  std::string label;
  std::string barrier_file;
  std::uint32_t stream_index = 0;
  std::uint32_t stream_count = 1;

  std::string redis_socket;
  std::string redis_data_key;
  std::string redis_ack_key;
  std::string nats_host = "127.0.0.1";
  int nats_port = 4222;
  std::string nats_subject;
  std::string nats_ack_subject;
  std::string iceoryx_service;
  std::string iceoryx_ack_service;
  std::string iceoryx_binary;

  pid_t server_pid = 0;
};

struct stat_summary {
  bool present = false;
  std::map<std::string, std::string> fields;

  auto number(const char *key) const -> std::uint64_t {
    const auto found = fields.find(key);
    if (found == fields.end()) {
      return 0;
    }
    bool succeeded = false;
    const std::uint64_t value = parse_u64_arg(found->second.c_str(), succeeded);
    return succeeded ? value : 0;
  }

  auto text(const char *key) const -> std::string {
    const auto found = fields.find(key);
    return found == fields.end() ? std::string() : found->second;
  }
};

inline auto read_stat_summary(const std::string &path) -> stat_summary {
  stat_summary summary;
  std::ifstream input(path);
  if (!input) {
    return summary;
  }
  summary.present = true;
  std::string line;
  while (std::getline(input, line)) {
    const std::size_t equals = line.find('=');
    if (equals == std::string::npos) {
      continue;
    }
    summary.fields[line.substr(0, equals)] = line.substr(equals + 1);
  }
  return summary;
}

/*
 * Minimal reader for the flat adapter configuration objects this harness
 * writes itself (adapter config_json output). It never parses arbitrary JSON;
 * it only extracts a top-level numeric or string member.
 */
inline auto json_value_position(const std::string &json, const char *key,
                                std::size_t &position) -> bool {
  const std::string needle = std::string("\"") + key + "\"";
  std::size_t cursor = json.find(needle);
  while (cursor != std::string::npos) {
    std::size_t before = cursor;
    while (before > 0 &&
           (json[before - 1] == ' ' || json[before - 1] == '\t' ||
            json[before - 1] == '\n' || json[before - 1] == '\r')) {
      --before;
    }
    const bool field_start =
        before == 0 || json[before - 1] == '{' || json[before - 1] == ',';
    std::size_t after = cursor + needle.size();
    while (after < json.size() &&
           (json[after] == ' ' || json[after] == '\t' || json[after] == '\n' ||
            json[after] == '\r')) {
      ++after;
    }
    if (field_start && after < json.size() && json[after] == ':') {
      position = after + 1;
      return true;
    }
    cursor = json.find(needle, cursor + 1);
  }
  return false;
}

inline auto json_number_field(const std::string &json,
                              const char *key) -> std::uint64_t {
  std::size_t position = 0;
  if (!json_value_position(json, key, position)) {
    return 0;
  }
  while (position < json.size() &&
         (json[position] == ' ' || json[position] == '\t')) {
    ++position;
  }
  std::uint64_t value = 0;
  bool any = false;
  while (position < json.size() && json[position] >= '0' &&
         json[position] <= '9') {
    const auto digit = static_cast<std::uint64_t>(json[position] - '0');
    if (value > (UINT64_MAX - digit) / 10) {
      return 0;
    }
    value = value * 10 + digit;
    any = true;
    ++position;
  }
  return any ? value : 0;
}

inline auto json_string_field(const std::string &json,
                              const char *key) -> std::string {
  std::size_t position = 0;
  if (!json_value_position(json, key, position)) {
    return {};
  }
  while (position < json.size() &&
         (json[position] == ' ' || json[position] == '\t')) {
    ++position;
  }
  if (position >= json.size() || json[position] != '"') {
    return {};
  }
  const std::size_t begin = ++position;
  const std::size_t end = json.find('"', begin);
  if (end == std::string::npos) {
    return {};
  }
  return json.substr(begin, end - begin);
}

/*
 * The pre-touch transfer is 2 * ring-slots chunks for every adapter. That is
 * not a claim that the same number of pages is faulted: the mpmc fill writes
 * each mapped slot, while iceoryx2 allocates its own pool. Record the policy
 * and leave page coverage explicitly unasserted.
 */
inline auto first_touch_policy(const std::string &adapter) -> const char * {
  if (adapter == "mpmc") {
    return "warmup-fill-2x-ring-slots";
  }
  if (adapter == "iceoryx2") {
    return "loan-warmup-2x-ring-slots";
  }
  return "adapter-defined";
}

struct row {
  std::string run_id;
  std::string label;
  std::string adapter;
  std::string family;
  std::string track;
  std::string kind;
  std::uint64_t bytes = 0;
  std::uint64_t chunk = 0;
  std::uint64_t chunks = 0;
  std::uint64_t window = 0;
  std::uint64_t slots = 0;
  std::uint64_t stream_id = 0;
  std::uint32_t stream_index = 0;
  std::uint32_t stream_count = 1;
  std::uint32_t rep = 0;
  bool warmup = false;
  bool prezero = false;
  std::string status = "fail";
  std::string error;
  std::uint64_t started_ns = 0;
  std::uint64_t finished_ns = 0;
  std::uint64_t barrier_wait_ns = 0;
  std::uint64_t completion_ns = 0;
  std::uint64_t producer_ns = 0;
  std::uint64_t ack_drain_ns = 0;
  std::uint64_t consumer_ns = 0;
  double gib_s = 0.0;
  std::uint64_t producer_cpu_ns = 0;
  std::uint64_t consumer_cpu_ns = 0;
  std::uint64_t producer_rss_bytes = 0;
  std::uint64_t consumer_rss_bytes = 0;
  std::uint64_t subscriber_slots = 0;
  std::uint64_t pool_slots = 0;
  std::uint64_t initial_slice_bytes = 0;
  std::string first_touch;
  std::uint64_t fill_p50_ns = 0;
  std::uint64_t fill_p99_ns = 0;
  std::uint64_t fill_max_ns = 0;
  std::uint64_t hash_p50_ns = 0;
  std::uint64_t hash_p99_ns = 0;
  std::uint64_t hash_max_ns = 0;
  std::uint64_t consumer_hash_p50_ns = 0;
  std::uint64_t consumer_hash_p99_ns = 0;
  std::uint64_t consumer_hash_max_ns = 0;
  std::uint64_t send_p50_ns = 0;
  std::uint64_t send_p99_ns = 0;
  std::uint64_t send_max_ns = 0;
  std::uint64_t validate_p50_ns = 0;
  std::uint64_t validate_p99_ns = 0;
  std::uint64_t validate_max_ns = 0;
  std::uint64_t payload_check_p50_ns = 0;
  std::uint64_t payload_check_p99_ns = 0;
  std::uint64_t payload_check_max_ns = 0;
  std::uint64_t payload_check_samples = 0;
  std::uint64_t payload_check_retained = 0;
  std::uint64_t latency_p50_ns = 0;
  std::uint64_t latency_p99_ns = 0;
  std::uint64_t latency_max_ns = 0;
  std::uint64_t latency_retained = 0;
  std::uint64_t validated_latency_p50_ns = 0;
  std::uint64_t validated_latency_p99_ns = 0;
  std::uint64_t latency_samples = 0;
  std::uint64_t missing_timestamps = 0;
  std::uint64_t server_cpu_ns = 0;
  std::uint64_t server_rss_bytes = 0;
  std::string config = "{}";
  std::string cleanup_error;
};

inline auto row_json(const row &value) -> std::string {
  std::ostringstream out;
  out << R"({"schema":"large_compare/1")"
      << R"(,"run_id":")" << json_escape(value.run_id) << '"' << R"(,"label":")"
      << json_escape(value.label) << '"' << R"(,"adapter":")"
      << json_escape(value.adapter) << '"' << R"(,"family":")"
      << json_escape(value.family) << '"' << R"(,"track":")"
      << json_escape(value.track) << '"' << R"(,"kind":")"
      << json_escape(value.kind) << '"'
      << ",\"prezero\":" << (value.prezero ? "true" : "false")
      << ",\"bytes\":" << value.bytes << ",\"chunk\":" << value.chunk
      << ",\"chunks\":" << value.chunks << ",\"window\":" << value.window
      << ",\"slots\":" << value.slots << R"(,"stream_id":"0x)" << std::hex
      << value.stream_id << std::dec << '"'
      << ",\"stream_index\":" << value.stream_index
      << ",\"stream_count\":" << value.stream_count
      << ",\"subscriber_slots\":" << value.subscriber_slots
      << ",\"pool_slots\":" << value.pool_slots
      << ",\"initial_slice_bytes\":" << value.initial_slice_bytes
      << R"(,"first_touch":")" << json_escape(value.first_touch) << '"'
      << ",\"rep\":" << value.rep
      << ",\"warmup\":" << (value.warmup ? "true" : "false") << R"(,"status":")"
      << value.status << '"' << R"(,"error":")" << json_escape(value.error)
      << '"' << ",\"started_ns\":" << value.started_ns
      << ",\"finished_ns\":" << value.finished_ns
      << ",\"barrier_wait_ns\":" << value.barrier_wait_ns
      << ",\"completion_ns\":" << value.completion_ns
      << ",\"producer_ns\":" << value.producer_ns
      << ",\"consumer_ns\":" << value.consumer_ns
      << ",\"ack_drain_ns\":" << value.ack_drain_ns
      << ",\"gib_s\":" << format_double(value.gib_s, 6)
      << ",\"producer_cpu_ns\":" << value.producer_cpu_ns
      << ",\"consumer_cpu_ns\":" << value.consumer_cpu_ns
      << ",\"producer_rss_bytes\":" << value.producer_rss_bytes
      << ",\"consumer_rss_bytes\":" << value.consumer_rss_bytes
      << ",\"fill_p50_ns\":" << value.fill_p50_ns
      << ",\"fill_p99_ns\":" << value.fill_p99_ns
      << ",\"fill_max_ns\":" << value.fill_max_ns
      << ",\"hash_p50_ns\":" << value.hash_p50_ns
      << ",\"hash_p99_ns\":" << value.hash_p99_ns
      << ",\"hash_max_ns\":" << value.hash_max_ns
      << ",\"consumer_hash_p50_ns\":" << value.consumer_hash_p50_ns
      << ",\"consumer_hash_p99_ns\":" << value.consumer_hash_p99_ns
      << ",\"consumer_hash_max_ns\":" << value.consumer_hash_max_ns
      << ",\"send_p50_ns\":" << value.send_p50_ns
      << ",\"send_p99_ns\":" << value.send_p99_ns
      << ",\"send_max_ns\":" << value.send_max_ns
      << ",\"validate_p50_ns\":" << value.validate_p50_ns
      << ",\"validate_p99_ns\":" << value.validate_p99_ns
      << ",\"validate_max_ns\":" << value.validate_max_ns
      << ",\"payload_check_p50_ns\":" << value.payload_check_p50_ns
      << ",\"payload_check_p99_ns\":" << value.payload_check_p99_ns
      << ",\"payload_check_max_ns\":" << value.payload_check_max_ns
      << ",\"payload_check_samples\":" << value.payload_check_samples
      << ",\"payload_check_retained\":" << value.payload_check_retained
      << ",\"latency_p50_ns\":" << value.latency_p50_ns
      << ",\"latency_p99_ns\":" << value.latency_p99_ns
      << ",\"latency_max_ns\":" << value.latency_max_ns
      << ",\"latency_retained\":" << value.latency_retained
      << ",\"validated_latency_p50_ns\":" << value.validated_latency_p50_ns
      << ",\"validated_latency_p99_ns\":" << value.validated_latency_p99_ns
      << ",\"latency_samples\":" << value.latency_samples
      << ",\"missing_timestamps\":" << value.missing_timestamps
      << ",\"server_cpu_ns\":" << value.server_cpu_ns
      << ",\"server_rss_bytes\":" << value.server_rss_bytes
      << ",\"config\":" << value.config << R"(,"cleanup_error":")"
      << json_escape(value.cleanup_error) << '"' << "}\n";
  return out.str();
}

struct mpmc_sizing {
  std::uint64_t slots;
  std::uint64_t window;
};

inline auto preflight_mpmc(const geometry &geo, const mpmc_sizing &sizing,
                           std::string &error) -> bool {
  (void)sizing.window;
  /* The library adds alignment, queue metadata, and guards. Page-align each
   * slot and reserve one metadata page per slot plus a fixed headroom. */
  const std::uint64_t slot =
      (geo.chunk_bytes + kHeaderBytes + 4095) & ~UINT64_C(4095);
  if (sizing.slots == 0 || slot > UINT64_MAX / sizing.slots) {
    error = "invalid mpmc slot geometry";
    return false;
  }
  const std::uint64_t data_bytes = sizing.slots * slot;
  const std::uint64_t metadata = sizing.slots * 4096;
  const std::uint64_t ack_bytes = UINT64_C(64) * 8;
  if (data_bytes > UINT64_MAX - metadata - ack_bytes - (UINT64_C(16) << 20U)) {
    error = "mpmc mapping size overflow";
    return false;
  }
  const std::uint64_t required =
      data_bytes + metadata + ack_bytes + (UINT64_C(16) << 20U);
  if (required > (UINT64_C(60) << 30U)) {
    error = "mpmc mapping exceeds the default 64 GiB cap";
    return false;
  }
#if defined(__linux__)
  struct statvfs info;
  if (::statvfs("/dev/shm", &info) == 0) {
    const std::uint64_t available = static_cast<std::uint64_t>(info.f_bavail) *
                                    static_cast<std::uint64_t>(info.f_frsize);
    if (available < required) {
      std::array<char, 192> buffer{};
      std::snprintf(buffer.data(), buffer.size(),
                    "insufficient /dev/shm: need %llu bytes, have %llu",
                    static_cast<unsigned long long>(required),
                    static_cast<unsigned long long>(available));
      error = buffer.data();
      return false;
    }
  }
#endif
  return true;
}

inline auto make_stream_id(std::uint64_t sequence, std::uint32_t rep,
                           bool warmup) -> std::uint64_t {
  const std::uint64_t value = (static_cast<std::uint64_t>(::getpid()) << 32U) ^
                              (sequence * kValuePrime) ^
                              (static_cast<std::uint64_t>(rep) + 1) ^
                              (warmup ? UINT64_C(0xa5a5a5a5a5a5a5a5) : 0);
  return value == 0 ? 1 : value;
}

/* The paired-start seed uses this constant to derive the endpoint pre-touch
 * stream. An explicit --stream-id is never mixed with the PID. */
inline constexpr std::uint64_t kStreamWarmupXor = UINT64_C(0x5bd1e9955bd1e995);

class attempt {
public:
  attempt() = default;
  ~attempt() {
    if (!cleaned_) {
      try {
        std::string ignored;
        (void)finish(ignored);
      } catch (...) {
        return; /* destructors must not throw; cleanup is best-effort */
      }
    }
  }

  attempt(const attempt &) = delete;
  auto operator=(const attempt &) -> attempt & = delete;

  control_region control;
  worker_config base;
  std::array<pid_t, 2> pids = {-1, -1}; /* 0 = consumer, 1 = producer */
  std::array<bool, 2> reaped = {false, false};
  std::array<int, 2> status = {0, 0};
  std::array<struct rusage, 2> usage{};
  bool cleaned_ = false;

  std::array<std::string, 2> stats_paths{};
  std::array<std::string, 2> config_paths{};
  std::string wait_error_;
  std::string spawn_path;
  bool spawn_worker_subcommand = true;
  bool mpmc_created_ = false;
  std::unique_ptr<transport> keepalive;

  auto hold_mpmc(const worker_config &config, std::string &error) -> bool {
    if (config.adapter != "mpmc") {
      return true;
    }
    keepalive = make_transport(config, error);
    if (!keepalive) {
      return false;
    }
    if (!keepalive->producer_open(error)) {
      return false;
    }
    mpmc_created_ = true;
    return true;
  }

  auto spawn(const std::string &self_path, int index,
             std::string &error) -> bool {
    const pid_t pid = ::fork();
    if (pid < 0) {
      error = std::string("fork failed: ") + error_text(errno);
      return false;
    }
    if (pid == 0) {
      /* Stay in the supervisor's process group so a runner or terminal
       * termination reaches the workers too. The supervisor still kills each
       * child explicitly during normal cleanup. */
      if (spawn_worker_subcommand) {
        ::execl(self_path.c_str(), self_path.c_str(), "worker", "--config",
                config_paths[index].c_str(), static_cast<char *>(nullptr));
      } else {
        ::execl(self_path.c_str(), self_path.c_str(), "--config",
                config_paths[index].c_str(), static_cast<char *>(nullptr));
      }
      ::_exit(127);
    }
    pids[index] = pid;
    return true;
  }

  auto reap_nonblocking(int index) -> bool {
    if (reaped[index] || pids[index] <= 0) {
      return true;
    }
    struct rusage info;
    pid_t result;
    do {
      result = ::wait4(pids[index], &status[index], WNOHANG, &info);
    } while (result < 0 && errno == EINTR);
    if (result == pids[index]) {
      usage[index] = info;
      reaped[index] = true;
      return true;
    }
    if (result < 0 && errno == ECHILD) {
      /* Already reaped elsewhere: do not treat a missing status as success. */
      status[index] = -1;
      reaped[index] = true;
      return true;
    }
    return result == 0;
  }

  [[nodiscard]] auto exited(int index) const -> bool { return reaped[index]; }

  [[nodiscard]] auto exit_ok(int index) const -> bool {
    /* The Darwin WIFEXITED/WEXITSTATUS macros cast their argument to int*
     * (for historical union-wait compatibility), which would otherwise drop
     * this member function's const qualification.  Test a mutable copy. */
    int raw = status[index];
    return reaped[index] && WIFEXITED(raw) && WEXITSTATUS(raw) == 0;
  }

  [[nodiscard]] auto all_reaped() const -> bool {
    for (int i = 0; i < 2; ++i) {
      if (pids[i] > 0 && !reaped[i]) {
        return false;
      }
    }
    return true;
  }

  auto wait_for_workers(std::uint64_t grace_ns) -> bool {
    const std::uint64_t deadline = now_ns() + grace_ns;
    while (!all_reaped() && now_ns() < deadline) {
      for (int i = 0; i < 2; ++i) {
        (void)reap_nonblocking(i);
      }
      if (!all_reaped()) {
        ::usleep(1000);
      }
    }
    return all_reaped();
  }

  void signal_workers(int signal_number) {
    for (int i = 0; i < 2; ++i) {
      if (pids[i] > 0 && !reaped[i]) {
        if (::kill(-pids[i], signal_number) != 0) {
          (void)::kill(pids[i], signal_number);
        }
      }
    }
  }

  void terminate_and_reap() {
    /* Cooperative abort first: workers poll the control region at a bounded
     * cadence and can run adapter teardown. Only survivors are signalled. */
    if (control.valid()) {
      control.request_abort();
    }
    if (!wait_for_workers(UINT64_C(2000000000))) {
      signal_workers(SIGTERM);
      if (!wait_for_workers(UINT64_C(500000000))) {
        signal_workers(SIGKILL);
      }
    }
    for (int i = 0; i < 2; ++i) {
      if (pids[i] > 0 && !reaped[i]) {
        struct rusage info;
        pid_t result;
        do {
          result = ::wait4(pids[i], &status[i], 0, &info);
        } while (result < 0 && errno == EINTR);
        if (result < 0 && errno != ECHILD) {
          wait_error_ = std::string("wait4 failed: ") + error_text(errno);
        } else {
          usage[i] = info;
        }
        reaped[i] = true;
      }
    }
  }

  auto finish(std::string &cleanup_error) -> bool {
    if (cleaned_) {
      return cleanup_error.empty();
    }
    terminate_and_reap();
    keepalive.reset();
    bool succeeded = true;
    if (base.adapter == "mpmc") {
      /* Never remove an endpoint this attempt did not create: a preflight or
       * configuration failure must not touch the shared-memory namespace. */
      const bool worker_opened =
          control.valid() &&
          (control.endpoint_ready(true) || control.endpoint_ready(false));
      if (mpmc_created_ || worker_opened) {
        succeeded = cleanup_adapter(base, cleanup_error);
      } else {
        cleanup_error.clear();
      }
    } else {
      succeeded = cleanup_adapter(base, cleanup_error);
    }
    control.close(true);
    if (!wait_error_.empty()) {
      cleanup_error = wait_error_;
      cleaned_ = true;
      return false;
    }
    cleaned_ = true;
    return succeeded;
  }
};

inline auto run_once(const run_config &config, const geometry &geo,
                     std::uint64_t window, std::uint64_t slots, bool warmup,
                     std::uint32_t rep, std::uint64_t sequence, row &out,
                     std::string &error) -> bool {
  out.adapter = config.adapter;
  out.family = config.adapter == "mpmc" || config.adapter == "iceoryx2"
                   ? "shared-memory"
                   : "brokered-socket";
  out.track = config.track;
  out.prezero = config.prezero;
  out.kind = kind_name(geo.kind);
  out.bytes = geo.total_bytes;
  out.chunk = geo.chunk_bytes;
  out.chunks = geo.chunk_count;
  out.window = window;
  out.slots = slots;
  out.rep = config.rep_index + rep;
  out.warmup = warmup;
  out.label = config.label;
  out.stream_index = config.stream_index;
  out.stream_count = config.stream_count;
  out.first_touch = first_touch_policy(config.adapter);

  /* Physical geometry. mpmc reports its mapped ring slots. iceoryx2 reports
   * the publisher loan capacity as `slots` and the surrounding pool terms.
   * Worker-reported values replace these after the run when stats exist. */
  const bool iceoryx = config.adapter == "iceoryx2";
  out.slots = iceoryx ? window + 1 : slots;
  if (iceoryx) {
    out.subscriber_slots = std::max<std::uint64_t>(window, 2);
    /* iceoryx2 0.10 pool samples per data segment:
     * max_subscribers * (buffer slots + 2 borrowed) + history + publisher
     * loans, with one subscriber, no history, and window + 1 loans. */
    out.pool_slots = out.subscriber_slots + 2 + window + 1;
    out.initial_slice_bytes = geo.chunk_bytes + kHeaderBytes;
  } else if (config.adapter == "mpmc") {
    out.pool_slots = slots;
  }

  std::uint64_t measured_stream = 0;
  std::uint64_t warmup_stream = 0;
  if (config.stream_id != 0) {
    /* A runner-supplied seed pairs the measured streams and never mixes in
     * the PID. The endpoint pre-touch uses the same seed XOR the fixed
     * constant. */
    measured_stream = config.stream_id;
    warmup_stream = config.stream_id ^ kStreamWarmupXor;
    out.stream_id = warmup ? warmup_stream : measured_stream;
  } else {
    warmup_stream = make_stream_id(sequence, rep, true) ^ kStreamWarmupXor;
    /* Preserve the historical row value for --warmup repetitions. */
    out.stream_id = make_stream_id(sequence, rep, warmup);
  }
  std::array<char, 192> run_id{};
  (void)std::snprintf(run_id.data(), run_id.size(),
                      "%s-%s-%s-%llu-%llu-r%u-%s-%llx",
                      config.label.empty() ? "run" : config.label.c_str(),
                      config.adapter.c_str(), kind_name(geo.kind),
                      static_cast<unsigned long long>(geo.total_bytes),
                      static_cast<unsigned long long>(geo.chunk_bytes), rep,
                      warmup ? "warmup" : "measured",
                      static_cast<unsigned long long>(out.stream_id));
  out.run_id = run_id.data();

  const std::uint64_t nonce = now_ns() ^
                              (static_cast<std::uint64_t>(::getpid()) << 32U) ^
                              (sequence * kValuePrime);
  const std::string data_name =
      "lc-" + std::to_string(static_cast<std::int64_t>(::getpid())) + "-" +
      std::to_string(nonce);
  const std::string ack_name = data_name + "-ack";
  const std::string control_name = control_unique_name(nonce);

  attempt state;
  external_barrier barrier;
  if (!config.barrier_file.empty()) {
    if (!barrier.open(config.barrier_file, config.stream_count, error)) {
      out.error = "external barrier: " + error;
      return false;
    }
  }
  /* Until go is observed, any failure aborts sibling streams. */
  barrier_abort_guard barrier_guard(barrier);
  /* Explicit endpoint names are prefixes; the attempt nonce keeps concurrent
   * runs isolated. */
  const auto isolated = [&](const std::string &prefix,
                            const std::string &fallback) {
    return prefix.empty() ? fallback : prefix + "-" + std::to_string(nonce);
  };
  const std::string redis_data = isolated(config.redis_data_key, data_name);
  const std::string redis_ack = isolated(config.redis_ack_key, ack_name);
  const std::string nats_subject = isolated(config.nats_subject, data_name);
  const std::string nats_ack_subject =
      isolated(config.nats_ack_subject, ack_name);
  const std::string iceoryx_service =
      isolated(config.iceoryx_service, data_name);
  const std::string iceoryx_ack_service =
      isolated(config.iceoryx_ack_service, ack_name);

  state.base.adapter = config.adapter;
  state.base.producer = false;
  state.base.run_id = out.run_id;
  state.base.control_name = control_name;
  state.base.data_name =
      config.adapter == "iceoryx2" ? iceoryx_service : data_name;
  state.base.ack_name =
      config.adapter == "iceoryx2" ? iceoryx_ack_service : ack_name;
  state.base.redis_socket = config.redis_socket;
  state.base.redis_data_key = redis_data;
  state.base.redis_ack_key = redis_ack;
  state.base.nats_host = config.nats_host;
  state.base.nats_port = config.nats_port;
  state.base.nats_subject = nats_subject;
  state.base.nats_ack_subject = nats_ack_subject;
  state.base.iceoryx_service = iceoryx_service;
  state.base.iceoryx_ack_service = iceoryx_ack_service;
  state.base.bytes = geo.total_bytes;
  state.base.chunk = geo.chunk_bytes;
  state.base.stream_id = out.stream_id;
  state.base.window = window;
  state.base.slots = out.slots;
  state.base.kind = geo.kind;
  state.base.track = config.track;
  state.base.prezero = config.prezero;
  state.base.first_touch = out.first_touch;
  state.base.deadline_ms = config.deadline_ms;

  /* Pre-touch every physical slot and wrap the ring once. This is endpoint
   * setup, separate from any full warmup repetition row. The count stays
   * 2 * ring slots for every adapter; it is not a page-coverage claim. */
  const std::uint64_t warmup_chunks = std::max<std::uint64_t>(2, 2 * slots);
  state.base.warmup_bytes = warmup_chunks * geo.chunk_bytes;
  state.base.warmup_stream_id = warmup_stream;

  state.spawn_path =
      config.adapter == "iceoryx2" ? config.iceoryx_binary : config.self_path;
  state.spawn_worker_subcommand = config.adapter != "iceoryx2";
  if (state.spawn_path.empty() ||
      ::access(state.spawn_path.c_str(), X_OK) != 0) {
    out.error = "adapter worker binary is missing or not executable: " +
                state.spawn_path;
    return false;
  }

  /* Cheap capacity preflight before any artifact or benchmark endpoint exists:
   * a failed preflight must not leave sidecar files behind. */
  if (config.adapter == "mpmc" &&
      !preflight_mpmc(geo, {slots, window}, error)) {
    out.error = error;
    (void)state.finish(out.cleanup_error);
    return false;
  }

  if (!config.artifact_dir.empty()) {
    std::error_code ignored;
    std::filesystem::create_directories(config.artifact_dir, ignored);
  }
  const std::string prefix = config.artifact_dir.empty()
                                 ? out.run_id
                                 : config.artifact_dir + "/" + out.run_id;
  state.stats_paths[0] = prefix + "-consumer.stats";
  state.stats_paths[1] = prefix + "-producer.stats";
  state.config_paths[0] = prefix + "-consumer.conf";
  state.config_paths[1] = prefix + "-producer.conf";
  state.base.stats_path = state.stats_paths[1];

  worker_config consumer = state.base;
  consumer.producer = false;
  consumer.stats_path = state.stats_paths[0];
  worker_config producer = state.base;
  producer.producer = true;
  producer.stats_path = state.stats_paths[1];

  if (!write_worker_config(state.config_paths[0], consumer, error) ||
      !write_worker_config(state.config_paths[1], producer, error)) {
    out.error = error;
    return false;
  }

  if (!state.control.create(control_name, geo.chunk_count, window, error)) {
    out.error = error;
    return false;
  }

  /* Retain the mpmc generation before forking either worker. The children
   * exec immediately; the parent's handles keep the generation alive even if
   * one worker dies during setup. */
  if (!state.hold_mpmc(state.base, error)) {
    out.error = error;
    (void)state.finish(out.cleanup_error);
    return false;
  }
  if (!state.spawn(state.spawn_path, 0, error) ||
      !state.spawn(state.spawn_path, 1, error)) {
    out.error = error;
    (void)state.finish(out.cleanup_error);
    return false;
  }

  const std::uint64_t ready_deadline =
      now_ns() + config.deadline_ms * UINT64_C(1000000);
  bool ready = false;
  while (now_ns() < ready_deadline) {
    if (g_supervisor_interrupted != 0) {
      error = "interrupted";
      break;
    }
    if (barrier.valid() && !barrier.go() && barrier.aborted()) {
      error = "external barrier aborted by a peer stream";
      break;
    }
    if (!state.reap_nonblocking(0) || !state.reap_nonblocking(1)) {
      error = "waitpid failed";
      break;
    }
    if (state.control.has_error(true)) {
      error = state.control.error_text(true);
      break;
    }
    if (state.control.has_error(false)) {
      error = state.control.error_text(false);
      break;
    }
    if (state.exited(0) || state.exited(1)) {
      error = "worker exited before the start barrier";
      break;
    }
    if (state.control.both_ready()) {
      ready = true;
      break;
    }
    ::usleep(200);
  }
  if (!ready && error.empty()) {
    error = "workers did not become ready";
  }
  if (!ready) {
    out.error = error;
    state.control.request_abort();
    (void)state.finish(out.cleanup_error);
    return false;
  }

  usage server_before;

  if (barrier.valid()) {
    const std::uint64_t barrier_ready_ns = now_ns();
    if (!barrier.mark_ready(config.stream_index, error)) {
      out.error = "external barrier: " + error;
      state.control.request_abort();
      (void)state.finish(out.cleanup_error);
      return false;
    }
    const std::uint64_t barrier_deadline =
        now_ns() + config.deadline_ms * UINT64_C(1000000);
    std::uint64_t barrier_polls = 0;
    const bool started =
        barrier.wait_go(barrier_deadline, error, [&](std::string &poll_error) {
          /* Sample the forked workers without spinning on waitpid. */
          if ((barrier_polls++ & 0xffU) != 0) {
            return true;
          }
          if (g_supervisor_interrupted != 0) {
            poll_error = "interrupted";
            return false;
          }
          if (!state.reap_nonblocking(0) || !state.reap_nonblocking(1)) {
            poll_error = "waitpid failed";
            return false;
          }
          if (state.control.has_error(true)) {
            poll_error = state.control.error_text(true);
            return false;
          }
          if (state.control.has_error(false)) {
            poll_error = state.control.error_text(false);
            return false;
          }
          if (state.exited(0) || state.exited(1)) {
            poll_error = "worker exited before the external start barrier";
            return false;
          }
          return true;
        });
    if (!started) {
      const std::uint64_t failed_ns = now_ns();
      out.barrier_wait_ns =
          failed_ns >= barrier_ready_ns ? failed_ns - barrier_ready_ns : 0;
      out.error = "external barrier: " + error;
      state.control.request_abort();
      (void)state.finish(out.cleanup_error);
      return false;
    }
    const std::uint64_t started_ns = now_ns();
    out.started_ns = started_ns;
    out.barrier_wait_ns =
        started_ns >= barrier_ready_ns ? started_ns - barrier_ready_ns : 0;
    /* Sample the broker after go, so one stream's warmup or barrier wait is
     * not charged to another stream's measured interval. */
    server_before =
        config.server_pid > 0 ? pid_usage(config.server_pid) : usage{};
    state.control.release_start(started_ns);
    barrier_guard.release();
  } else {
    server_before =
        config.server_pid > 0 ? pid_usage(config.server_pid) : usage{};
    state.control.release_start(now_ns());
  }

  const std::uint64_t transfer_deadline =
      now_ns() + config.deadline_ms * UINT64_C(1000000);
  bool both_exited = false;
  while (now_ns() < transfer_deadline) {
    if (g_supervisor_interrupted != 0) {
      error = "interrupted";
      break;
    }
    if (!state.reap_nonblocking(0) || !state.reap_nonblocking(1)) {
      error = "waitpid failed";
      break;
    }
    if (state.control.has_error(true)) {
      error = state.control.error_text(true);
      break;
    }
    if (state.control.has_error(false)) {
      error = state.control.error_text(false);
      break;
    }
    if (state.exited(0) && !state.exit_ok(0)) {
      error = "consumer exited with a failure status";
      break;
    }
    if (state.exited(1) && !state.exit_ok(1)) {
      error = "producer exited with a failure status";
      break;
    }
    if (state.exited(0) && state.exited(1)) {
      both_exited = true;
      break;
    }
    ::usleep(500);
  }
  if (!both_exited && error.empty()) {
    error = "transfer deadline exceeded";
  }

  const usage server_after =
      config.server_pid > 0 ? pid_usage(config.server_pid) : usage{};
  if (server_after.valid && server_before.valid &&
      server_after.cpu_ns >= server_before.cpu_ns) {
    out.server_cpu_ns = server_after.cpu_ns - server_before.cpu_ns;
    out.server_rss_bytes = server_after.rss_bytes;
  }

  /* Absolute timestamps are recorded even on a failure path so a failed row
   * still describes the real geometry and the real start/finish interval. */
  const std::uint64_t barrier_start = state.control.start_ns();
  const std::uint64_t producer_start = state.control.worker_start_ns(true);
  const std::uint64_t consumer_start = state.control.worker_start_ns(false);
  const std::uint64_t producer_done = state.control.done_ns(true);
  const std::uint64_t consumer_done = state.control.done_ns(false);
  out.started_ns = barrier_start;
  out.finished_ns = consumer_done;
  if (barrier_start != 0 && consumer_done >= barrier_start) {
    out.completion_ns = consumer_done - barrier_start;
  }

  if (!both_exited) {
    out.error = error;
    state.control.request_abort();
    (void)state.finish(out.cleanup_error);
    return false;
  }

  const bool producer_error = state.control.has_error(true);
  const bool consumer_error = state.control.has_error(false);
  const std::string producer_text =
      producer_error ? state.control.error_text(true) : std::string();
  const std::string consumer_text =
      consumer_error ? state.control.error_text(false) : std::string();

  if (producer_error || consumer_error) {
    out.error = producer_error ? producer_text : consumer_text;
  } else if (!state.exit_ok(0) || !state.exit_ok(1)) {
    out.error = "worker exited with a failure status";
  } else if (state.control.load(kCtlCompletedChunks, __ATOMIC_ACQUIRE) !=
             geo.chunk_count) {
    out.error = "consumer did not complete every chunk";
  } else if (state.control.load(kCtlValidatedBytes, __ATOMIC_ACQUIRE) !=
             geo.total_bytes) {
    out.error = "validated byte count does not match the object";
  } else if (state.control.load(kCtlProducerAcks, __ATOMIC_ACQUIRE) !=
             geo.chunk_count) {
    out.error = "producer did not drain every ack";
  } else if (barrier_start == 0 || producer_start == 0 ||
             producer_done < producer_start || consumer_done < barrier_start) {
    out.error = "timestamps are missing or out of order";
  }

  if (!out.error.empty()) {
    (void)state.finish(out.cleanup_error);
    return false;
  }

  out.producer_ns = producer_done - producer_start;
  out.consumer_ns =
      consumer_done >= consumer_start ? consumer_done - consumer_start : 0;
  out.ack_drain_ns =
      producer_done > consumer_done ? producer_done - consumer_done : 0;
  out.gib_s = gib_per_second(geo.total_bytes, out.completion_ns);

  const stat_summary producer_stats = read_stat_summary(state.stats_paths[1]);
  const stat_summary consumer_stats = read_stat_summary(state.stats_paths[0]);
  if (!producer_stats.present || !consumer_stats.present) {
    out.error = "worker stats are missing";
  }
  if (producer_stats.present) {
    out.producer_cpu_ns = producer_stats.number("cpu_ns");
    out.producer_rss_bytes = producer_stats.number("rss_bytes");
    out.fill_p50_ns = producer_stats.number("fill_p50_ns");
    out.fill_p99_ns = producer_stats.number("fill_p99_ns");
    out.fill_max_ns = producer_stats.number("fill_max_ns");
    out.hash_p50_ns = producer_stats.number("hash_p50_ns");
    out.hash_p99_ns = producer_stats.number("hash_p99_ns");
    out.hash_max_ns = producer_stats.number("hash_max_ns");
    out.send_p50_ns = producer_stats.number("send_p50_ns");
    out.send_p99_ns = producer_stats.number("send_p99_ns");
    out.send_max_ns = producer_stats.number("send_max_ns");
    const std::string transport_config =
        producer_stats.text("transport_config");
    if (!transport_config.empty()) {
      out.config = transport_config;
      const std::uint64_t reported_slots =
          json_number_field(out.config, "slots");
      if (reported_slots != 0) {
        out.slots = reported_slots;
      }
      const std::uint64_t reported_subscriber_slots =
          json_number_field(out.config, "subscriber_slots");
      if (reported_subscriber_slots != 0) {
        out.subscriber_slots = reported_subscriber_slots;
      }
      const std::uint64_t reported_pool_slots =
          json_number_field(out.config, "pool_slots");
      if (reported_pool_slots != 0) {
        out.pool_slots = reported_pool_slots;
      }
      const std::uint64_t reported_initial_slice =
          json_number_field(out.config, "initial_slice_bytes");
      if (reported_initial_slice != 0) {
        out.initial_slice_bytes = reported_initial_slice;
      }
      const std::string reported_first_touch =
          json_string_field(out.config, "first_touch");
      if (!reported_first_touch.empty()) {
        out.first_touch = reported_first_touch;
      }
    }
  }
  if (consumer_stats.present) {
    out.consumer_cpu_ns = consumer_stats.number("cpu_ns");
    out.consumer_rss_bytes = consumer_stats.number("rss_bytes");
    out.consumer_hash_p50_ns = consumer_stats.number("hash_p50_ns");
    out.consumer_hash_p99_ns = consumer_stats.number("hash_p99_ns");
    out.consumer_hash_max_ns = consumer_stats.number("hash_max_ns");
    out.validate_p50_ns = consumer_stats.number("validate_p50_ns");
    out.validate_p99_ns = consumer_stats.number("validate_p99_ns");
    out.validate_max_ns = consumer_stats.number("validate_max_ns");
    out.payload_check_p50_ns = consumer_stats.number("payload_check_p50_ns");
    out.payload_check_p99_ns = consumer_stats.number("payload_check_p99_ns");
    out.payload_check_max_ns = consumer_stats.number("payload_check_max_ns");
    out.payload_check_samples = consumer_stats.number("payload_check_samples");
    out.payload_check_retained =
        consumer_stats.number("payload_check_retained");
    out.latency_p50_ns = consumer_stats.number("latency_p50_ns");
    out.latency_p99_ns = consumer_stats.number("latency_p99_ns");
    out.latency_max_ns = consumer_stats.number("latency_max_ns");
    out.validated_latency_p50_ns =
        consumer_stats.number("validated_latency_p50_ns");
    out.validated_latency_p99_ns =
        consumer_stats.number("validated_latency_p99_ns");
    out.latency_samples = consumer_stats.number("latency_samples");
    out.latency_retained = consumer_stats.number("latency_retained");
    out.missing_timestamps = consumer_stats.number("missing_timestamps");
  }
  if (!warmup &&
      (out.missing_timestamps != 0 || out.latency_samples != geo.chunk_count)) {
    out.error = "per-chunk timestamps are incomplete";
  }
  if (!out.error.empty()) {
    (void)state.finish(out.cleanup_error);
    return false;
  }

  const bool cleanup_ok = state.finish(out.cleanup_error);
  if (!cleanup_ok) {
    out.error =
        out.cleanup_error.empty() ? "cleanup failed" : out.cleanup_error;
    return false;
  }
  out.status = warmup ? "warmup" : "pass";
  return true;
}

struct jsonl_record {
  const std::string &path;
  const std::string &line;
};

inline auto write_jsonl(const jsonl_record &record,
                        std::string &error) -> bool {
  if (record.path.empty()) {
    if (std::fputs(record.line.c_str(), stdout) < 0 ||
        std::fflush(stdout) != 0) {
      error = "could not write result to stdout";
      return false;
    }
    return true;
  }
  std::ofstream out(record.path, std::ios::app);
  if (!out) {
    error = "could not open the JSONL result file";
    return false;
  }
  out << record.line;
  out.flush();
  if (!out) {
    error = "could not write the JSONL result";
    return false;
  }
  out.close();
  if (!out) {
    error = "could not close the JSONL result";
    return false;
  }
  return true;
}

inline auto run_supervisor(const run_config &input,
                           std::string &error) -> bool {
  (void)std::signal(SIGCHLD, SIG_DFL);
  run_config config = input;
  if (config.artifact_dir.empty()) {
    std::error_code ignored;
    const std::filesystem::path base =
        std::filesystem::temp_directory_path(ignored);
    if (!ignored) {
      std::array<char, 256> name{};
      (void)std::snprintf(name.data(), name.size(), "large_compare-%ld-%llu",
                          static_cast<long>(::getpid()),
                          static_cast<unsigned long long>(now_ns()));
      config.artifact_dir = (base / name.data()).string();
      std::filesystem::create_directories(config.artifact_dir, ignored);
    }
  }
  if (!config.artifact_dir.empty()) {
    (void)std::fprintf(stderr, "large_compare: artifacts=%s\n",
                       config.artifact_dir.c_str());
  }
  geometry geo;
  if (!make_geometry(config.bytes, config.chunk, config.kind, geo, error)) {
    return false;
  }
  if (config.track != "object" && config.track != "transport") {
    error = "invalid track";
    return false;
  }
  if (config.stream_count == 0 || config.stream_count > kBarrierMaxStreams ||
      config.stream_index >= config.stream_count) {
    error = "invalid stream index/count (need 0 <= index < count <= 64)";
    return false;
  }
  if (!config.barrier_file.empty() && config.warmup_reps + config.reps > 1) {
    error = "external barrier is single-use; run one measured row per process";
    return false;
  }
  const std::uint64_t window = config.window_override != 0
                                   ? config.window_override
                                   : credit_window(geo.chunk_count);
  if (window == 0 || window > 64 || window > geo.chunk_count) {
    error = "invalid credit window";
    return false;
  }
  const std::uint64_t slots =
      config.slots_override != 0
          ? config.slots_override
          : std::max<std::uint64_t>(2, next_pow2(window + 1));

  std::uint64_t sequence = 0;
  std::vector<std::uint64_t> measured_times;
  std::uint32_t measured_passes = 0;
  bool any_failure = false;

  for (std::uint32_t rep = 0; rep < config.warmup_reps + config.reps; ++rep) {
    if (g_supervisor_interrupted != 0) {
      error = "interrupted";
      return false;
    }
    const bool warmup = rep < config.warmup_reps;
    const std::uint32_t measured_rep = warmup ? rep : rep - config.warmup_reps;
    row result;
    std::string row_error;
    const bool succeeded =
        run_once(config, geo, window, slots, warmup, measured_rep, sequence++,
                 result, row_error);
    if (!succeeded && result.error.empty()) {
      result.error = row_error;
    }
    if (!succeeded) {
      any_failure = true;
    } else if (!warmup) {
      ++measured_passes;
      measured_times.push_back(result.completion_ns);
    }
    const std::string line = row_json(result);
    if (!write_jsonl({config.jsonl_path, line}, error)) {
      return false;
    }
    if (g_supervisor_interrupted != 0) {
      error = "interrupted";
      return false;
    }
    if (!succeeded) {
      error = result.error.empty() ? "run failed" : result.error;
    }
  }

  if (config.reps > 0 && measured_passes == 0) {
    if (error.empty()) {
      error = "no measured run passed";
    }
    return false;
  }
  if (any_failure && error.empty()) {
    error = "at least one measured run failed";
  }
  return !any_failure;
}

} // namespace large_compare

#endif // LARGE_COMPARE_COMMON_SUPERVISOR_H
