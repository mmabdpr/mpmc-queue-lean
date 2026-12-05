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

inline constexpr std::uint64_t kPageBytes = 4096;
inline constexpr std::uint64_t kDefaultBytes = UINT64_C(64) << 20U;
inline constexpr std::uint64_t kDefaultChunkBytes = UINT64_C(4) << 20U;
inline constexpr std::uint32_t kDefaultReps = 5;
inline constexpr std::uint64_t kPageMask = kPageBytes - 1;
inline constexpr std::uint64_t kMpmcAckBytes = UINT64_C(64) * 8;
inline constexpr std::uint64_t kMappingSlackBytes = UINT64_C(16) << 20U;
inline constexpr std::uint64_t kMappingCapBytes = UINT64_C(60) << 30U;
inline constexpr int kChildExecFailure = 127;
inline constexpr unsigned kUsPerMs = 1000;
inline constexpr unsigned kPollSliceUs = 200;
inline constexpr unsigned kTransferSliceUs = 500;
inline constexpr unsigned kPollMask = 0xffU;
inline constexpr std::size_t kRunIdBytes = 192;
inline constexpr std::size_t kArtifactNameBytes = 256;

inline auto supervisor_interrupted() noexcept -> volatile std::sig_atomic_t & {
  static volatile std::sig_atomic_t interrupted = 0;
  return interrupted;
}

