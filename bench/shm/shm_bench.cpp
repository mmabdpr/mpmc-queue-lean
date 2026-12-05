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
 * Multi-process benchmark for the mpmc shared-memory channel.
 *
 * One invocation is an orchestrator: it forks and execs itself once per
 * participant so every producer and consumer is a real process, then
 * synchronises them through pipes.  Participant processes connect to the
 * named channel themselves (an inherited handle is deliberately unusable
 * after fork).
 *
 * Modes:
 *   throughput  P producer processes, C consumer processes, one FIFO,
 *               exactly messages_per_producer messages per producer, every
 *               message verified byte-for-byte at the consumer.
 *   latency     closed-loop batched ping-pong over two unidirectional
 *               channels (a single bidirectional FIFO would let a process
 *               receive its own message).  Reported as half-RTT.
 *
 * payload 0 selects the control-plane variant: zero-length messages, so the
 * four queue operations run without touching payload bytes.
 *
 * Build (from the repository root):
 *   clang++ -O3 -std=c++17 -I include bench/shm/shm_bench.cpp \
 *       build-shm-final2/libmpmc.a -lpthread -o .bench/build/shm_bench
 */
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
// NOLINTNEXTLINE(cppcoreguidelines-macro-usage): feature-test macro must be defined before system headers
#define _DARWIN_C_SOURCE 1
#endif
#ifndef _POSIX_C_SOURCE
// NOLINTNEXTLINE(cppcoreguidelines-macro-usage): feature-test macro must be defined before system headers
#define _POSIX_C_SOURCE 200809L
#endif

#include "mpmc/shm.h"

#include "bench_common.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cinttypes>
#include <climits>
#include <cmath>
#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <exception>
#include <iterator>
// NOLINTNEXTLINE(modernize-deprecated-headers): PATH_MAX is a POSIX symbol that the include model maps from <limits.h>
#include <limits.h>
// NOLINTNEXTLINE(modernize-deprecated-headers): SIGKILL and kill are POSIX symbols that the include model maps from <signal.h>
#include <signal.h>
#include <span>
// NOLINTNEXTLINE(modernize-deprecated-headers): realpath is a POSIX symbol that the include model maps from <stdlib.h>
#include <stdlib.h>
#include <string>
#include <string_view>
#include <sys/stat.h>
// NOLINTNEXTLINE(misc-include-cleaner): macOS SDK model: <sys/types.h> provides pid_t/ssize_t/off_t it cannot map
#include <sys/types.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

#include <fcntl.h>
#include <poll.h>
#include <sched.h>

#if defined(__APPLE__)
#include <mach-o/dyld.h>
#endif

namespace {

using u64 = std::uint64_t;

constexpr std::uint32_t kConsumerFileMagic = 0x53484331U; /* "SHC1" */
constexpr u64 kBase36Radix = 36;
constexpr u64 kLatencySlotSlack = 8;
constexpr u64 kMinimumSlots = 64;
constexpr u64 kLargePayloadThreshold = 1ULL << 20U;
constexpr u64 kLargePayloadSlots = 256;
constexpr u64 kDefaultSlots = 4096;
constexpr u64 kSmallPayloadMax = 64;
constexpr u64 kMediumPayloadMax = 4096;
constexpr u64 kSmallPayloadTotal = 8000000ULL;
constexpr u64 kMediumPayloadTotal = 4000000ULL;
constexpr u64 kLargePayloadTotal = 32768ULL;
constexpr unsigned kPrivateDirMode = 0700;
constexpr u64 kSendSpinYieldMask = 1023U;
constexpr u64 kRecvSpinYieldMask = 8191U;
constexpr int kPlacementExit = 9;
constexpr int kProducerSendExit = 5;
constexpr int kConsumerWriteExit = 6;
constexpr int kConsumerMismatchExit = 7;
constexpr int kPongSendExit = 8;
constexpr std::size_t kPathBufferBytes = 4096;
constexpr std::size_t kBitmapPathBytes = 1024;
constexpr std::size_t kLatencyLineBytes = 512;
constexpr int kChildDupExit = 120;
constexpr int kChildExecExit = 121;
constexpr int kReapSleepUs = 100;
constexpr double kMedianFactor = 0.5;
constexpr int kReadyTimeoutMs = 120000;
constexpr std::uint32_t kConsumerIndexModulus = 14;
constexpr double kEvidenceSeconds = 0.001;
constexpr double kEvidenceTolerance = 1e-12;
constexpr u64 kCheckedAddLeft = 7;
constexpr u64 kCheckedAddRight = 5;
constexpr u64 kCheckedAddSum = 12;
constexpr double kNanosecondsPerSecond = 1e9;
constexpr double kLatencyFactor = 2.0;
constexpr double kBytesPerGiB = 1073741824.0;
constexpr double kMicrosecondsPerSecond = 1e6;

struct options {
  std::string mode = "throughput";
  std::string worker; /* empty for the orchestrator */
  std::uint32_t producers = 1;
  std::uint32_t consumers = 1;
  u64 payload = 64;
  u64 slots = 0;                 /* 0 => derived */
  u64 slot_size = 0;             /* 0 => derived */
  u64 messages_per_producer = 0; /* 0 => derived */
  u64 per_producer = 0;          /* worker consumer: sequence bound */
  u64 batch = 32;
  u64 batches = 20000;
  u64 warmup_batches = 100;
  std::uint32_t reps = 5;
  std::uint32_t warmup = 1;
  std::string api = "reserve";
  std::string verify = "full"; /* full | descriptor */
  bool pin = true;
  int core_base = 0;
  std::string channel;
  std::string ack_channel;
  std::string bitmap;
  std::string result;
  std::string work_dir;
  std::string json;
  std::string label = "mpmc-shm";
  std::uint32_t index = 0;
  u64 quota = 0;
};

struct child_handle {
  // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <sys/types.h> to pid_t
  pid_t pid = -1;
  int ready_fd = -1;
  int start_fd = -1;
};

struct run_result {
  bool ok = false;
  bool warmup = false;
  double seconds = 0.0;
  double half_rtt_ns = 0.0;
  double sample_median_ns = 0.0;
  double sample_min_ns = 0.0;
  double sample_max_ns = 0.0;
  u64 messages = 0;
  u64 bytes = 0;
  std::string error;
  double timer_quantum_ns = 0.0;
};

/* The count fields a latency record must carry, grouped so the expected
 * values and the parsed values cannot be swapped positionally. */
struct latency_shape {
  u64 batch = 0;
  u64 batches = 0;
  u64 warmup_batches = 0;
};

struct latency_evidence {
  double seconds = 0.0;
  latency_shape shape;
  std::vector<double> samples;
};

enum class latency_evidence_status : std::uint8_t { ok, missing, invalid };

auto read_latency_evidence(const std::string &path,
                           const latency_shape &expected,
                           latency_evidence *out) -> latency_evidence_status;
auto write_latency_evidence(const std::string &path, const latency_shape &shape,
                            double seconds,
                            const std::vector<double> &samples) -> bool;

/* ------------------------------------------------------------------ */

/* The format attribute both documents the contract and lets the compiler
 * check every call site; it also exempts the va_list forward below from
 * -Wformat-nonliteral, which cannot see through a wrapper. */
// NOLINTNEXTLINE(cert-dcl50-cpp): intentional printf-style diagnostic helper
__attribute__((format(printf, 1, 2))) void die(const char *format, ...) {
  // NOLINTNEXTLINE(cppcoreguidelines-init-variables): va_start initializes the list; C has no portable initializer for va_list
  va_list args;
  va_start(args, format);
  (void)std::fprintf(stderr, "shm_bench: ");
  (void)std::vfprintf(stderr, format, args);
  (void)std::fprintf(stderr, "\n");
  va_end(args);
  /* `_Exit` is async-signal-safe; `exit` would run shared atexit/stdio state
   * while the orchestrator's forked workers may still be running. */
  std::_Exit(2);
}

/* Result-file grammar: a literal prefix, one nonempty numeric field, and only
 * a line terminator after it.  Parse with the strto* family so range errors
 * are reported instead of silently wrapped. */
auto at_line_end(const char *cursor) -> bool {
  return *cursor == '\0' || *cursor == '\n' || *cursor == '\r';
}

auto parse_line_int(const char *line, const char *prefix, int *out) -> bool {
  const std::size_t length = std::strlen(prefix);
  if (std::strncmp(line, prefix, length) != 0) {
    return false;
  }
  char *end = nullptr;
  errno = 0;
  const char *const digits =
      std::next(line, static_cast<std::ptrdiff_t>(length));
  const std::int64_t value = std::strtol(digits, &end, 10);
  if (errno != 0 || end == digits || !at_line_end(end) || value < INT_MIN ||
      value > INT_MAX) {
    return false;
  }
  *out = static_cast<int>(value);
  return true;
}

auto parse_line_u64(const char *line, const char *prefix, u64 *out) -> bool {
  const std::size_t length = std::strlen(prefix);
  if (std::strncmp(line, prefix, length) != 0) {
    return false;
  }
  char *end = nullptr;
  errno = 0;
  const char *const digits =
      std::next(line, static_cast<std::ptrdiff_t>(length));
  const std::uint64_t value = std::strtoull(digits, &end, 10);
  if (errno != 0 || end == digits || !at_line_end(end)) {
    return false;
  }
  *out = static_cast<u64>(value);
  return true;
}

auto parse_line_double(const char *line, const char *prefix,
                       double *out) -> bool {
  const std::size_t length = std::strlen(prefix);
  if (std::strncmp(line, prefix, length) != 0) {
    return false;
  }
  char *end = nullptr;
  errno = 0;
  const char *const digits =
      std::next(line, static_cast<std::ptrdiff_t>(length));
  const double value = std::strtod(digits, &end);
  if (errno != 0 || end == digits || !at_line_end(end)) {
    return false;
  }
  *out = value;
  return true;
}

/* Checked writer for a requested artifact.  Every formatted write and the
 * close are recorded so a full disk or a short write fails the process
 * instead of leaving a partial file that looks like evidence. */
class artifact_writer {
public:
  explicit artifact_writer(gsl::owner<FILE *> file) : file_(file) {}
  artifact_writer(const artifact_writer &) = delete;
  auto operator=(const artifact_writer &) -> artifact_writer & = delete;
  artifact_writer(artifact_writer &&) = delete;
  auto operator=(artifact_writer &&) -> artifact_writer & = delete;
  ~artifact_writer() {
    if (file_ != nullptr) {
      (void)std::fclose(file_);
    }
  }

  // NOLINTNEXTLINE(cert-dcl50-cpp): intentional printf-style artifact writer
  __attribute__((format(printf, 2, 3))) void write(const char *format, ...) {
    // NOLINTNEXTLINE(cppcoreguidelines-init-variables): va_start initializes the list; C has no portable initializer for va_list
    va_list args;
    va_start(args, format);
    if (std::vfprintf(file_, format, args) < 0) {
      ok_ = false;
    }
    va_end(args);
  }

  /* Flushes and closes the stream; false if any write or the close failed. */
  auto finish() -> bool {
    if (std::ferror(file_) != 0) {
      ok_ = false;
    }
    if (std::fclose(file_) != 0) {
      ok_ = false;
    }
    file_ = nullptr;
    return ok_;
  }

private:
  gsl::owner<FILE *> file_;
  bool ok_ = true;
};

/* Writes one complete binary record and folds the result into `ok`. */
auto write_binary(FILE *file, const void *data, std::size_t size,
                  bool succeeded) -> bool {
  if (!succeeded || size == 0) {
    return succeeded;
  }
  return std::fwrite(data, 1, size, file) == size;
}

auto base36(std::uint64_t value) -> std::string {
  static constexpr std::string_view digits =
      "0123456789abcdefghijklmnopqrstuvwxyz";
  if (value == 0) {
    return "0";
  }
  std::string text;
  while (value != 0) {
    text.push_back(digits[value % kBase36Radix]);
    value /= kBase36Radix;
  }
  std::reverse(text.begin(), text.end());
  return text;
}

auto derived_slots(const options &opts) -> u64 {
  if (opts.mode == "latency") {
    u64 target = 0;
    if (!mpmc_bench::checked_add_u64(opts.batch, kLatencySlotSlack, &target)) {
      return UINT64_MAX;
    }
    return std::max<u64>(kMinimumSlots, target);
  }
  if (opts.payload >= kLargePayloadThreshold) {
    return kLargePayloadSlots;
  }
  return kDefaultSlots;
}

auto derived_slot_size(const options &opts) -> u64 {
  return std::max<u64>(kMinimumSlots, opts.payload);
}

auto derived_messages(const options &opts) -> u64 {
  /* Total work is held roughly constant across producer counts. */
  u64 total = 0;
  if (opts.payload <= kSmallPayloadMax) {
    total = kSmallPayloadTotal;
  } else if (opts.payload <= kMediumPayloadMax) {
    total = kMediumPayloadTotal;
  } else {
    total = kLargePayloadTotal;
  }
  const u64 per = total / std::max<std::uint32_t>(1, opts.producers);
  return std::max<u64>(1, per);
}

/* Derived throughput products, validated before any allocation or worker
 * launch.  `messages` is P * messages_per_producer and `bytes` is that count
 * times the payload. */
struct throughput_geometry {
  u64 messages;
  u64 bytes;
};

auto throughput_work(const options &opts, throughput_geometry *work) -> bool {
  u64 total = 0;
  if (!mpmc_bench::checked_mul_u64(opts.producers, opts.messages_per_producer,
                                   &total)) {
    return false;
  }
  u64 total_bytes = 0;
  if (!mpmc_bench::checked_mul_u64(total, opts.payload, &total_bytes)) {
    return false;
  }
  work->messages = total;
  work->bytes = total_bytes;
  return true;
}

/* Derived latency products, validated before allocation or launch.
 * `total_batches` is warmup + measured, `round_trips` is that times the batch
 * size, and `bytes` is the round-trip count times the payload. */
struct latency_geometry {
  u64 total_batches;
  u64 round_trips;
  u64 bytes;
};

auto latency_work(const options &opts, latency_geometry *work) -> bool {
  u64 batches_total = 0;
  if (!mpmc_bench::checked_add_u64(opts.warmup_batches, opts.batches,
                                   &batches_total)) {
    return false;
  }
  u64 trips = 0;
  if (!mpmc_bench::checked_mul_u64(batches_total, opts.batch, &trips)) {
    return false;
  }
  u64 total_bytes = 0;
  if (!mpmc_bench::checked_mul_u64(trips, opts.payload, &total_bytes)) {
    return false;
  }
  work->total_batches = batches_total;
  work->round_trips = trips;
  work->bytes = total_bytes;
  return true;
}

/* Verification bitmap size for the producer identity space.  The padded bit
 * count and its byte rounding are both checked; `total_bits` is the exact
 * producer product even when no bitmap is allocated for a control-plane run. */
auto bitmap_work(const options &opts, u64 *total_bits,
                 std::size_t *bytes) -> bool {
  const u64 per_producer =
      opts.per_producer != 0 ? opts.per_producer : opts.messages_per_producer;
  u64 bits = 0;
  if (!mpmc_bench::checked_mul_u64(opts.producers, per_producer, &bits)) {
    return false;
  }
  *total_bits = bits;
  if (opts.payload == 0) {
    *bytes = 0;
    return true;
  }
  return mpmc_bench::bitmap_bytes_for(bits, bytes);
}

auto ensure_dir(const std::string &path) -> bool {
  if (path.empty()) {
    return false;
  }
  if (::mkdir(path.c_str(), kPrivateDirMode) == 0 || errno == EEXIST) {
    return true;
  }
  return false;
}

struct channel_geometry {
  u64 slots;
  u64 slot_size;
};

auto connect_channel(const std::string &name,
                     const channel_geometry &geometry) -> mpmc_shm * {
  mpmc_shm_config config;
  std::memset(&config, 0, sizeof(config));
  config.size = static_cast<std::uint32_t>(sizeof(config));
  config.peers = MPMC_SHM_PEERS_SAME_UID;
  config.slots = geometry.slots;
  config.slot_size = geometry.slot_size;
  mpmc_shm_status error = MPMC_SHM_OK;
  mpmc_shm *channel = mpmc_shm_connect(name.c_str(), &config, &error);
  if (channel == nullptr) {
    (void)std::fprintf(stderr, "shm_bench: connect(%s) failed: %s\n",
                       name.c_str(), mpmc_shm_strerror(error));
  }
  return channel;
}

void remove_channel(const std::string &name) {
  mpmc_shm_status error = MPMC_SHM_OK;
  const mpmc_shm_status status = mpmc_shm_remove(name.c_str(), &error);
  (void)status;
}

void fill_scratch(const options &opts,
                  const mpmc_bench::message_identity &identity,
                  std::uint8_t *data) {
  if (opts.verify == "full") {
    mpmc_bench::fill_message(data, opts.payload, identity);
  } else {
    mpmc_bench::fill_header(data, identity);
  }
}

auto send_with_retry(mpmc_shm *channel, const options &opts,
                     const mpmc_bench::message_identity &identity,
                     std::vector<std::uint8_t> *scratch) -> bool {
  const u64 len = opts.payload;
  if (len != 0) {
    fill_scratch(opts, identity, scratch->data());
  }
  u64 spins = 0;
  for (;;) {
    const mpmc_shm_status status =
        mpmc_shm_send(channel, len == 0 ? nullptr : scratch->data(), len);
    if (status == MPMC_SHM_OK) {
      return true;
    }
    if (status != MPMC_SHM_NO_BUFFER) {
      (void)std::fprintf(stderr, "shm_bench: send failed: %s\n",
                         mpmc_shm_strerror(status));
      return false;
    }
    mpmc_bench::spin_pause();
    if ((++spins & kSendSpinYieldMask) == 0) {
      sched_yield();
    }
  }
}

auto publish_reserved(mpmc_shm *channel, const options &opts,
                      const mpmc_bench::message_identity &identity,
                      void *buffer, u64 capacity,
                      mpmc_shm_ticket *ticket) -> bool {
  const u64 len = opts.payload;
  if (len > capacity || buffer == nullptr) {
    (void)std::fprintf(stderr, "shm_bench: reservation too small\n");
    return false;
  }
  if (len != 0) {
    fill_scratch(opts, identity, static_cast<std::uint8_t *>(buffer));
  }
  const mpmc_shm_status published = mpmc_shm_publish(channel, ticket, len);
  if (published != MPMC_SHM_OK) {
    (void)std::fprintf(stderr, "shm_bench: publish failed: %s\n",
                       mpmc_shm_strerror(published));
    return false;
  }
  return true;
}

auto send_reserved(mpmc_shm *channel, const options &opts,
                   const mpmc_bench::message_identity &identity,
                   std::vector<std::uint8_t> *scratch) -> bool {
  (void)scratch;
  u64 spins = 0;
  for (;;) {
    void *buffer = nullptr;
    u64 capacity = 0;
    mpmc_shm_ticket ticket;
    std::memset(&ticket, 0, sizeof(ticket));
    const mpmc_shm_status status =
        mpmc_shm_try_reserve(channel, &buffer, &capacity, &ticket);
    if (status == MPMC_SHM_OK) {
      return publish_reserved(channel, opts, identity, buffer, capacity,
                              &ticket);
    }
    if (status != MPMC_SHM_NO_BUFFER) {
      (void)std::fprintf(stderr, "shm_bench: reserve failed: %s\n",
                         mpmc_shm_strerror(status));
      return false;
    }
    mpmc_bench::spin_pause();
    if ((++spins & kSendSpinYieldMask) == 0) {
      sched_yield();
    }
  }
}

/* Send one message through the configured API.  Returns false on a fatal
 * status; NO_BUFFER is retried with a pause/yield loop. */
auto send_one(mpmc_shm *channel, const options &opts,
              const mpmc_bench::message_identity &identity,
              std::vector<std::uint8_t> *scratch) -> bool {
  if (opts.api == "send") {
    return send_with_retry(channel, opts, identity, scratch);
  }
  return send_reserved(channel, opts, identity, scratch);
}

/* Receive one message, verifying every payload byte.  The caller decides
 * what to do with the message; release is handled here. */
enum class recv_result : std::uint8_t { ok, timeout, error };

auto verify_received(const options &opts, u64 expected_len,
                     const mpmc_shm_message &message, std::uint32_t *producer,
                     u64 *sequence) -> bool {
  if (message.len != expected_len) {
    return false;
  }
  if (expected_len == 0) {
    return true;
  }
  mpmc_bench::message_header header{};
  if (!mpmc_bench::read_message_header(message.data, message.len, &header)) {
    return false;
  }
  if (opts.verify == "full" &&
      !mpmc_bench::verify_message(message.data, message.len,
                                  {header.producer, header.sequence})) {
    return false;
  }
  *producer = header.producer;
  *sequence = header.sequence;
  return true;
}

auto recv_one(mpmc_shm *channel, const options &opts, u64 expected_len,
              std::uint32_t *producer, u64 *sequence,
              u64 timeout_ns) -> recv_result {
  const u64 deadline = mpmc_bench::now_nanos() + timeout_ns;
  u64 spins = 0;
  for (;;) {
    mpmc_shm_message message;
    std::memset(&message, 0, sizeof(message));
    const mpmc_shm_status status = mpmc_shm_try_recv(channel, &message);
    if (status == MPMC_SHM_OK) {
      const bool succeeded =
          verify_received(opts, expected_len, message, producer, sequence);
      const mpmc_shm_status released = mpmc_shm_release(channel, &message);
      if (!succeeded) {
        (void)std::fprintf(stderr, "shm_bench: payload verification failed\n");
        return recv_result::error;
      }
      if (released != MPMC_SHM_OK) {
        (void)std::fprintf(stderr, "shm_bench: release failed: %s\n",
                           mpmc_shm_strerror(released));
        return recv_result::error;
      }
      return recv_result::ok;
    }
    if (status != MPMC_SHM_EMPTY) {
      (void)std::fprintf(stderr, "shm_bench: recv failed: %s\n",
                         mpmc_shm_strerror(status));
      return recv_result::error;
    }
    mpmc_bench::spin_pause();
    if ((++spins & kRecvSpinYieldMask) == 0) {
      if (mpmc_bench::now_nanos() >= deadline) {
        return recv_result::timeout;
      }
      sched_yield();
    }
  }
}

/* ------------------------------------------------------------------ */
/* Worker roles.                                                       */

auto placement_text(const options &opts, int core) -> std::string {
  return mpmc_bench::apply_placement(opts.pin, core) +
         " core=" + std::to_string(core);
}

/* Compute `core_base + offset` without signed overflow.  The caller must
 * report a placement error rather than silently pinning another core.  A null
 * `core` checks the range without computing a destination. */
auto placement_core(const options &opts, std::uint64_t offset,
                    int *core) -> bool {
  if (opts.core_base < 0) {
    return false;
  }
  const auto base = static_cast<std::uint64_t>(opts.core_base);
  if (offset > static_cast<std::uint64_t>(INT_MAX) - base) {
    return false;
  }
  if (core != nullptr) {
    *core = static_cast<int>(base + offset);
  }
  return true;
}

auto report_placement_error(const options &opts, std::uint64_t offset) -> int {
  (void)std::fprintf(stderr, "shm_bench: core placement %d + %llu exceeds %d\n",
                     opts.core_base, static_cast<unsigned long long>(offset),
                     INT_MAX);
  return kPlacementExit;
}

auto worker_ready() -> bool {
  const std::uint8_t ready = 1;
  std::uint8_t start_flag = 0;
  return mpmc_bench::write_all(3, &ready, 1) &&
         mpmc_bench::read_all(4, &start_flag, 1);
}

auto worker_producer(const options &opts) -> int {
  int core = 0;
  if (!placement_core(opts, opts.index, &core)) {
    return report_placement_error(opts, opts.index);
  }
  mpmc_shm *channel =
      connect_channel(opts.channel, {opts.slots, opts.slot_size});
  if (channel == nullptr) {
    return 3;
  }
  const std::string placement = placement_text(opts, core);
  (void)std::fprintf(stderr, "worker producer %u: %s\n", opts.index,
                     placement.c_str());
  (void)mpmc_bench::pattern_for(opts.payload);

  std::vector<std::uint8_t> scratch(
      static_cast<std::size_t>(std::max<u64>(opts.payload, 1)));
  const std::uint8_t ready = 1;
  std::uint8_t start_flag = 0;
  if (!mpmc_bench::write_all(3, &ready, 1) ||
      !mpmc_bench::read_all(4, &start_flag, 1)) {
    mpmc_shm_close(channel);
    return 4;
  }
  for (u64 sequence = 0; sequence < opts.messages_per_producer; ++sequence) {
    if (!send_one(channel, opts, {opts.index, sequence}, &scratch)) {
      mpmc_shm_close(channel);
      return kProducerSendExit;
    }
  }
  mpmc_shm_close(channel);
  return 0;
}

struct consumer_file_header {
  std::uint32_t magic;
  std::uint32_t producers;
  u64 per_producer;
  u64 count;
  u64 duplicates;
  u64 errors;
  double end_time;
};

struct message_counts {
  u64 duplicates = 0;
  u64 errors = 0;
};

void account_message(const options &opts, std::vector<std::uint8_t> *bitmap,
                     std::vector<u64> *counts, std::uint32_t producer,
                     u64 sequence, message_counts *tally) {
  if (opts.payload == 0) {
    return;
  }
  if (producer >= opts.producers || sequence >= opts.per_producer) {
    ++tally->errors;
    return;
  }
  const u64 bit = static_cast<u64>(producer) * opts.per_producer + sequence;
  const auto mask = static_cast<std::uint8_t>(1U << (bit & 7U));
  if (((*bitmap)[bit >> 3U] & mask) != 0) {
    ++tally->duplicates;
  } else {
    (*bitmap)[bit >> 3U] |= mask;
  }
  ++(*counts)[producer];
}

auto write_consumer_bitmap(const options &opts,
                           const consumer_file_header &header,
                           const std::vector<u64> &counts,
                           const std::vector<std::uint8_t> &bitmap) -> bool {
  gsl::owner<FILE *> file = std::fopen(opts.bitmap.c_str(), "wb");
  if (file == nullptr) {
    (void)std::fprintf(stderr, "shm_bench: cannot write bitmap %s: %s\n",
                       opts.bitmap.c_str(),
                       mpmc_bench::error_text(errno).c_str());
    return false;
  }
  bool write_ok =
      std::fwrite(&header, sizeof(header), 1, file) == 1 &&
      write_binary(file, counts.data(), counts.size() * sizeof(u64), true) &&
      write_binary(file, bitmap.data(), bitmap.size(), true);
  if (std::ferror(file) != 0) {
    write_ok = false;
  }
  if (std::fclose(file) != 0) {
    write_ok = false;
  }
  if (!write_ok) {
    (void)std::fprintf(stderr, "shm_bench: failed to write bitmap %s\n",
                       opts.bitmap.c_str());
  }
  return write_ok;
}

auto worker_consumer(const options &opts) -> int {
  int core = 0;
  if (!placement_core(opts, opts.index, &core)) {
    return report_placement_error(opts, opts.index);
  }
  mpmc_shm *channel =
      connect_channel(opts.channel, {opts.slots, opts.slot_size});
  if (channel == nullptr) {
    return 3;
  }
  const std::string placement = placement_text(opts, core);
  (void)std::fprintf(stderr, "worker consumer %u: %s\n", opts.index,
                     placement.c_str());
  (void)mpmc_bench::pattern_for(opts.payload);

  std::size_t bitmap_bytes = 0;
  u64 total_bits = 0;
  if (!bitmap_work(opts, &total_bits, &bitmap_bytes)) {
    (void)std::fprintf(stderr, "shm_bench: bitmap size overflows\n");
    mpmc_shm_close(channel);
    return 2;
  }
  (void)total_bits;
  std::vector<std::uint8_t> bitmap(bitmap_bytes, 0);
  std::vector<u64> counts(opts.producers, 0);
  u64 received = 0;
  message_counts tally;

  if (!worker_ready()) {
    mpmc_shm_close(channel);
    return 4;
  }

  constexpr u64 kTimeoutNs = 600ULL * 1000000000ULL;
  while (received < opts.quota) {
    std::uint32_t producer = 0;
    u64 sequence = 0;
    const recv_result result =
        recv_one(channel, opts, opts.payload, &producer, &sequence, kTimeoutNs);
    if (result != recv_result::ok) {
      ++tally.errors;
      break;
    }
    ++received;
    account_message(opts, &bitmap, &counts, producer, sequence, &tally);
  }
  const double end_time = mpmc_bench::now_seconds();

  if (!opts.bitmap.empty()) {
    consumer_file_header header{};
    header.magic = kConsumerFileMagic;
    header.producers = opts.producers;
    header.per_producer = opts.per_producer;
    header.count = received;
    header.duplicates = tally.duplicates;
    header.errors = tally.errors;
    header.end_time = end_time;
    if (!write_consumer_bitmap(opts, header, counts, bitmap)) {
      mpmc_shm_close(channel);
      return kConsumerWriteExit;
    }
  }
  mpmc_shm_close(channel);
  return (tally.errors == 0 && tally.duplicates == 0) ? 0
                                                      : kConsumerMismatchExit;
}

/* Batched ping-pong.  Two channels: request and acknowledgement. */
struct ping_state {
  mpmc_shm *request = nullptr;
  mpmc_shm *ack = nullptr;
  std::vector<std::uint8_t> scratch;
  std::vector<double> samples;
  u64 sequence = 0;
  double measured_start = 0.0;
};

auto ping_batch(const options &opts, u64 batch_index,
                ping_state *state) -> bool {
  const bool measured = batch_index >= opts.warmup_batches;
  const double batch_start = measured ? mpmc_bench::now_seconds() : 0.0;
  if (measured && state->measured_start == 0.0) {
    state->measured_start = batch_start;
  }
  const u64 base_sequence = state->sequence;
  for (u64 i = 0; i < opts.batch; ++i) {
    if (!send_one(state->request, opts, {0, state->sequence},
                  &state->scratch)) {
      return false;
    }
    ++state->sequence;
  }
  for (u64 i = 0; i < opts.batch; ++i) {
    std::uint32_t producer = 0;
    u64 received_sequence = 0;
    const recv_result result =
        recv_one(state->ack, opts, opts.payload, &producer, &received_sequence,
                 600ULL * 1000000000ULL);
    const bool header_ok =
        opts.payload == 0 ||
        (producer == 1 && received_sequence == base_sequence + i);
    if (result != recv_result::ok || !header_ok) {
      const auto expected = static_cast<std::uint64_t>(base_sequence + i);
      const auto got = static_cast<std::uint64_t>(received_sequence);
      (void)std::fprintf(
          stderr, "shm_bench: ack mismatch at %" PRIu64 " (got %" PRIu64 ")\n",
          expected, got);
      return false;
    }
  }
  if (measured) {
    const double batch_end = mpmc_bench::now_seconds();
    if (opts.batch != 0) {
      state->samples.push_back(
          (batch_end - batch_start) * kNanosecondsPerSecond /
          (kLatencyFactor * static_cast<double>(opts.batch)));
    }
  }
  return true;
}

auto run_ping_batches(const options &opts, const latency_geometry &work,
                      ping_state *state) -> bool {
  for (u64 batch_index = 0; batch_index < work.total_batches; ++batch_index) {
    if (!ping_batch(opts, batch_index, state)) {
      return false;
    }
  }
  return true;
}

auto worker_ping(const options &opts) -> int {
  latency_geometry work{};
  if (!latency_work(opts, &work)) {
    (void)std::fprintf(stderr, "shm_bench: latency work overflows\n");
    return 2;
  }
  mpmc_shm *request =
      connect_channel(opts.channel, {opts.slots, opts.slot_size});
  mpmc_shm *ack =
      connect_channel(opts.ack_channel, {opts.slots, opts.slot_size});
  if (request == nullptr || ack == nullptr) {
    if (request != nullptr) {
      mpmc_shm_close(request);
    }
    if (ack != nullptr) {
      mpmc_shm_close(ack);
    }
    return 3;
  }
  const std::string placement = placement_text(opts, opts.core_base);
  (void)std::fprintf(stderr, "worker ping: %s\n", placement.c_str());
  (void)mpmc_bench::pattern_for(opts.payload);

  ping_state state;
  state.request = request;
  state.ack = ack;
  state.scratch.assign(static_cast<std::size_t>(std::max<u64>(opts.payload, 1)),
                       0);
  state.samples.reserve(static_cast<std::size_t>(opts.batches));

  if (!worker_ready()) {
    mpmc_shm_close(request);
    mpmc_shm_close(ack);
    return 4;
  }

  bool failed = !run_ping_batches(opts, work, &state);
  const double measured_end = mpmc_bench::now_seconds();

  if (!failed && !opts.result.empty()) {
    const latency_shape shape{opts.batch, opts.batches, opts.warmup_batches};
    if (!write_latency_evidence(opts.result, shape,
                                measured_end - state.measured_start,
                                state.samples)) {
      failed = true;
    }
  }
  mpmc_shm_close(request);
  mpmc_shm_close(ack);
  return failed ? kConsumerMismatchExit : 0;
}

auto worker_pong(const options &opts) -> int {
  latency_geometry work{};
  if (!latency_work(opts, &work)) {
    (void)std::fprintf(stderr, "shm_bench: latency work overflows\n");
    return 2;
  }
  int core = 0;
  if (!placement_core(opts, 1, &core)) {
    return report_placement_error(opts, 1);
  }
  mpmc_shm *request =
      connect_channel(opts.channel, {opts.slots, opts.slot_size});
  mpmc_shm *ack =
      connect_channel(opts.ack_channel, {opts.slots, opts.slot_size});
  if (request == nullptr || ack == nullptr) {
    if (request != nullptr) {
      mpmc_shm_close(request);
    }
    if (ack != nullptr) {
      mpmc_shm_close(ack);
    }
    return 3;
  }
  const std::string placement = placement_text(opts, core);
  (void)std::fprintf(stderr, "worker pong: %s\n", placement.c_str());
  (void)mpmc_bench::pattern_for(opts.payload);

  std::vector<std::uint8_t> scratch(
      static_cast<std::size_t>(std::max<u64>(opts.payload, 1)));
  const std::uint8_t ready = 1;
  std::uint8_t start_flag = 0;
  if (!mpmc_bench::write_all(3, &ready, 1) ||
      !mpmc_bench::read_all(4, &start_flag, 1)) {
    mpmc_shm_close(request);
    mpmc_shm_close(ack);
    return 4;
  }

  constexpr u64 kTimeoutNs = 600ULL * 1000000000ULL;
  for (u64 expected = 0; expected < work.round_trips; ++expected) {
    std::uint32_t producer = 0;
    u64 sequence = 0;
    const recv_result result =
        recv_one(request, opts, opts.payload, &producer, &sequence, kTimeoutNs);
    const bool header_ok =
        opts.payload == 0 || (producer == 0 && sequence == expected);
    if (result != recv_result::ok || !header_ok) {
      (void)std::fprintf(stderr, "shm_bench: request mismatch at %llu\n",
                         static_cast<unsigned long long>(expected));
      mpmc_shm_close(request);
      mpmc_shm_close(ack);
      return kConsumerMismatchExit;
    }
    if (!send_one(ack, opts, {1, sequence}, &scratch)) {
      mpmc_shm_close(request);
      mpmc_shm_close(ack);
      return kPongSendExit;
    }
  }
  mpmc_shm_close(request);
  mpmc_shm_close(ack);
  return 0;
}

/* ------------------------------------------------------------------ */
/* Process spawning.                                                   */

auto self_path() -> std::string {
  std::array<char, kPathBufferBytes> buffer{};
#if defined(__APPLE__)
  std::uint32_t size = buffer.size();
  if (_NSGetExecutablePath(buffer.data(), &size) == 0) {
    // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <limits.h> to PATH_MAX
    std::array<char, PATH_MAX> resolved{};
    // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <stdlib.h> to realpath
    if (realpath(buffer.data(), resolved.data()) != nullptr) {
      return {resolved.data()};
    }
    return {buffer.data()};
  }
  return {};
#elif defined(__linux__)
  const ssize_t length =
      ::readlink("/proc/self/exe", buffer.data(), buffer.size() - 1);
  if (length > 0) {
    buffer[length] = '\0';
    return std::string(buffer.data());
  }
  return std::string();
#else
  return std::string();
#endif
}

void set_cloexec(int descriptor) {
  // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <fcntl.h> to fcntl/F_GETFD
  const int flags = fcntl(descriptor, F_GETFD);
  if (flags >= 0) {
    // NOLINTBEGIN(misc-include-cleaner): macOS SDK header model does not map <fcntl.h> to fcntl/F_SETFD/FD_CLOEXEC
    fcntl(descriptor, F_SETFD,
          static_cast<unsigned>(flags) | static_cast<unsigned>(FD_CLOEXEC));
    // NOLINTEND(misc-include-cleaner)
  }
}

auto spawn_worker(const std::string &self,
                  const std::vector<std::string> &worker_args) -> child_handle {
  std::array<int, 2> ready_pipe = {-1, -1};
  std::array<int, 2> start_pipe = {-1, -1};
  if (pipe(ready_pipe.data()) != 0 || pipe(start_pipe.data()) != 0) {
    die("pipe failed: %s", mpmc_bench::error_text(errno).c_str());
  }
  set_cloexec(ready_pipe[0]);
  set_cloexec(ready_pipe[1]);
  set_cloexec(start_pipe[0]);
  set_cloexec(start_pipe[1]);

  std::vector<std::string> arguments;
  arguments.push_back(self);
  arguments.emplace_back("--worker=1");
  for (const std::string &argument : worker_args) {
    arguments.push_back(argument);
  }
  std::vector<char *> argv;
  argv.reserve(arguments.size() + 1);
  for (std::string &argument : arguments) {
    argv.push_back(argument.data());
  }
  argv.push_back(nullptr);

  const pid_t pid = fork();
  if (pid < 0) {
    die("fork failed: %s", mpmc_bench::error_text(errno).c_str());
  }
  if (pid == 0) {
    /* Keep only the ready write end and the start read end, remapped to 3
     * and 4 so the worker CLI is stable.  Close in an order that cannot
     * discard a descriptor that was just remapped. */
    close(ready_pipe[0]);
    close(start_pipe[1]);
    if (ready_pipe[1] != 3) {
      if (dup2(ready_pipe[1], 3) < 0) {
        _exit(kChildDupExit);
      }
      close(ready_pipe[1]);
    }
    if (start_pipe[0] != 4) {
      if (dup2(start_pipe[0], 4) < 0) {
        _exit(kChildDupExit);
      }
      close(start_pipe[0]);
    }
    /* dup2 leaves the close-on-exec flag alone when old and new are equal. */
    fcntl(3, F_SETFD, 0);
    fcntl(4, F_SETFD, 0);
    execv(self.c_str(), argv.data());
    _exit(kChildExecExit);
  }
  close(ready_pipe[1]);
  close(start_pipe[0]);
  child_handle handle;
  handle.pid = pid;
  handle.ready_fd = ready_pipe[0];
  handle.start_fd = start_pipe[1];
  return handle;
}

auto read_byte_with_timeout(int descriptor, std::uint8_t *byte,
                            int timeout_ms) -> bool {
  // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <poll.h> to pollfd
  struct pollfd poller {};
  poller.fd = descriptor;
  // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <poll.h> to POLLIN
  poller.events = POLLIN;
  poller.revents = 0;
  for (;;) {
    // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <poll.h> to poll
    const int ready = poll(&poller, 1, timeout_ms);
    if (ready < 0) {
      if (errno == EINTR) {
        continue;
      }
      (void)std::fprintf(stderr, "shm_bench: poll fd %d failed: %s\n",
                         descriptor, mpmc_bench::error_text(errno).c_str());
      return false;
    }
    if (ready == 0) {
      (void)std::fprintf(stderr, "shm_bench: poll fd %d timed out\n",
                         descriptor);
      return false;
    }
    // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <sys/types.h> to ssize_t
    const ssize_t got = read(descriptor, byte, 1);
    if (got < 0 && errno == EINTR) {
      continue;
    }
    if (got != 1) {
      (void)std::fprintf(
          stderr, "shm_bench: ready read fd %d got %zd revents 0x%x errno %s\n",
          descriptor, got, static_cast<unsigned>(poller.revents),
          mpmc_bench::error_text(errno).c_str());
      return false;
    }
    return true;
  }
}

struct wait_outcome {
  bool all_zero = true;
  int first_bad = 0;
};

void reap_children(std::vector<child_handle> *children,
                   std::vector<bool> *reaped, std::size_t *remaining,
                   wait_outcome *outcome) {
  for (std::size_t i = 0; i < children->size(); ++i) {
    if ((*reaped)[i]) {
      continue;
    }
    int status = 0;
    const pid_t result = waitpid((*children)[i].pid, &status, WNOHANG);
    if (result == (*children)[i].pid) {
      (*reaped)[i] = true;
      --*remaining;
      const bool zero = WIFEXITED(status) && WEXITSTATUS(status) == 0;
      if (!zero) {
        outcome->all_zero = false;
        if (outcome->first_bad == 0) {
          outcome->first_bad = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
        }
      }
    }
  }
}

void kill_remaining(std::vector<child_handle> *children,
                    const std::vector<bool> &reaped, wait_outcome *outcome) {
  for (std::size_t i = 0; i < children->size(); ++i) {
    if (!reaped[i]) {
      // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <signal.h> to SIGKILL
      kill((*children)[i].pid, SIGKILL);
      waitpid((*children)[i].pid, nullptr, 0);
    }
  }
  outcome->all_zero = false;
  outcome->first_bad = -2; /* timeout */
}

void close_child_fds(std::vector<child_handle> *children) {
  for (const child_handle &child : *children) {
    if (child.ready_fd >= 0) {
      close(child.ready_fd);
    }
    if (child.start_fd >= 0) {
      close(child.start_fd);
    }
  }
}

auto wait_children(std::vector<child_handle> *children,
                   int timeout_ms) -> wait_outcome {
  wait_outcome outcome;
  std::vector<bool> reaped(children->size(), false);
  std::size_t remaining = children->size();
  const u64 deadline =
      mpmc_bench::now_nanos() + static_cast<u64>(timeout_ms) * 1000000ULL;
  while (remaining != 0) {
    reap_children(children, &reaped, &remaining, &outcome);
    if (remaining == 0) {
      break;
    }
    if (mpmc_bench::now_nanos() >= deadline) {
      kill_remaining(children, reaped, &outcome);
      break;
    }
    std::this_thread::sleep_for(std::chrono::microseconds(kReapSleepUs));
  }
  close_child_fds(children);
  return outcome;
}

/* ------------------------------------------------------------------ */
/* Statistics.                                                         */

auto median(std::vector<double> values) -> double {
  if (values.empty()) {
    return 0.0;
  }
  std::sort(values.begin(), values.end());
  const std::size_t middle = values.size() / 2;
  if (values.size() % 2 == 0) {
    return kMedianFactor * (values[middle - 1] + values[middle]);
  }
  return values[middle];
}

/* ------------------------------------------------------------------ */
/* Orchestration.                                                      */

struct bitmap_aggregate {
  bool ok = false;
  u64 count = 0;
  u64 duplicates = 0;
  u64 errors = 0;
  double end_time = 0.0;
  std::string error;
};

auto read_bitmap_file(const options &opts, std::uint32_t rep,
                      std::uint32_t consumer_index,
                      std::vector<std::uint8_t> *combined,
                      std::vector<u64> *totals,
                      consumer_file_header *header_out) -> std::string {
  std::array<char, kBitmapPathBytes> path{};
  (void)std::snprintf(path.data(), path.size(), "%s/rep%u.c%u.bin",
                      opts.work_dir.c_str(), rep, consumer_index);
  gsl::owner<FILE *> file = std::fopen(path.data(), "rb");
  if (file == nullptr) {
    return "missing consumer bitmap";
  }
  consumer_file_header header{};
  if (std::fread(&header, sizeof(header), 1, file) != 1 ||
      header.magic != kConsumerFileMagic) {
    (void)std::fclose(file);
    return "bad consumer bitmap header";
  }
  std::vector<u64> counts(opts.producers, 0);
  if (opts.producers != 0 && std::fread(counts.data(), sizeof(u64),
                                        counts.size(), file) != counts.size()) {
    (void)std::fclose(file);
    return "truncated consumer counts";
  }
  if (!combined->empty()) {
    std::vector<std::uint8_t> local(combined->size(), 0);
    if (std::fread(local.data(), 1, local.size(), file) != local.size()) {
      (void)std::fclose(file);
      return "truncated consumer bitmap";
    }
    for (std::size_t i = 0; i < combined->size(); ++i) {
      (*combined)[i] |= local[i];
    }
  }
  (void)std::fclose(file);
  *header_out = header;
  for (std::uint32_t producer_index = 0; producer_index < opts.producers;
       ++producer_index) {
    (*totals)[producer_index] += counts[producer_index];
  }
  return {};
}

auto check_bitmap_totals(const options &opts, u64 total_bits,
                         const bitmap_aggregate &aggregate,
                         const std::vector<u64> &totals) -> std::string {
  if (aggregate.count != total_bits) {
    return "consumer count mismatch";
  }
  for (std::uint32_t producer_index = 0; producer_index < opts.producers;
       ++producer_index) {
    if (opts.payload == 0) {
      break; /* no per-message producer identity without a payload */
    }
    if (totals[producer_index] != opts.messages_per_producer) {
      return "per-producer count mismatch";
    }
  }
  return {};
}

auto check_bitmap_coverage(const options &opts, u64 total_bits,
                           const std::vector<std::uint8_t> &combined)
    -> std::string {
  if (opts.payload == 0) {
    return {};
  }
  for (std::size_t i = 0; i < combined.size(); ++i) {
    const std::uint8_t expected =
        (i + 1 == combined.size() && total_bits % 8 != 0)
            ? static_cast<std::uint8_t>((1U << (total_bits % 8)) - 1U)
            : 0xffU;
    if ((combined[i] & expected) != expected) {
      return "lost sequence in bitmap";
    }
  }
  return {};
}

auto read_bitmaps(const options &opts, std::uint32_t rep) -> bitmap_aggregate {
  bitmap_aggregate aggregate;
  aggregate.ok = true;
  std::size_t bitmap_bytes = 0;
  u64 total_bits = 0;
  if (!bitmap_work(opts, &total_bits, &bitmap_bytes)) {
    aggregate.ok = false;
    aggregate.error = "consumer bitmap size overflows";
    return aggregate;
  }
  std::vector<std::uint8_t> combined(bitmap_bytes, 0);
  std::vector<u64> totals(opts.producers, 0);

  for (std::uint32_t consumer_index = 0; consumer_index < opts.consumers;
       ++consumer_index) {
    consumer_file_header header{};
    const std::string error = read_bitmap_file(opts, rep, consumer_index,
                                               &combined, &totals, &header);
    if (!error.empty()) {
      aggregate.ok = false;
      aggregate.error = error;
      break;
    }
    aggregate.count += header.count;
    aggregate.duplicates += header.duplicates;
    aggregate.errors += header.errors;
    if (header.end_time > aggregate.end_time) {
      aggregate.end_time = header.end_time;
    }
  }
  if (!aggregate.ok) {
    return aggregate;
  }
  std::string error = check_bitmap_totals(opts, total_bits, aggregate, totals);
  if (!error.empty()) {
    aggregate.ok = false;
    aggregate.error = error;
    return aggregate;
  }
  error = check_bitmap_coverage(opts, total_bits, combined);
  if (!error.empty()) {
    aggregate.ok = false;
    aggregate.error = error;
    return aggregate;
  }
  aggregate.ok = true;
  return aggregate;
}

auto wait_workers_ready(std::vector<child_handle> *children) -> bool {
  bool all_ready = true;
  for (const child_handle &child : *children) {
    std::uint8_t byte = 0;
    if (!read_byte_with_timeout(child.ready_fd, &byte, kReadyTimeoutMs) ||
        byte != 1) {
      (void)std::fprintf(stderr, "shm_bench: worker not ready\n");
      all_ready = false;
      break;
    }
  }
  return all_ready;
}

void signal_workers(std::vector<child_handle> *children, bool *all_ready) {
  if (*all_ready) {
    const std::uint8_t start_flag = 1;
    for (const child_handle &child : *children) {
      if (!mpmc_bench::write_all(child.start_fd, &start_flag, 1)) {
        *all_ready = false;
      }
    }
  }
  for (child_handle &child : *children) {
    if (child.start_fd >= 0) {
      close(child.start_fd);
      child.start_fd = -1;
    }
  }
}

auto run_throughput_once(const std::string &self, const options &opts,
                         std::uint32_t rep, bool warmup,
                         u64 run_name_tag) -> run_result {
  run_result result;
  result.warmup = warmup;
  throughput_geometry work{};
  if (!throughput_work(opts, &work)) {
    result.error = "producer count or byte product overflows";
    return result;
  }
  result.messages = work.messages;
  result.bytes = work.bytes;

  const std::string name = "mpb" + base36(run_name_tag);
  remove_channel(name);

  std::vector<child_handle> children;
  children.reserve(static_cast<std::size_t>(opts.producers) + opts.consumers);
  for (std::uint32_t producer_index = 0; producer_index < opts.producers;
       ++producer_index) {
    std::vector<std::string> args;
    args.emplace_back("--role=producer");
    args.push_back("--channel=" + name);
    args.push_back("--payload=" + std::to_string(opts.payload));
    args.push_back("--messages=" + std::to_string(opts.messages_per_producer));
    args.push_back("--slots=" + std::to_string(opts.slots));
    args.push_back("--slot-size=" + std::to_string(opts.slot_size));
    args.push_back("--api=" + opts.api);
    args.push_back("--verify=" + opts.verify);
    args.push_back("--pin=" + std::string(opts.pin ? "1" : "0"));
    args.push_back("--core-base=" + std::to_string(opts.core_base));
    args.push_back("--index=" + std::to_string(producer_index));
    children.push_back(spawn_worker(self, args));
  }
  const u64 total_quota = work.messages;
  for (std::uint32_t consumer_index = 0; consumer_index < opts.consumers;
       ++consumer_index) {
    const u64 quota = total_quota / opts.consumers +
                      (consumer_index < total_quota % opts.consumers ? 1 : 0);
    std::array<char, kBitmapPathBytes> bitmap{};
    (void)std::snprintf(bitmap.data(), bitmap.size(), "%s/rep%u.c%u.bin",
                        opts.work_dir.c_str(), rep, consumer_index);
    std::vector<std::string> args;
    args.emplace_back("--role=consumer");
    args.push_back("--channel=" + name);
    args.push_back("--payload=" + std::to_string(opts.payload));
    args.push_back("--quota=" + std::to_string(quota));
    args.push_back("--messages=" + std::to_string(opts.messages_per_producer));
    args.push_back("--per-producer=" +
                   std::to_string(opts.messages_per_producer));
    args.push_back("--producers=" + std::to_string(opts.producers));
    args.push_back("--bitmap=" + std::string(bitmap.data()));
    args.push_back("--slots=" + std::to_string(opts.slots));
    args.push_back("--slot-size=" + std::to_string(opts.slot_size));
    args.push_back("--api=" + opts.api);
    args.push_back("--verify=" + opts.verify);
    args.push_back("--pin=" + std::string(opts.pin ? "1" : "0"));
    args.push_back("--core-base=" + std::to_string(opts.core_base));
    args.push_back("--index=" +
                   std::to_string((opts.producers + consumer_index) %
                                  kConsumerIndexModulus));
    children.push_back(spawn_worker(self, args));
  }

  bool all_ready = wait_workers_ready(&children);
  const double start_time = mpmc_bench::now_seconds();
  signal_workers(&children, &all_ready);
  const wait_outcome outcome = wait_children(&children, 600000);
  const double parent_end = mpmc_bench::now_seconds();

  const bitmap_aggregate aggregate = read_bitmaps(opts, rep);

  result.seconds = (aggregate.end_time > start_time)
                       ? aggregate.end_time - start_time
                       : parent_end - start_time;
  if (!all_ready) {
    result.error = "worker did not become ready";
  } else if (!outcome.all_zero) {
    result.error =
        "worker exited with status " + std::to_string(outcome.first_bad);
  } else if (!aggregate.ok) {
    result.error = aggregate.error;
  } else if (aggregate.errors != 0 || aggregate.duplicates != 0) {
    result.error = "verification errors";
  }
  result.ok = all_ready && outcome.all_zero && aggregate.ok &&
              aggregate.errors == 0 && aggregate.duplicates == 0;

  remove_channel(name);
  return result;
}

/* Read the ping worker's latency record.  Every scalar field must appear
 * exactly once, and `batch`, `batches`, and `warmup_batches` must equal the
 * values this run requested; a duplicate, unknown, truncated, or mismatched
 * record is invalid evidence rather than a last-one-wins field. */
struct latency_parse_state {
  latency_evidence evidence;
  int succeeded = 0;
  bool have_ok = false;
  bool have_seconds = false;
  bool have_batch = false;
  bool have_batches = false;
  bool have_warmup_batches = false;
};

auto consume_latency_line(latency_parse_state *state,
                          const char *line) -> bool {
  int parsed_ok = 0;
  if (parse_line_int(line, "ok ", &parsed_ok)) {
    if (state->have_ok) {
      return false;
    }
    state->succeeded = parsed_ok;
    state->have_ok = true;
    return true;
  }
  if (parse_line_double(line, "seconds ", &state->evidence.seconds)) {
    if (state->have_seconds) {
      return false;
    }
    state->have_seconds = true;
    return true;
  }
  u64 parsed = 0;
  if (parse_line_u64(line, "batch ", &parsed)) {
    if (state->have_batch) {
      return false;
    }
    state->evidence.shape.batch = parsed;
    state->have_batch = true;
    return true;
  }
  if (parse_line_u64(line, "batches ", &parsed)) {
    if (state->have_batches) {
      return false;
    }
    state->evidence.shape.batches = parsed;
    state->have_batches = true;
    return true;
  }
  if (parse_line_u64(line, "warmup_batches ", &parsed)) {
    if (state->have_warmup_batches) {
      return false;
    }
    state->evidence.shape.warmup_batches = parsed;
    state->have_warmup_batches = true;
    return true;
  }
  double sample = 0.0;
  if (parse_line_double(line, "sample ", &sample)) {
    state->evidence.samples.push_back(sample);
    return true;
  }
  /* A line the writer never emits is corrupt evidence, not a field to
   * ignore: fail the run instead of accepting a truncated record. */
  return false;
}

auto latency_samples_valid(const std::vector<double> &samples) -> bool {
  return !samples.empty() &&
         std::all_of(samples.begin(), samples.end(), [](double sample) {
           return std::isfinite(sample) && sample >= 0.0;
         });
}

auto read_latency_evidence(const std::string &path,
                           const latency_shape &expected,
                           latency_evidence *out) -> latency_evidence_status {
  gsl::owner<FILE *> file = std::fopen(path.c_str(), "rb");
  if (file == nullptr) {
    return latency_evidence_status::missing;
  }
  latency_parse_state state;
  bool malformed = false;
  std::array<char, kLatencyLineBytes> line{};
  while (std::fgets(line.data(), line.size(), file) != nullptr) {
    if (!consume_latency_line(&state, line.data())) {
      malformed = true;
      break;
    }
  }
  bool read_error = std::ferror(file) != 0;
  if (std::fclose(file) != 0) {
    read_error = true;
  }
  const latency_evidence &evidence = state.evidence;
  const bool counts_valid =
      state.have_batch && state.have_batches && evidence.shape.batch != 0 &&
      evidence.shape.batches != 0 &&
      evidence.shape.batch <= UINT64_MAX / evidence.shape.batches;
  if (read_error || malformed || !state.have_ok || !state.have_seconds ||
      !state.have_warmup_batches || !counts_valid || state.succeeded != 1 ||
      evidence.shape.batch != expected.batch ||
      evidence.shape.batches != expected.batches ||
      evidence.shape.warmup_batches != expected.warmup_batches ||
      !std::isfinite(evidence.seconds) || evidence.seconds <= 0.0 ||
      !latency_samples_valid(evidence.samples) ||
      static_cast<u64>(evidence.samples.size()) != evidence.shape.batches) {
    return latency_evidence_status::invalid;
  }
  *out = std::move(state.evidence);
  return latency_evidence_status::ok;
}

/* Write the same record the parser above requires.  A failed open, write, or
 * close returns false so a worker cannot exit zero without evidence. */
auto write_latency_evidence(const std::string &path, const latency_shape &shape,
                            double seconds,
                            const std::vector<double> &samples) -> bool {
  gsl::owner<FILE *> file = std::fopen(path.c_str(), "wb");
  if (file == nullptr) {
    (void)std::fprintf(stderr, "shm_bench: cannot write result %s: %s\n",
                       path.c_str(), mpmc_bench::error_text(errno).c_str());
    return false;
  }
  artifact_writer writer(file);
  writer.write("ok 1\n");
  writer.write("seconds %.17g\n", seconds);
  writer.write("batch %llu\n", static_cast<unsigned long long>(shape.batch));
  writer.write("batches %llu\n",
               static_cast<unsigned long long>(shape.batches));
  writer.write("warmup_batches %llu\n",
               static_cast<unsigned long long>(shape.warmup_batches));
  for (const double sample : samples) {
    writer.write("sample %.17g\n", sample);
  }
  if (!writer.finish()) {
    (void)std::fprintf(stderr, "shm_bench: failed to write result %s\n",
                       path.c_str());
    return false;
  }
  return true;
}

/* Offline cases for the latency evidence contract and the shared count
 * parser.  The target runs without a broker or a real benchmark. */
auto run_latency_selftest() -> int {
  /* The selftest runs before any worker or thread starts; Bazel fixes
   * TEST_TMPDIR for the whole test process. */
  // NOLINTNEXTLINE(concurrency-mt-unsafe): read before any thread or fork
  const char *temp_root = std::getenv("TEST_TMPDIR");
  std::string pattern = (temp_root != nullptr && *temp_root != '\0')
                            ? std::string(temp_root) + "/mpmc-latency-XXXXXX"
                            : std::string("/tmp/mpmc-latency-XXXXXX");
  std::vector<char> buffer(pattern.begin(), pattern.end());
  buffer.push_back('\0');
  char *created = mkdtemp(buffer.data());
  if (created == nullptr) {
    (void)std::fprintf(stderr, "shm_bench: selftest cannot create temp dir\n");
    return 1;
  }
  const std::string root(created);
  std::vector<std::string> files;
  int failures = 0;
  const auto expect = [&failures](bool condition, const char *name) {
    if (!condition) {
      (void)std::printf("shm_bench: latency selftest FAIL: %s\n", name);
      ++failures;
    }
  };
  const auto path = [&root, &files](const char *name) {
    std::string value = root + "/" + name;
    files.push_back(value);
    return value;
  };
  const auto write_text = [](const std::string &file_path,
                             const std::string &text) {
    gsl::owner<FILE *> file = std::fopen(file_path.c_str(), "wb");
    if (file == nullptr) {
      return false;
    }
    const bool wrote =
        std::fwrite(text.data(), 1, text.size(), file) == text.size();
    const bool closed = std::fclose(file) == 0;
    return wrote && closed;
  };
  const std::string valid = "ok 1\n"
                            "seconds 0.001\n"
                            "batch 2\n"
                            "batches 2\n"
                            "warmup_batches 1\n"
                            "sample 10\n"
                            "sample 11\n";
  const std::vector<double> samples{10.0, 11.0};
  const latency_shape shape{2, 2, 1};

  expect(write_latency_evidence(path("written.txt"), shape, kEvidenceSeconds,
                                samples),
         "write a valid result");
  latency_evidence parsed;
  expect(read_latency_evidence(path("written.txt"), shape, &parsed) ==
             latency_evidence_status::ok,
         "parse a valid result");
  expect(parsed.shape.batch == 2 && parsed.shape.batches == 2 &&
             parsed.shape.warmup_batches == 1,
         "retain valid scalar fields");
  expect(parsed.samples.size() == 2, "retain every sample");
  expect(std::fabs(parsed.seconds - kEvidenceSeconds) < kEvidenceTolerance,
         "retain seconds");

  struct duplicate_case {
    const char *name;
    const char *line;
  };
  const std::array<duplicate_case, 5> duplicates = {{
      {"duplicate ok", "ok 1"},
      {"duplicate seconds", "seconds 0.002"},
      {"duplicate batch", "batch 2"},
      {"duplicate batches", "batches 2"},
      {"duplicate warmup_batches", "warmup_batches 1"},
  }};
  for (const duplicate_case &duplicate : duplicates) {
    const std::string file_path = path(duplicate.name);
    expect(write_text(file_path, valid + duplicate.line + "\n"),
           "write a duplicate-field fixture");
    expect(read_latency_evidence(file_path, shape, &parsed) ==
               latency_evidence_status::invalid,
           duplicate.name);
  }

  const auto write_case = [&](const char *name, const std::string &text) {
    const std::string file_path = path(name);
    expect(write_text(file_path, text), name);
    return file_path;
  };
  const std::string wrong_batch =
      write_case("wrong-batch.txt", "ok 1\nseconds 0.001\nbatch 3\nbatches 2\n"
                                    "warmup_batches 1\nsample 10\nsample 11\n");
  expect(read_latency_evidence(wrong_batch, shape, &parsed) ==
             latency_evidence_status::invalid,
         "reject a wrong batch");
  const std::string wrong_batches = write_case(
      "wrong-batches.txt", "ok 1\nseconds 0.001\nbatch 2\nbatches 3\n"
                           "warmup_batches 1\nsample 10\nsample 11\n"
                           "sample 12\n");
  expect(read_latency_evidence(wrong_batches, shape, &parsed) ==
             latency_evidence_status::invalid,
         "reject wrong batches");
  const std::string wrong_warmup = write_case(
      "wrong-warmup.txt", "ok 1\nseconds 0.001\nbatch 2\nbatches 2\n"
                          "warmup_batches 2\nsample 10\nsample 11\n");
  expect(read_latency_evidence(wrong_warmup, shape, &parsed) ==
             latency_evidence_status::invalid,
         "reject wrong warmup_batches");
  const std::string unknown_row = write_case(
      "unknown-row.txt", "ok 1\nseconds 0.001\nbatch 2\nbatches 2\n"
                         "warmup_batches 1\ngarbage\nsample 10\nsample 11\n");
  expect(read_latency_evidence(unknown_row, shape, &parsed) ==
             latency_evidence_status::invalid,
         "reject an unknown row");
  const std::string missing_field = write_case(
      "missing-field.txt", "ok 1\nbatch 2\nbatches 2\nwarmup_batches 1\n"
                           "sample 10\nsample 11\n");
  expect(read_latency_evidence(missing_field, shape, &parsed) ==
             latency_evidence_status::invalid,
         "reject a missing scalar field");
  const std::string bad_number =
      write_case("bad-number.txt", "ok 1\nseconds 0.001\nbatch two\nbatches 2\n"
                                   "warmup_batches 1\nsample 10\nsample 11\n");
  expect(read_latency_evidence(bad_number, shape, &parsed) ==
             latency_evidence_status::invalid,
         "reject a malformed number");
  const std::string nonfinite =
      write_case("nonfinite.txt", "ok 1\nseconds nan\nbatch 2\nbatches 2\n"
                                  "warmup_batches 1\nsample 10\nsample 11\n");
  expect(read_latency_evidence(nonfinite, shape, &parsed) ==
             latency_evidence_status::invalid,
         "reject non-finite seconds");
  const std::string short_samples = write_case(
      "short-samples.txt", "ok 1\nseconds 0.001\nbatch 2\nbatches 2\n"
                           "warmup_batches 1\nsample 10\n");
  expect(read_latency_evidence(short_samples, shape, &parsed) ==
             latency_evidence_status::invalid,
         "reject a truncated sample list");
  const std::string failed_ok =
      write_case("failed-ok.txt", "ok 0\nseconds 0.001\nbatch 2\nbatches 2\n"
                                  "warmup_batches 1\nsample 10\nsample 11\n");
  expect(read_latency_evidence(failed_ok, shape, &parsed) ==
             latency_evidence_status::invalid,
         "reject ok 0");
  expect(read_latency_evidence(path("absent.txt"), shape, &parsed) ==
             latency_evidence_status::missing,
         "report a missing result file");

  const std::string blocker = path("blocker");
  expect(write_text(blocker, "blocked"), "create the write blocker");
  expect(!write_latency_evidence(path("blocker/result.txt"), shape,
                                 kEvidenceSeconds, samples),
         "reject an unwritable result path");

  u64 parsed_u64 = 0;
  expect(mpmc_bench::parse_u64("18446744073709551615", &parsed_u64) &&
             parsed_u64 == UINT64_MAX,
         "accept the full u64 range");
  expect(!mpmc_bench::parse_u64("-1", &parsed_u64), "reject a negative count");
  expect(!mpmc_bench::parse_u64("18446744073709551616", &parsed_u64),
         "reject u64 overflow");
  std::uint32_t parsed_u32 = 0;
  expect(mpmc_bench::parse_u32("4294967295", &parsed_u32) &&
             parsed_u32 == UINT32_MAX,
         "accept the full u32 range");
  expect(!mpmc_bench::parse_u32("4294967296", &parsed_u32),
         "reject a narrowed count");
  u64 sum = 0;
  expect(!mpmc_bench::checked_add_u64(UINT64_MAX, 1, &sum),
         "reject a wrapping repetition total");
  expect(mpmc_bench::checked_add_u64(kCheckedAddLeft, kCheckedAddRight, &sum) &&
             sum == kCheckedAddSum,
         "add repetition totals");

  for (const std::string &file : files) {
    (void)std::remove(file.c_str());
  }
  (void)::rmdir(root.c_str());
  if (failures == 0) {
    std::printf("shm_bench: latency selftest ok\n");
    return 0;
  }
  std::printf("shm_bench: latency selftest failed: %d check(s)\n", failures);
  return 1;
}

auto run_latency_once(const std::string &self, const options &opts,
                      std::uint32_t rep, bool warmup,
                      u64 run_name_tag) -> run_result {
  run_result result;
  result.warmup = warmup;
  latency_geometry work{};
  if (!latency_work(opts, &work)) {
    result.error = "latency work overflows";
    return result;
  }
  const u64 measured_round_trips = opts.batches * opts.batch;
  result.messages = measured_round_trips;
  result.bytes = measured_round_trips * opts.payload;

  const std::string request_name = "mpr" + base36(run_name_tag);
  const std::string ack_name = "mpa" + base36(run_name_tag);
  remove_channel(request_name);
  remove_channel(ack_name);

  std::array<char, kBitmapPathBytes> result_path{};
  (void)std::snprintf(result_path.data(), result_path.size(),
                      "%s/rep%u.ping.txt", opts.work_dir.c_str(), rep);
  (void)std::remove(result_path.data());

  /* The pong worker adds its own slot offset to the base.  Validate that the
   * effective core exists here so an invalid placement fails before any
   * process is spawned, but pass the base itself so the offset is applied
   * exactly once. */
  if (!placement_core(opts, 1, nullptr)) {
    result.error = "core-base + 1 is out of range";
    return result;
  }

  std::vector<std::string> ping_args;
  ping_args.emplace_back("--role=ping");
  ping_args.push_back("--channel=" + request_name);
  ping_args.push_back("--ack-channel=" + ack_name);
  ping_args.push_back("--payload=" + std::to_string(opts.payload));
  ping_args.push_back("--slots=" + std::to_string(opts.slots));
  ping_args.push_back("--slot-size=" + std::to_string(opts.slot_size));
  ping_args.push_back("--api=" + opts.api);
  ping_args.push_back("--verify=" + opts.verify);
  ping_args.push_back("--batch=" + std::to_string(opts.batch));
  ping_args.push_back("--batches=" + std::to_string(opts.batches));
  ping_args.push_back("--warmup-batches=" +
                      std::to_string(opts.warmup_batches));
  ping_args.push_back("--pin=" + std::string(opts.pin ? "1" : "0"));
  ping_args.push_back("--core-base=" + std::to_string(opts.core_base));
  ping_args.push_back("--result=" + std::string(result_path.data()));

  std::vector<std::string> pong_args;
  pong_args.emplace_back("--role=pong");
  pong_args.push_back("--channel=" + request_name);
  pong_args.push_back("--ack-channel=" + ack_name);
  pong_args.push_back("--payload=" + std::to_string(opts.payload));
  pong_args.push_back("--slots=" + std::to_string(opts.slots));
  pong_args.push_back("--slot-size=" + std::to_string(opts.slot_size));
  pong_args.push_back("--api=" + opts.api);
  pong_args.push_back("--verify=" + opts.verify);
  pong_args.push_back("--batch=" + std::to_string(opts.batch));
  pong_args.push_back("--batches=" + std::to_string(opts.batches));
  pong_args.push_back("--warmup-batches=" +
                      std::to_string(opts.warmup_batches));
  pong_args.push_back("--pin=" + std::string(opts.pin ? "1" : "0"));
  pong_args.push_back("--core-base=" + std::to_string(opts.core_base));

  std::vector<child_handle> children;
  children.push_back(spawn_worker(self, ping_args));
  children.push_back(spawn_worker(self, pong_args));

  bool all_ready = true;
  for (const child_handle &child : children) {
    std::uint8_t byte = 0;
    if (!read_byte_with_timeout(child.ready_fd, &byte, kReadyTimeoutMs) ||
        byte != 1) {
      all_ready = false;
      break;
    }
  }
  if (all_ready) {
    const std::uint8_t start_flag = 1;
    for (const child_handle &child : children) {
      if (!mpmc_bench::write_all(child.start_fd, &start_flag, 1)) {
        all_ready = false;
      }
    }
  }
  for (child_handle &child : children) {
    if (child.start_fd >= 0) {
      close(child.start_fd);
      child.start_fd = -1;
    }
  }
  const wait_outcome outcome = wait_children(&children, 600000);

  if (!all_ready) {
    result.error = "worker did not become ready";
  } else if (!outcome.all_zero) {
    result.error =
        "worker exited with status " + std::to_string(outcome.first_bad);
  } else {
    latency_evidence evidence;
    const latency_shape expected{opts.batch, opts.batches, opts.warmup_batches};
    const latency_evidence_status status =
        read_latency_evidence(result_path.data(), expected, &evidence);
    if (status == latency_evidence_status::missing) {
      result.error = "missing latency result";
    } else if (status == latency_evidence_status::invalid) {
      result.error = "invalid latency result";
    } else {
      /* The parser requires positive factors and a representable product. */
      const u64 denominator = evidence.shape.batch * evidence.shape.batches;
      result.seconds = evidence.seconds;
      result.half_rtt_ns = evidence.seconds * kNanosecondsPerSecond /
                           (kLatencyFactor * static_cast<double>(denominator));
      result.sample_median_ns = median(evidence.samples);
      result.sample_min_ns =
          *std::min_element(evidence.samples.begin(), evidence.samples.end());
      result.sample_max_ns =
          *std::max_element(evidence.samples.begin(), evidence.samples.end());
      result.ok = true;
    }
  }

  remove_channel(request_name);
  remove_channel(ack_name);
  return result;
}

/* ------------------------------------------------------------------ */
/* JSON summary.                                                       */

auto median_or_zero(std::vector<double> values) -> double {
  return values.empty() ? 0.0 : median(std::move(values));
}

auto min_or_zero(const std::vector<double> &values) -> double {
  return values.empty() ? 0.0 : *std::min_element(values.begin(), values.end());
}

auto max_or_zero(const std::vector<double> &values) -> double {
  return values.empty() ? 0.0 : *std::max_element(values.begin(), values.end());
}

auto failed_run_count(const std::vector<run_result> &runs) -> std::size_t {
  std::size_t failed = 0;
  for (const run_result &run : runs) {
    if (!run.warmup && !run.ok) {
      ++failed;
    }
  }
  return failed;
}

struct json_stats {
  std::vector<double> throughput;
  std::vector<double> latency;
  std::vector<double> sample_medians;
};

void collect_json_stats(const options &opts,
                        const std::vector<run_result> &runs,
                        json_stats *stats) {
  for (const run_result &run : runs) {
    if (!run.ok || run.warmup) {
      continue;
    }
    if (opts.mode == "throughput") {
      if (run.seconds > 0.0) {
        stats->throughput.push_back(static_cast<double>(run.messages) /
                                    run.seconds);
      }
    } else {
      stats->latency.push_back(run.half_rtt_ns);
      stats->sample_medians.push_back(run.sample_median_ns);
    }
  }
}

void write_json_metadata(artifact_writer *writer, const options &opts,
                         double quantum_ns) {
  const u64 process_count =
      opts.mode == "throughput"
          ? static_cast<u64>(opts.producers) + opts.consumers
          : 2;
  writer->write("{\n");
  writer->write("  \"schema\": \"mpmc-shm-bench/1\",\n");
  writer->write("  \"implementation\": \"mpmc-shm\",\n");
  writer->write("  \"label\": \"%s\",\n",
                mpmc_bench::json_escape(opts.label).c_str());
  writer->write("  \"mode\": \"%s\",\n", opts.mode.c_str());
  writer->write("  \"api\": \"%s\",\n", opts.api.c_str());
  writer->write("  \"verify\": \"%s\",\n", opts.verify.c_str());
  writer->write("  \"producers\": %u,\n", opts.producers);
  writer->write("  \"consumers\": %u,\n", opts.consumers);
  writer->write("  \"processes\": %llu,\n",
                static_cast<unsigned long long>(process_count));
  writer->write("  \"payload_bytes\": %llu,\n",
                static_cast<unsigned long long>(opts.payload));
  writer->write("  \"slots\": %llu,\n",
                static_cast<unsigned long long>(opts.slots));
  writer->write("  \"slot_size\": %llu,\n",
                static_cast<unsigned long long>(opts.slot_size));
  writer->write("  \"messages_per_producer\": %llu,\n",
                static_cast<unsigned long long>(opts.messages_per_producer));
  writer->write("  \"batch\": %llu,\n",
                static_cast<unsigned long long>(opts.batch));
  writer->write("  \"batches\": %llu,\n",
                static_cast<unsigned long long>(opts.batches));
  writer->write("  \"warmup_batches\": %llu,\n",
                static_cast<unsigned long long>(opts.warmup_batches));
  writer->write("  \"reps\": %u,\n", opts.reps);
  writer->write("  \"warmup_reps\": %u,\n", opts.warmup);
  writer->write("  \"pinned\": %s,\n", opts.pin ? "true" : "false");
  writer->write("  \"placement\": \"%s\",\n",
                mpmc_bench::json_escape(
                    mpmc_bench::apply_placement(opts.pin, opts.core_base))
                    .c_str());
  writer->write(
      "  \"host\": \"%s\",\n",
      mpmc_bench::json_escape(mpmc_bench::host_description()).c_str());
  writer->write("  \"cpus\": %d,\n", mpmc_bench::cpu_count());
  writer->write("  \"timer_quantum_ns\": %.3f,\n", quantum_ns);
  writer->write("  \"clock\": \"CLOCK_MONOTONIC\",\n");
  const std::time_t wall = std::time(nullptr);
  writer->write("  \"wall_time\": %lld,\n", static_cast<long long>(wall));
}

void write_json_runs(artifact_writer *writer, const options &opts,
                     const std::vector<run_result> &runs,
                     u64 credited_payload) {
  writer->write("  \"runs\": [\n");
  for (std::size_t i = 0; i < runs.size(); ++i) {
    const run_result &run = runs[i];
    writer->write(R"(    {"rep": %zu, "warmup": %s, "ok": %s)", i,
                  run.warmup ? "true" : "false", run.ok ? "true" : "false");
    writer->write(R"(, "seconds": %.9g, "messages": %llu)", run.seconds,
                  static_cast<unsigned long long>(run.messages));
    if (opts.mode == "throughput") {
      const double rate = run.seconds > 0.0
                              ? static_cast<double>(run.messages) / run.seconds
                              : 0.0;
      writer->write(R"(, "msg_per_s": %.9g, "gib_per_s": %.9g)", rate,
                    rate * static_cast<double>(credited_payload) /
                        kBytesPerGiB);
    } else {
      writer->write(", \"half_rtt_ns\": %.9g, \"sample_median_ns\": %.9g"
                    ", \"sample_min_ns\": %.9g, \"sample_max_ns\": %.9g",
                    run.half_rtt_ns, run.sample_median_ns, run.sample_min_ns,
                    run.sample_max_ns);
    }
    if (!run.error.empty()) {
      writer->write(R"(, "error": "%s")",
                    mpmc_bench::json_escape(run.error).c_str());
    }
    writer->write("}%s\n", i + 1 == runs.size() ? "" : ",");
  }
  writer->write("  ],\n");
}

void write_json_summary(artifact_writer *writer, const options &opts,
                        const json_stats &stats,
                        const std::vector<run_result> &runs,
                        u64 credited_payload) {
  if (opts.mode == "throughput") {
    writer->write("  \"summary\": {\"msg_per_s_median\": %.9g, "
                  "\"msg_per_s_min\": %.9g, \"msg_per_s_max\": %.9g, "
                  "\"gib_per_s_median\": %.9g, "
                  "\"ns_per_message_median\": %.9g, "
                  "\"measured_runs\": %zu, \"failed_runs\": %zu}\n",
                  median_or_zero(stats.throughput),
                  min_or_zero(stats.throughput), max_or_zero(stats.throughput),
                  median_or_zero(stats.throughput) *
                      static_cast<double>(credited_payload) / kBytesPerGiB,
                  median_or_zero(stats.throughput) > 0.0
                      ? kNanosecondsPerSecond / median_or_zero(stats.throughput)
                      : 0.0,
                  stats.throughput.size(), failed_run_count(runs));
  } else {
    writer->write("  \"summary\": {\"half_rtt_ns_median\": %.9g, "
                  "\"half_rtt_ns_min\": %.9g, \"half_rtt_ns_max\": %.9g, "
                  "\"batch_median_ns_median\": %.9g, "
                  "\"measured_runs\": %zu, \"failed_runs\": %zu}\n",
                  median_or_zero(stats.latency), min_or_zero(stats.latency),
                  max_or_zero(stats.latency),
                  median_or_zero(stats.sample_medians), stats.latency.size(),
                  failed_run_count(runs));
  }
}

auto write_json(const options &opts, const std::vector<run_result> &runs,
                double quantum_ns) -> bool {
  if (opts.json.empty()) {
    return true;
  }
  /* Descriptor-only runs never touched the payload, so they are not
   * credited with delivered bytes. */
  const u64 credited_payload = opts.verify == "full" ? opts.payload : 0;
  json_stats stats;
  collect_json_stats(opts, runs, &stats);

  gsl::owner<FILE *> file = std::fopen(opts.json.c_str(), "wb");
  if (file == nullptr) {
    (void)std::fprintf(stderr, "shm_bench: cannot write %s: %s\n",
                       opts.json.c_str(),
                       mpmc_bench::error_text(errno).c_str());
    return false;
  }
  artifact_writer writer(file);
  write_json_metadata(&writer, opts, quantum_ns);
  write_json_runs(&writer, opts, runs, credited_payload);
  write_json_summary(&writer, opts, stats, runs, credited_payload);
  writer.write("}\n");
  if (!writer.finish()) {
    (void)std::fprintf(stderr, "shm_bench: failed to write %s\n",
                       opts.json.c_str());
    return false;
  }
  return true;
}

/* ------------------------------------------------------------------ */
/* Argument parsing.                                                   */

auto default_options() -> options {
  options opts;
  return opts;
}

struct option_pair {
  std::string argument;
  std::string value;
};

auto parse_u64_value(const option_pair &option) -> u64 {
  u64 parsed = 0;
  if (!mpmc_bench::parse_u64(option.value.c_str(), &parsed)) {
    die("invalid value for %s: %s", option.argument.c_str(),
        option.value.c_str());
  }
  return parsed;
}

auto parse_u32_value(const option_pair &option) -> std::uint32_t {
  std::uint32_t parsed = 0;
  if (!mpmc_bench::parse_u32(option.value.c_str(), &parsed)) {
    die("invalid value for %s: %s", option.argument.c_str(),
        option.value.c_str());
  }
  return parsed;
}

auto apply_worker_option(options *opts, bool *orchestrator,
                         const option_pair &option) -> bool {
  if (option.argument == "--worker") {
    opts->worker = option.value;
    *orchestrator = false;
    return true;
  }
  if (option.argument == "--role") {
    opts->worker = option.value;
    return true;
  }
  return false;
}

auto apply_count_option(options *opts, const option_pair &option) -> bool {
  if (option.argument == "--producers") {
    opts->producers = parse_u32_value(option);
  } else if (option.argument == "--consumers") {
    opts->consumers = parse_u32_value(option);
  } else if (option.argument == "--reps") {
    opts->reps = parse_u32_value(option);
  } else if (option.argument == "--warmup") {
    opts->warmup = parse_u32_value(option);
  } else {
    return false;
  }
  return true;
}

auto apply_geometry_option(options *opts, const option_pair &option) -> bool {
  if (option.argument == "--payload") {
    opts->payload = parse_u64_value(option);
  } else if (option.argument == "--slots") {
    opts->slots = parse_u64_value(option);
  } else if (option.argument == "--slot-size") {
    opts->slot_size = parse_u64_value(option);
  } else if (option.argument == "--messages-per-producer" ||
             option.argument == "--messages") {
    opts->messages_per_producer = parse_u64_value(option);
  } else if (option.argument == "--batch") {
    opts->batch = parse_u64_value(option);
  } else if (option.argument == "--batches") {
    opts->batches = parse_u64_value(option);
  } else if (option.argument == "--warmup-batches") {
    opts->warmup_batches = parse_u64_value(option);
  } else if (option.argument == "--quota") {
    opts->quota = parse_u64_value(option);
  } else if (option.argument == "--per-producer") {
    opts->per_producer = parse_u64_value(option);
  } else {
    return false;
  }
  return true;
}

auto apply_string_option(options *opts, const option_pair &option) -> bool {
  if (option.argument == "--mode") {
    opts->mode = option.value;
  } else if (option.argument == "--api") {
    opts->api = option.value;
  } else if (option.argument == "--verify") {
    opts->verify = option.value;
  } else if (option.argument == "--channel") {
    opts->channel = option.value;
  } else if (option.argument == "--ack-channel") {
    opts->ack_channel = option.value;
  } else if (option.argument == "--bitmap") {
    opts->bitmap = option.value;
  } else if (option.argument == "--result") {
    opts->result = option.value;
  } else if (option.argument == "--work-dir") {
    opts->work_dir = option.value;
  } else if (option.argument == "--json") {
    opts->json = option.value;
  } else if (option.argument == "--label") {
    opts->label = option.value;
  } else {
    return false;
  }
  return true;
}

auto apply_special_option(options *opts, const option_pair &option) -> bool {
  if (option.argument == "--pin") {
    opts->pin = parse_u64_value(option) != 0;
    return true;
  }
  if (option.argument == "--core-base") {
    const u64 parsed = parse_u64_value(option);
    if (parsed > static_cast<u64>(INT_MAX)) {
      die("core-base %llu is out of range (max %d)",
          static_cast<unsigned long long>(parsed), INT_MAX);
    }
    opts->core_base = static_cast<int>(parsed);
    return true;
  }
  if (option.argument == "--index") {
    const u64 parsed = parse_u64_value(option);
    if (parsed > static_cast<u64>(UINT32_MAX)) {
      die("index %llu is out of range (max %u)",
          static_cast<unsigned long long>(parsed), UINT32_MAX);
    }
    opts->index = static_cast<std::uint32_t>(parsed);
    return true;
  }
  return false;
}

void print_usage() {
  std::printf(
      "usage: shm_bench [options]\n"
      "  --mode throughput|latency\n"
      "  --producers N --consumers N\n"
      "  --payload BYTES (0 = control plane)\n"
      "  --slots N --slot-size N\n"
      "  --messages-per-producer N\n"
      "  --batch N --batches N --warmup-batches N\n"
      "  --reps N --warmup N --api reserve|send --verify full|descriptor\n"
      "  --pin 0|1\n"
      "  --work-dir DIR --json FILE --label NAME\n"
      "  --selftest-latency (check latency evidence parsing; no run)\n"
      "worker flags: --role --channel --ack-channel --bitmap --result\n"
      "              --index --quota --per-producer --core-base\n");
}

auto parse_arguments(int argc, char **argv, options *opts,
                     bool *orchestrator) -> bool {
  *orchestrator = true;
  const std::span<char *> arguments(argv, static_cast<std::size_t>(argc));
  for (std::size_t i = 1; i < arguments.size(); ++i) {
    std::string argument = arguments[i];
    std::string value;
    const std::size_t equals = argument.find('=');
    if (equals != std::string::npos) {
      value = argument.substr(equals + 1);
      argument = argument.substr(0, equals);
    } else if (i + 1 < arguments.size()) {
      value = arguments[++i];
    }
    const option_pair option{argument, value};
    if (apply_worker_option(opts, orchestrator, option) ||
        apply_count_option(opts, option) ||
        apply_geometry_option(opts, option) ||
        apply_string_option(opts, option) ||
        apply_special_option(opts, option)) {
      continue;
    }
    if (option.argument == "--help" || option.argument == "-h") {
      print_usage();
      /* Help is terminal: `main` returns before starting a benchmark. */
      return false;
    }
    die("unknown argument: %s", option.argument.c_str());
  }
  return true;
}

void validate_modes(const options &opts) {
  if (opts.mode != "throughput" && opts.mode != "latency") {
    die("unknown mode: %s", opts.mode.c_str());
  }
  if (opts.api != "reserve" && opts.api != "send") {
    die("unknown api: %s", opts.api.c_str());
  }
  if (opts.verify != "full" && opts.verify != "descriptor") {
    die("unknown verify mode: %s", opts.verify.c_str());
  }
}

auto total_run_count(const options &opts) -> u64 {
  u64 total_runs = 0;
  if (!mpmc_bench::checked_add_u64(opts.warmup, opts.reps, &total_runs) ||
      total_runs <= opts.warmup) {
    die("warmup + reps must include at least one measured run");
  }
  return total_runs;
}

void apply_option_defaults(options *opts) {
  if (opts->mode == "throughput" &&
      (opts->producers == 0 || opts->consumers == 0)) {
    die("producers and consumers must be positive");
  }
  if (opts->slots == 0) {
    opts->slots = derived_slots(*opts);
  }
  if (opts->slot_size == 0) {
    opts->slot_size = derived_slot_size(*opts);
  }
  if (opts->slot_size < opts->payload) {
    die("slot-size %llu is smaller than payload %llu",
        static_cast<unsigned long long>(opts->slot_size),
        static_cast<unsigned long long>(opts->payload));
  }
  if (opts->messages_per_producer == 0 && opts->mode == "throughput") {
    opts->messages_per_producer = derived_messages(*opts);
  }
  if (opts->mode == "latency") {
    if (opts->batch == 0 || opts->batches == 0) {
      die("batch and batches must be positive");
    }
    if (opts->slots < opts->batch) {
      opts->slots = opts->batch;
    }
  }
  if (opts->work_dir.empty()) {
    opts->work_dir = "bench-shm-work";
  }
  if (!ensure_dir(opts->work_dir)) {
    die("cannot create work directory %s", opts->work_dir.c_str());
  }
}

void validate_work_geometry(const options &opts) {
  if (opts.mode == "throughput") {
    throughput_geometry work{};
    if (!throughput_work(opts, &work)) {
      die("producer count or byte product overflows");
    }
    if (static_cast<u64>(opts.producers) + opts.consumers >
        static_cast<u64>(INT_MAX)) {
      die("producer and consumer counts exceed the placement range");
    }
  } else {
    latency_geometry work{};
    if (!latency_work(opts, &work)) {
      die("warmup + measured latency work overflows");
    }
  }
}

auto prepare_options(options *opts) -> u64 {
  validate_modes(*opts);
  const u64 total_runs = total_run_count(*opts);
  apply_option_defaults(opts);
  validate_work_geometry(*opts);
  return total_runs;
}

void print_run_result(const options &opts, const run_result &result,
                      u64 credited_payload, bool warmup, u64 rep) {
  if (opts.mode == "throughput") {
    const double rate =
        result.seconds > 0.0
            ? static_cast<double>(result.messages) / result.seconds
            : 0.0;
    std::printf(
        "run %llu%s: %s %.6f s  %.2f M msg/s  %.2f GiB/s  %.1f ns/msg  %s\n",
        static_cast<unsigned long long>(rep), warmup ? " (warmup)" : "",
        result.ok ? "ok" : "FAIL", result.seconds,
        rate / kMicrosecondsPerSecond,
        rate * static_cast<double>(credited_payload) / kBytesPerGiB,
        rate > 0.0 ? kNanosecondsPerSecond / rate : 0.0,
        result.error.empty() ? "" : result.error.c_str());
  } else {
    std::printf("run %llu%s: %s  half-RTT %.1f ns  batch median %.1f ns  %s\n",
                static_cast<unsigned long long>(rep), warmup ? " (warmup)" : "",
                result.ok ? "ok" : "FAIL", result.half_rtt_ns,
                result.sample_median_ns,
                result.error.empty() ? "" : result.error.c_str());
  }
  (void)std::fflush(stdout);
}

auto run_all_reps(const options &opts, double quantum_ns,
                  const std::string &self,
                  u64 total_runs) -> std::vector<run_result> {
  std::vector<run_result> runs;
  const u64 credited_payload = opts.verify == "full" ? opts.payload : 0;
  const u64 base_tag = static_cast<u64>(getpid()) * 0x10000ULL;
  for (u64 rep = 0; rep < total_runs; ++rep) {
    const bool warmup = rep < opts.warmup;
    const std::uint32_t measured_rep =
        warmup ? 0 : static_cast<std::uint32_t>(rep - opts.warmup);
    const u64 tag = base_tag + rep * 0x100ULL;
    run_result result =
        opts.mode == "throughput"
            ? run_throughput_once(self, opts, measured_rep, warmup, tag)
            : run_latency_once(self, opts, measured_rep, warmup, tag);
    result.timer_quantum_ns = quantum_ns;
    runs.push_back(result);
    print_run_result(opts, result, credited_payload, warmup, rep);
  }
  return runs;
}

struct run_totals {
  std::vector<double> throughputs;
  std::vector<double> latencies;
  std::size_t failures = 0;
};

void collect_run_totals(const options &opts,
                        const std::vector<run_result> &runs,
                        run_totals *totals) {
  for (const run_result &run : runs) {
    if (run.warmup) {
      continue;
    }
    if (!run.ok) {
      ++totals->failures;
      continue;
    }
    if (opts.mode == "throughput") {
      totals->throughputs.push_back(static_cast<double>(run.messages) /
                                    run.seconds);
    } else {
      totals->latencies.push_back(run.half_rtt_ns);
    }
  }
}

void print_run_summary(const options &opts, const run_totals &totals,
                       u64 credited_payload) {
  if (opts.mode == "throughput") {
    const double med = median(totals.throughputs);
    std::printf(
        "summary %uP/%uC payload %llu B: median %.2f M msg/s (min %.2f, max "
        "%.2f), %.2f GiB/s, %.1f ns/msg, failed %zu/%u\n",
        opts.producers, opts.consumers,
        static_cast<unsigned long long>(opts.payload),
        med / kMicrosecondsPerSecond,
        totals.throughputs.empty()
            ? 0.0
            : *std::min_element(totals.throughputs.begin(),
                                totals.throughputs.end()) /
                  kMicrosecondsPerSecond,
        totals.throughputs.empty()
            ? 0.0
            : *std::max_element(totals.throughputs.begin(),
                                totals.throughputs.end()) /
                  kMicrosecondsPerSecond,
        med * static_cast<double>(credited_payload) / kBytesPerGiB,
        med > 0.0 ? kNanosecondsPerSecond / med : 0.0, totals.failures,
        opts.reps);
  } else {
    const double med = median(totals.latencies);
    std::printf(
        "summary %uP/%uC payload %llu B: half-RTT median %.1f ns (min %.1f, "
        "max %.1f), failed %zu/%u\n",
        opts.producers, opts.consumers,
        static_cast<unsigned long long>(opts.payload), med,
        totals.latencies.empty() ? 0.0
                                 : *std::min_element(totals.latencies.begin(),
                                                     totals.latencies.end()),
        totals.latencies.empty() ? 0.0
                                 : *std::max_element(totals.latencies.begin(),
                                                     totals.latencies.end()),
        totals.failures, opts.reps);
  }
}

auto run_orchestrator(const options &input_opts) -> int {
  options opts = input_opts;
  const std::string self = self_path();
  // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <unistd.h> to X_OK
  if (self.empty() || access(self.c_str(), X_OK) != 0) {
    die("cannot locate own executable");
  }
  const u64 total_runs = prepare_options(&opts);
  const double quantum_ns = mpmc_bench::estimate_timer_quantum_ns();

  (void)std::fprintf(stderr,
                     "shm_bench: mode=%s P=%u C=%u payload=%llu slots=%llu "
                     "slot_size=%llu reps=%u warmup=%u api=%s pin=%d\n",
                     opts.mode.c_str(), opts.producers, opts.consumers,
                     static_cast<unsigned long long>(opts.payload),
                     static_cast<unsigned long long>(opts.slots),
                     static_cast<unsigned long long>(opts.slot_size), opts.reps,
                     opts.warmup, opts.api.c_str(), opts.pin ? 1 : 0);
  (void)std::fprintf(stderr, "shm_bench: timer quantum ~%.2f ns\n", quantum_ns);

  const std::vector<run_result> runs =
      run_all_reps(opts, quantum_ns, self, total_runs);
  const u64 credited_payload = opts.verify == "full" ? opts.payload : 0;
  run_totals totals;
  collect_run_totals(opts, runs, &totals);
  print_run_summary(opts, totals, credited_payload);

  const bool json_ok = write_json(opts, runs, quantum_ns);
  return totals.failures == 0 && json_ok ? 0 : 1;
}

auto run_worker(const options &input_opts) -> int {
  options opts = input_opts;
  if (opts.slots == 0) {
    opts.slots = derived_slots(opts);
  }
  if (opts.slot_size == 0) {
    opts.slot_size = derived_slot_size(opts);
  }
  if (opts.per_producer == 0) {
    opts.per_producer = opts.messages_per_producer;
  }
  if (opts.worker == "producer") {
    return worker_producer(opts);
  }
  if (opts.worker == "consumer") {
    return worker_consumer(opts);
  }
  if (opts.worker == "ping") {
    return worker_ping(opts);
  }
  if (opts.worker == "pong") {
    return worker_pong(opts);
  }
  die("unknown worker role: %s", opts.worker.c_str());
  return 2;
}

} /* namespace */

auto main(int argc, char **argv) -> int try {
  const std::span<char *> arguments(argv, static_cast<std::size_t>(argc));
  for (std::size_t i = 1; i < arguments.size(); ++i) {
    if (std::strcmp(arguments[i], "--selftest-latency") == 0) {
      return run_latency_selftest();
    }
  }
  options opts = default_options();
  bool orchestrator = true;
  if (!parse_arguments(argc, argv, &opts, &orchestrator)) {
    return 0;
  }
  if (!orchestrator) {
    return run_worker(opts);
  }
  return run_orchestrator(opts);
} catch (const std::exception &e) {
  (void)std::fprintf(stderr, "shm_bench: uncaught exception: %s\n", e.what());
  return 1;
} catch (...) {
  (void)std::fprintf(stderr, "shm_bench: uncaught unknown exception\n");
  return 1;
}