struct run_config {
  std::string self_path;
  std::string adapter = "mpmc";
  std::uint64_t bytes = kDefaultBytes;
  std::uint64_t chunk = kDefaultChunkBytes;
  std::uint16_t kind = kKindDocument;
  std::string track = "object";
  bool prezero = false;
  std::uint32_t rep_index = 0;
  std::uint32_t reps = kDefaultReps;
  std::uint32_t warmup_reps = 1;
  std::uint64_t window_override = 0;
  std::uint64_t slots_override = 0;
  std::uint64_t deadline_ms = kDefaultDeadlineMs;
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
  int nats_port = kDefaultNatsPort;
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
    if (value > (UINT64_MAX - digit) / kDecimalBase) {
      return 0;
    }
    value = value * kDecimalBase + digit;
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
      << ",\"gib_s\":" << format_double(value.gib_s, kDefaultPrecision)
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
      (geo.chunk_bytes + kHeaderBytes + kPageMask) & ~kPageMask;
  if (sizing.slots == 0 || slot > UINT64_MAX / sizing.slots) {
    error = "invalid mpmc slot geometry";
    return false;
  }
  const std::uint64_t data_bytes = sizing.slots * slot;
  const std::uint64_t metadata = sizing.slots * kPageBytes;
  const std::uint64_t ack_bytes = kMpmcAckBytes;
  if (data_bytes > UINT64_MAX - metadata - ack_bytes - kMappingSlackBytes) {
    error = "mpmc mapping size overflow";
    return false;
  }
  const std::uint64_t required =
      data_bytes + metadata + ack_bytes + kMappingSlackBytes;
  if (required > kMappingCapBytes) {
    error = "mpmc mapping exceeds the default 64 GiB cap";
    return false;
  }
#if defined(__linux__)
  struct statvfs info {};
  if (::statvfs("/dev/shm", &info) == 0) {
    const std::uint64_t available = static_cast<std::uint64_t>(info.f_bavail) *
                                    static_cast<std::uint64_t>(info.f_frsize);
    if (available < required) {
      std::array<char, kRunIdBytes> buffer{};
      copy_text(std::format("insufficient /dev/shm: need {} bytes, have {}",
                            required, available),
                buffer.data(), buffer.size());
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
  attempt(attempt &&) = delete;
  auto operator=(attempt &&) -> attempt & = delete;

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
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg, hicpp-vararg): execl is variadic by POSIX
        ::execl(self_path.c_str(), self_path.c_str(), "worker", "--config",
                config_paths.at(index).c_str(), static_cast<char *>(nullptr));
      } else {
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg, hicpp-vararg): execl is variadic by POSIX
        ::execl(self_path.c_str(), self_path.c_str(), "--config",
                config_paths.at(index).c_str(), static_cast<char *>(nullptr));
      }
      ::_exit(kChildExecFailure);
    }
    pids.at(index) = pid;
    return true;
  }

  auto reap_nonblocking(int index) -> bool {
    if (reaped.at(index) || pids.at(index) <= 0) {
      return true;
    }
    struct rusage info {};
    pid_t result = -1;
    for (;;) {
      result = ::wait4(pids.at(index), &status.at(index), WNOHANG, &info);
      if (result >= 0 || errno != EINTR) {
        break;
      }
    }
    if (result == pids.at(index)) {
      usage.at(index) = info;
      reaped.at(index) = true;
      return true;
    }
    if (result < 0 && errno == ECHILD) {
      /* Already reaped elsewhere: do not treat a missing status as success. */
      status.at(index) = -1;
      reaped.at(index) = true;
      return true;
    }
    return result == 0;
  }

  [[nodiscard]] auto exited(int index) const -> bool {
    return reaped.at(index);
  }

  [[nodiscard]] auto exit_ok(int index) const -> bool {
    /* The Darwin WIFEXITED/WEXITSTATUS macros cast their argument to int*
     * (for historical union-wait compatibility), which would otherwise drop
     * this member function's const qualification.  Darwin therefore needs a
     * mutable copy; the POSIX-conformant Linux macros accept a const copy. */
    const int raw = status.at(index);
#if defined(__linux__)
    const int mutable_status = raw;
#else
    int mutable_status = raw;
#endif
    return reaped.at(index) && WIFEXITED(mutable_status) &&
           WEXITSTATUS(mutable_status) == 0;
  }

  [[nodiscard]] auto all_reaped() const -> bool {
    for (int i = 0; i < 2; ++i) {
      if (pids.at(i) > 0 && !reaped.at(i)) {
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
        ::usleep(kUsPerMs);
      }
    }
    return all_reaped();
  }

  void signal_workers(int signal_number) {
    for (int i = 0; i < 2; ++i) {
      if (pids.at(i) > 0 && !reaped.at(i)) {
        if (::kill(-pids.at(i), signal_number) != 0) {
          (void)::kill(pids.at(i), signal_number);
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
      if (pids.at(i) > 0 && !reaped.at(i)) {
        struct rusage info {};
        pid_t result = -1;
        for (;;) {
          result = ::wait4(pids.at(i), &status.at(i), 0, &info);
          if (result >= 0 || errno != EINTR) {
            break;
          }
        }
        if (result < 0 && errno != ECHILD) {
          wait_error_ = std::string("wait4 failed: ") + error_text(errno);
        } else {
          usage.at(i) = info;
        }
        reaped.at(i) = true;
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

struct credit_settings {
  std::uint64_t window;
  std::uint64_t slots;
};

inline auto fill_row_metadata(row &out, const run_config &config,
                              const geometry &geo,
                              const credit_settings &credits, bool warmup,
                              std::uint32_t rep,
                              std::uint64_t sequence) -> std::uint64_t {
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
  out.window = credits.window;
  out.slots = credits.slots;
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
  out.slots = iceoryx ? credits.window + 1 : credits.slots;
  if (iceoryx) {
    out.subscriber_slots = std::max<std::uint64_t>(credits.window, 2);
    /* iceoryx2 0.10 pool samples per data segment:
     * max_subscribers * (buffer slots + 2 borrowed) + history + publisher
     * loans, with one subscriber, no history, and window + 1 loans. */
    out.pool_slots = out.subscriber_slots + 2 + credits.window + 1;
    out.initial_slice_bytes = geo.chunk_bytes + kHeaderBytes;
  } else if (config.adapter == "mpmc") {
    out.pool_slots = credits.slots;
  }

  std::uint64_t warmup_stream = 0;
  if (config.stream_id != 0) {
    /* A runner-supplied seed pairs the measured streams and never mixes in
     * the PID. The endpoint pre-touch uses the same seed XOR the fixed
     * constant. */
    const std::uint64_t measured_stream = config.stream_id;
    warmup_stream = config.stream_id ^ kStreamWarmupXor;
    out.stream_id = warmup ? warmup_stream : measured_stream;
  } else {
    warmup_stream = make_stream_id(sequence, rep, true) ^ kStreamWarmupXor;
    /* Preserve the historical row value for --warmup repetitions. */
    out.stream_id = make_stream_id(sequence, rep, warmup);
  }
  std::array<char, kRunIdBytes> run_id{};
  copy_text(std::format("{}-{}-{}-{}-{}-r{}-{}-{:x}",
                        config.label.empty() ? "run" : config.label,
                        config.adapter, kind_name(geo.kind), geo.total_bytes,
                        geo.chunk_bytes, rep, warmup ? "warmup" : "measured",
                        out.stream_id),
            run_id.data(), run_id.size());
  out.run_id = run_id.data();
  return warmup_stream;
}

struct attempt_names {
  std::string data;
  std::string ack;
  std::string control;
  std::string redis_data;
  std::string redis_ack;
  std::string nats_subject;
  std::string nats_ack_subject;
  std::string iceoryx_service;
  std::string iceoryx_ack_service;
};

inline auto isolated_name(const std::string &prefix,
                          const std::string &fallback,
                          std::uint64_t nonce) -> std::string {
  return prefix.empty() ? fallback : prefix + "-" + std::to_string(nonce);
}

inline auto make_attempt_names(const run_config &config,
                               std::uint64_t sequence) -> attempt_names {
  const std::uint64_t nonce = now_ns() ^
                              (static_cast<std::uint64_t>(::getpid()) << 32U) ^
                              (sequence * kValuePrime);
  const std::string data_name =
      "lc-" + std::to_string(static_cast<std::int64_t>(::getpid())) + "-" +
      std::to_string(nonce);
  attempt_names names;
  names.data = data_name;
  names.ack = data_name + "-ack";
  names.control = control_unique_name(nonce);
  /* Explicit endpoint names are prefixes; the attempt nonce keeps concurrent
   * runs isolated. */
  names.redis_data = isolated_name(config.redis_data_key, names.data, nonce);
  names.redis_ack = isolated_name(config.redis_ack_key, names.ack, nonce);
  names.nats_subject = isolated_name(config.nats_subject, names.data, nonce);
  names.nats_ack_subject =
      isolated_name(config.nats_ack_subject, names.ack, nonce);
  names.iceoryx_service =
      isolated_name(config.iceoryx_service, names.data, nonce);
  names.iceoryx_ack_service =
      isolated_name(config.iceoryx_ack_service, names.ack, nonce);
  return names;
}

inline void configure_worker_base(worker_config &base, const run_config &config,
                                  const geometry &geo,
                                  const credit_settings &credits,
                                  const row &out, const attempt_names &names,
                                  std::uint64_t warmup_stream) {
  base.adapter = config.adapter;
  base.producer = false;
  base.run_id = out.run_id;
  base.control_name = names.control;
  base.data_name =
      config.adapter == "iceoryx2" ? names.iceoryx_service : names.data;
  base.ack_name =
      config.adapter == "iceoryx2" ? names.iceoryx_ack_service : names.ack;
  base.redis_socket = config.redis_socket;
  base.redis_data_key = names.redis_data;
  base.redis_ack_key = names.redis_ack;
  base.nats_host = config.nats_host;
  base.nats_port = config.nats_port;
  base.nats_subject = names.nats_subject;
  base.nats_ack_subject = names.nats_ack_subject;
  base.iceoryx_service = names.iceoryx_service;
  base.iceoryx_ack_service = names.iceoryx_ack_service;
  base.bytes = geo.total_bytes;
  base.chunk = geo.chunk_bytes;
  base.stream_id = out.stream_id;
  base.window = credits.window;
  base.slots = out.slots;
  base.kind = geo.kind;
  base.track = config.track;
  base.prezero = config.prezero;
  base.first_touch = out.first_touch;
  base.deadline_ms = config.deadline_ms;

  /* Pre-touch every physical slot and wrap the ring once. This is endpoint
   * setup, separate from any full warmup repetition row. The count stays
   * 2 * ring slots for every adapter; it is not a page-coverage claim. */
  const std::uint64_t warmup_chunks =
      std::max<std::uint64_t>(2, 2 * credits.slots);
  base.warmup_bytes = warmup_chunks * geo.chunk_bytes;
  base.warmup_stream_id = warmup_stream;
}

inline auto prepare_attempt(attempt &state, const run_config &config,
                            const geometry &geo, const credit_settings &credits,
                            row &out, std::string &error) -> bool {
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
      !preflight_mpmc(geo, {credits.slots, credits.window}, error)) {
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
  state.stats_paths.at(0) = prefix + "-consumer.stats";
  state.stats_paths.at(1) = prefix + "-producer.stats";
  state.config_paths.at(0) = prefix + "-consumer.conf";
  state.config_paths.at(1) = prefix + "-producer.conf";
  state.base.stats_path = state.stats_paths.at(1);

  worker_config consumer = state.base;
  consumer.producer = false;
  consumer.stats_path = state.stats_paths.at(0);
  worker_config producer = state.base;
  producer.producer = true;
  producer.stats_path = state.stats_paths.at(1);

  if (!write_worker_config(state.config_paths.at(0), consumer, error) ||
      !write_worker_config(state.config_paths.at(1), producer, error)) {
    out.error = error;
    return false;
  }

  if (!state.control.create(state.base.control_name, geo.chunk_count,
                            credits.window, error)) {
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
  return true;
}

inline auto check_worker_health(attempt &state, std::string &error,
                                const char *exited_message) -> bool {
  if (!state.reap_nonblocking(0) || !state.reap_nonblocking(1)) {
    error = "waitpid failed";
    return false;
  }
  if (state.control.has_error(true)) {
    error = state.control.error_text(true);
    return false;
  }
  if (state.control.has_error(false)) {
    error = state.control.error_text(false);
    return false;
  }
  if (state.exited(0) || state.exited(1)) {
    error = exited_message;
    return false;
  }
  return true;
}

inline auto poll_ready_workers(attempt &state, const external_barrier &barrier,
                               std::string &error) -> bool {
  if (supervisor_interrupted() != 0) {
    error = "interrupted";
    return false;
  }
  if (barrier.valid() && !barrier.go() && barrier.aborted()) {
    error = "external barrier aborted by a peer stream";
    return false;
  }
  return check_worker_health(state, error,
                             "worker exited before the start barrier");
}

inline auto wait_for_workers_ready(attempt &state,
                                   const external_barrier &barrier,
                                   const run_config &config, bool &ready,
                                   std::string &error) -> bool {
  const std::uint64_t ready_deadline =
      now_ns() + config.deadline_ms * UINT64_C(1000000);
  ready = false;
  while (now_ns() < ready_deadline) {
    if (!poll_ready_workers(state, barrier, error)) {
      return false;
    }
    if (state.control.both_ready()) {
      ready = true;
      return true;
    }
    ::usleep(kPollSliceUs);
  }
  return true;
}

inline auto poll_barrier_workers(attempt &state, std::uint64_t &polls,
                                 std::string &error) -> bool {
  if ((polls++ & kPollMask) != 0) {
    return true;
  }
  if (supervisor_interrupted() != 0) {
    error = "interrupted";
    return false;
  }
  return check_worker_health(state, error,
                             "worker exited before the external start barrier");
}

inline auto start_with_barrier(attempt &state, external_barrier &barrier,
                               barrier_abort_guard &guard,
                               const run_config &config, row &out,
                               std::string &error,
                               usage &server_before) -> bool {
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
        return poll_barrier_workers(state, barrier_polls, poll_error);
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
  guard.release();
  return true;
}

inline auto start_workers(attempt &state, external_barrier &barrier,
                          barrier_abort_guard &guard, const run_config &config,
                          row &out, std::string &error,
                          usage &server_before) -> bool {
  if (!barrier.valid()) {
    server_before =
        config.server_pid > 0 ? pid_usage(config.server_pid) : usage{};
    state.control.release_start(now_ns());
    return true;
  }
  return start_with_barrier(state, barrier, guard, config, out, error,
                            server_before);
}

inline auto poll_transfer(attempt &state, bool &both_exited,
                          std::string &error) -> bool {
  if (supervisor_interrupted() != 0) {
    error = "interrupted";
    return false;
  }
  if (!state.reap_nonblocking(0) || !state.reap_nonblocking(1)) {
    error = "waitpid failed";
    return false;
  }
  if (state.control.has_error(true)) {
    error = state.control.error_text(true);
    return false;
  }
  if (state.control.has_error(false)) {
    error = state.control.error_text(false);
    return false;
  }
  if (state.exited(0) && !state.exit_ok(0)) {
    error = "consumer exited with a failure status";
    return false;
  }
  if (state.exited(1) && !state.exit_ok(1)) {
    error = "producer exited with a failure status";
    return false;
  }
  if (state.exited(0) && state.exited(1)) {
    both_exited = true;
    return false;
  }
  return true;
}

inline void wait_for_transfer(attempt &state, const run_config &config,
                              std::string &error, bool &both_exited) {
  const std::uint64_t transfer_deadline =
      now_ns() + config.deadline_ms * UINT64_C(1000000);
  both_exited = false;
  while (now_ns() < transfer_deadline) {
    if (!poll_transfer(state, both_exited, error)) {
      break;
    }
    ::usleep(kTransferSliceUs);
  }
  if (!both_exited && error.empty()) {
    error = "transfer deadline exceeded";
  }
}

struct run_timestamps {
  std::uint64_t barrier_start;
  std::uint64_t producer_start;
  std::uint64_t consumer_start;
  std::uint64_t producer_done;
  std::uint64_t consumer_done;
};

inline auto read_run_timestamps(attempt &state, row &out) -> run_timestamps {
  const run_timestamps timestamps{
      state.control.start_ns(), state.control.worker_start_ns(true),
      state.control.worker_start_ns(false), state.control.done_ns(true),
      state.control.done_ns(false)};
  /* Absolute timestamps are recorded even on a failure path so a failed row
   * still describes the real geometry and the real start/finish interval. */
  out.started_ns = timestamps.barrier_start;
  out.finished_ns = timestamps.consumer_done;
  if (timestamps.barrier_start != 0 &&
      timestamps.consumer_done >= timestamps.barrier_start) {
    out.completion_ns = timestamps.consumer_done - timestamps.barrier_start;
  }
  return timestamps;
}

inline void set_outcome_error(row &out, attempt &state, const geometry &geo,
                              const run_timestamps &timestamps) {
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
  } else if (timestamps.barrier_start == 0 || timestamps.producer_start == 0 ||
             timestamps.producer_done < timestamps.producer_start ||
             timestamps.consumer_done < timestamps.barrier_start) {
    out.error = "timestamps are missing or out of order";
  }
}

inline void set_derived_timings(row &out, const geometry &geo,
                                const run_timestamps &timestamps) {
  out.producer_ns = timestamps.producer_done - timestamps.producer_start;
  out.consumer_ns = timestamps.consumer_done >= timestamps.consumer_start
                        ? timestamps.consumer_done - timestamps.consumer_start
                        : 0;
  out.ack_drain_ns = timestamps.producer_done > timestamps.consumer_done
                         ? timestamps.producer_done - timestamps.consumer_done
                         : 0;
  out.gib_s = gib_per_second(geo.total_bytes, out.completion_ns);
}

inline void attach_transport_config(row &out, const std::string &config) {
  out.config = config;
  const std::uint64_t reported_slots = json_number_field(out.config, "slots");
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

inline void attach_producer_stats(row &out, const stat_summary &stats) {
  out.producer_cpu_ns = stats.number("cpu_ns");
  out.producer_rss_bytes = stats.number("rss_bytes");
  out.fill_p50_ns = stats.number("fill_p50_ns");
  out.fill_p99_ns = stats.number("fill_p99_ns");
  out.fill_max_ns = stats.number("fill_max_ns");
  out.hash_p50_ns = stats.number("hash_p50_ns");
  out.hash_p99_ns = stats.number("hash_p99_ns");
  out.hash_max_ns = stats.number("hash_max_ns");
  out.send_p50_ns = stats.number("send_p50_ns");
  out.send_p99_ns = stats.number("send_p99_ns");
  out.send_max_ns = stats.number("send_max_ns");
  const std::string transport_config = stats.text("transport_config");
  if (!transport_config.empty()) {
    attach_transport_config(out, transport_config);
  }
}

inline void attach_consumer_stats(row &out, const stat_summary &stats) {
  out.consumer_cpu_ns = stats.number("cpu_ns");
  out.consumer_rss_bytes = stats.number("rss_bytes");
  out.consumer_hash_p50_ns = stats.number("hash_p50_ns");
  out.consumer_hash_p99_ns = stats.number("hash_p99_ns");
  out.consumer_hash_max_ns = stats.number("hash_max_ns");
  out.validate_p50_ns = stats.number("validate_p50_ns");
  out.validate_p99_ns = stats.number("validate_p99_ns");
  out.validate_max_ns = stats.number("validate_max_ns");
  out.payload_check_p50_ns = stats.number("payload_check_p50_ns");
  out.payload_check_p99_ns = stats.number("payload_check_p99_ns");
  out.payload_check_max_ns = stats.number("payload_check_max_ns");
  out.payload_check_samples = stats.number("payload_check_samples");
  out.payload_check_retained = stats.number("payload_check_retained");
  out.latency_p50_ns = stats.number("latency_p50_ns");
  out.latency_p99_ns = stats.number("latency_p99_ns");
  out.latency_max_ns = stats.number("latency_max_ns");
  out.validated_latency_p50_ns = stats.number("validated_latency_p50_ns");
  out.validated_latency_p99_ns = stats.number("validated_latency_p99_ns");
  out.latency_samples = stats.number("latency_samples");
  out.latency_retained = stats.number("latency_retained");
  out.missing_timestamps = stats.number("missing_timestamps");
}

inline void attach_worker_stats(row &out, const attempt &state,
                                std::uint64_t chunk_count, bool warmup) {
  const stat_summary producer_stats =
      read_stat_summary(state.stats_paths.at(1));
  const stat_summary consumer_stats =
      read_stat_summary(state.stats_paths.at(0));
  if (!producer_stats.present || !consumer_stats.present) {
    out.error = "worker stats are missing";
  }
  if (producer_stats.present) {
    attach_producer_stats(out, producer_stats);
  }
  if (consumer_stats.present) {
    attach_consumer_stats(out, consumer_stats);
  }
  if (!warmup &&
      (out.missing_timestamps != 0 || out.latency_samples != chunk_count)) {
    out.error = "per-chunk timestamps are incomplete";
  }
}

inline auto run_once(const run_config &config, const geometry &geo,
                     std::uint64_t window, std::uint64_t slots, bool warmup,
                     std::uint32_t rep, std::uint64_t sequence, row &out,
                     std::string &error) -> bool {
  const credit_settings credits{window, slots};
  const std::uint64_t warmup_stream =
      fill_row_metadata(out, config, geo, credits, warmup, rep, sequence);
  const attempt_names names = make_attempt_names(config, sequence);

  attempt state;
  configure_worker_base(state.base, config, geo, credits, out, names,
                        warmup_stream);

  external_barrier barrier;
  if (!config.barrier_file.empty()) {
    if (!barrier.open(config.barrier_file, config.stream_count, error)) {
      out.error = "external barrier: " + error;
      return false;
    }
  }
  /* Until go is observed, any failure aborts sibling streams. */
  barrier_abort_guard barrier_guard(barrier);

  if (!prepare_attempt(state, config, geo, credits, out, error)) {
    return false;
  }

  bool ready = false;
  if (!wait_for_workers_ready(state, barrier, config, ready, error)) {
    ready = false;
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
  if (!start_workers(state, barrier, barrier_guard, config, out, error,
                     server_before)) {
    return false;
  }

  bool both_exited = false;
  wait_for_transfer(state, config, error, both_exited);
  const usage server_after =
      config.server_pid > 0 ? pid_usage(config.server_pid) : usage{};
  if (server_after.valid && server_before.valid &&
      server_after.cpu_ns >= server_before.cpu_ns) {
    out.server_cpu_ns = server_after.cpu_ns - server_before.cpu_ns;
    out.server_rss_bytes = server_after.rss_bytes;
  }

  const run_timestamps timestamps = read_run_timestamps(state, out);

  if (!both_exited) {
    out.error = error;
    state.control.request_abort();
    (void)state.finish(out.cleanup_error);
    return false;
  }

  set_outcome_error(out, state, geo, timestamps);
  if (!out.error.empty()) {
    (void)state.finish(out.cleanup_error);
    return false;
  }

  set_derived_timings(out, geo, timestamps);
  attach_worker_stats(out, state, geo.chunk_count, warmup);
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
  const std::string *path;
  const std::string *line;
};

inline auto write_jsonl(const jsonl_record &record,
                        std::string &error) -> bool {
  if (record.path->empty()) {
    if (std::fputs(record.line->c_str(), stdout) < 0 ||
        std::fflush(stdout) != 0) {
      error = "could not write result to stdout";
      return false;
    }
    return true;
  }
  std::ofstream out(*record.path, std::ios::app);
  if (!out) {
    error = "could not open the JSONL result file";
    return false;
  }
  out << *record.line;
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

inline void ensure_artifact_directory(run_config &config) {
  if (config.artifact_dir.empty()) {
    std::error_code ignored;
    const std::filesystem::path base =
        std::filesystem::temp_directory_path(ignored);
    if (!ignored) {
      std::array<char, kArtifactNameBytes> name{};
      copy_text(std::format("large_compare-{}-{}",
                            static_cast<std::int64_t>(::getpid()), now_ns()),
                name.data(), name.size());
      config.artifact_dir = (base / name.data()).string();
      std::filesystem::create_directories(config.artifact_dir, ignored);
    }
  }
  if (!config.artifact_dir.empty()) {
    print(stderr, "large_compare: artifacts={}\n", config.artifact_dir);
  }
}

inline auto prepare_run_geometry(const run_config &config, geometry &geo,
                                 credit_settings &credits,
                                 std::string &error) -> bool {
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
  credits.window = config.window_override != 0 ? config.window_override
                                               : credit_window(geo.chunk_count);
  if (credits.window == 0 || credits.window > kMaxCreditWindow ||
      credits.window > geo.chunk_count) {
    error = "invalid credit window";
    return false;
  }
  credits.slots =
      config.slots_override != 0
          ? config.slots_override
          : std::max<std::uint64_t>(2, next_pow2(credits.window + 1));
  return true;
}

struct run_progress {
  std::uint32_t measured_passes = 0;
  std::vector<std::uint64_t> measured_times;
  bool any_failure = false;
};

inline auto run_repetition(const run_config &config, const geometry &geo,
                           const credit_settings &credits, bool warmup,
                           std::uint32_t measured_rep, std::uint64_t sequence,
                           run_progress &progress, std::string &error) -> bool {
  row result;
  std::string row_error;
  const bool succeeded =
      run_once(config, geo, credits.window, credits.slots, warmup, measured_rep,
               sequence, result, row_error);
  if (!succeeded && result.error.empty()) {
    result.error = row_error;
  }
  if (!succeeded) {
    progress.any_failure = true;
  } else if (!warmup) {
    ++progress.measured_passes;
    progress.measured_times.push_back(result.completion_ns);
  }
  const std::string line = row_json(result);
  if (!write_jsonl({&config.jsonl_path, &line}, error)) {
    return false;
  }
  if (!succeeded) {
    error = result.error.empty() ? "run failed" : result.error;
  }
  return true;
}

inline auto run_repetitions(const run_config &config, const geometry &geo,
                            const credit_settings &credits,
                            run_progress &progress,
                            std::string &error) -> bool {
  std::uint64_t sequence = 0;
  for (std::uint32_t rep = 0; rep < config.warmup_reps + config.reps; ++rep) {
    if (supervisor_interrupted() != 0) {
      error = "interrupted";
      return false;
    }
    const bool warmup = rep < config.warmup_reps;
    const std::uint32_t measured_rep = warmup ? rep : rep - config.warmup_reps;
    if (!run_repetition(config, geo, credits, warmup, measured_rep, sequence++,
                        progress, error)) {
      return false;
    }
    if (supervisor_interrupted() != 0) {
      error = "interrupted";
      return false;
    }
  }
  return true;
}

inline auto run_supervisor(const run_config &input,
                           std::string &error) -> bool {
  (void)std::signal(SIGCHLD, SIG_DFL);
  run_config config = input;
  ensure_artifact_directory(config);

  geometry geo;
  credit_settings credits{};
  if (!prepare_run_geometry(config, geo, credits, error)) {
    return false;
  }

  run_progress progress;
  if (!run_repetitions(config, geo, credits, progress, error)) {
    return false;
  }
  if (config.reps > 0 && progress.measured_passes == 0) {
    if (error.empty()) {
      error = "no measured run passed";
    }
    return false;
  }
  if (progress.any_failure && error.empty()) {
    error = "at least one measured run failed";
  }
  return !progress.any_failure;
}

} // namespace large_compare

#endif // LARGE_COMPARE_COMMON_SUPERVISOR_H
