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
 * Redis comparator over a Unix socket, using a small hand-written RESP
 * client (no hiredis, no system install).
 *
 * FIFO semantics: producer LPUSH, consumer RPOP/BRPOP.  Both sides pipeline
 * commands; the producer also polls LLEN and stops when the unconsumed list
 * exceeds the declared in-flight window, so Redis memory is bounded even
 * when the producer is faster.
 *
 * 1P1C and 4P4C are supported.  Every payload byte is compared on receive
 * and per-producer sequences are checked with the same bitmap used by the
 * shared-memory benchmark.
 *
 * Build:
 *   clang++ -O3 -std=c++20 -I include bench/comparators/resp_bench.cpp \
 *       -lpthread -o .bench/build/resp_bench
 */
#include "../shm/bench_common.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <exception>
#include <fcntl.h>
#include <format>
#include <iterator>
#include <limits>
// NOLINTNEXTLINE(modernize-deprecated-headers, hicpp-deprecated-headers): PATH_MAX is a POSIX symbol that the include model maps from <limits.h>
#include <limits.h>
#include <poll.h>
// NOLINTNEXTLINE(modernize-deprecated-headers, hicpp-deprecated-headers): SIGKILL is a POSIX symbol that the include model maps from <signal.h>
#include <signal.h>
#include <span>
// NOLINTNEXTLINE(modernize-deprecated-headers, hicpp-deprecated-headers): realpath is a POSIX symbol that the include model maps from <stdlib.h>
#include <stdlib.h>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <sys/stat.h>
// NOLINTNEXTLINE(misc-include-cleaner): macOS SDK model: <sys/types.h> provides pid_t/ssize_t/off_t it cannot map
#include <sys/types.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>

#if defined(__APPLE__)
#include <mach-o/dyld.h>
#endif

namespace {

using u64 = std::uint64_t;
constexpr std::uint32_t kConsumerFileMagic = 0x52454331U; /* "REC1" */
constexpr u64 kBitmapPaddingBits = 7;
constexpr unsigned kPrivateDirMode = 0700;
constexpr int kSocketBufferBytes = 4 * 1024 * 1024;
constexpr std::size_t kDiscardScratchBytes = 4096;
constexpr std::size_t kCommandReserveBytes = 64;
constexpr std::size_t kReadBufferBytes = 1U << 16U;
constexpr std::int64_t kProtocolInteger = 12345;
constexpr int kPartialTimeoutMs = 50;
constexpr std::size_t kLimitedLineBytes = 16;
constexpr std::size_t kProtocolLineBytes = 6;
constexpr std::int64_t kLegalIntegerReply = 7;
constexpr std::uint32_t kLegalRunTotal = 7;
constexpr std::uint32_t kMeasuredWarmup = 5;
constexpr unsigned kPollSleepUs = 50;
constexpr int kProducerExit = 5;
constexpr int kConsumerWriteExit = 6;
constexpr int kConsumerMismatchExit = 7;
constexpr std::size_t kRequestReservePerItem = 32;
constexpr std::size_t kPathBufferBytes = 4096;
constexpr std::size_t kBitmapPathBytes = 1024;
constexpr int kChildDupExit = 120;
constexpr int kChildExecExit = 121;
constexpr int kReapSleepUs = 100;
constexpr u64 kDefaultPayload = 64;
constexpr double kMedianFactor = 0.5;
constexpr u64 kLargePayloadThreshold = 1U << 20U;
constexpr u64 kSmallPayloadCount = 16384;
constexpr u64 kLargePayloadCount = 2000000;
constexpr u64 kNanosecondsPerMs = 1000000ULL;
constexpr double kMicrosecondsPerSecond = 1e6;
constexpr double kBytesPerGiB = 1073741824.0;

/* Hard safety bound for a protocol-declared bulk length.  The benchmark
 * payloads are far smaller than this; the limit keeps a corrupt server reply
 * from driving an unbounded allocation before the payload is validated. */
constexpr std::int64_t kMaxProtocolBulkBytes = std::int64_t{1024} * 1024 * 1024;

/* A RESP protocol line (type byte, count, or simple string) is short.  A peer
 * that streams bytes without CRLF must not grow the line without a bound. */
constexpr std::size_t kMaxProtocolLineBytes = 8192;

/* Once a line or bulk read starts, it must finish within this deadline.  The
 * parser is synchronous, so a stalled peer is a failed row rather than an
 * indefinite block. */
constexpr u64 kFrameDeadlineMs = 60000;

struct options {
  std::string worker;
  std::string socket_path;
  std::string list = "bench";
  u64 payload = 64;
  u64 count = 0; /* per producer */
  u64 quota = 0; /* per consumer */
  u64 window = 65536;
  u64 batch = 64;
  std::uint32_t producers = 1;
  std::uint32_t consumers = 1;
  std::uint32_t reps = 5;
  std::uint32_t warmup = 1;
  std::string verify = "full";
  std::string work_dir;
  std::string json;
  std::string label = "redis";
  std::uint32_t index = 0;
  std::string bitmap;
  u64 per_producer = 0;
  std::string server_version;
};

template <typename... Args>
// NOLINTNEXTLINE(misc-include-cleaner): LLVM 18 include model does not map std::format_string to <format>
[[noreturn]] void die(std::format_string<Args...> format,
                      Args &&...args) noexcept {
  try {
    const std::string text = std::format(format, std::forward<Args>(args)...);
    mpmc_bench::print(stderr, "resp_bench: {}\n", text);
  } catch (...) {
    mpmc_bench::print(stderr, "resp_bench: fatal formatting failure\n");
  }
  /* `_Exit` skips stdio teardown; flush the buffered header and diagnostic. */
  (void)std::fflush(stdout);
  (void)std::fflush(stderr);
  /* `_Exit` is async-signal-safe; `exit` would run shared atexit/stdio state
   * while the orchestrator's forked workers may still be running. */
  std::_Exit(2);
}

auto parse_u64(const char *text, u64 *out) -> bool {
  if (text == nullptr || *text == '\0') {
    return false;
  }
  char *end = nullptr;
  errno = 0;
  const std::uint64_t value = std::strtoull(text, &end, 10);
  if (errno != 0 || end == text || *end != '\0') {
    return false;
  }
  *out = static_cast<u64>(value);
  return true;
}

/* Framing bytes a producer reserves for each payload when it sizes its
 * pipelined write buffer as `batch * (payload + kFrameOverhead)`. */
constexpr u64 kFrameOverhead = 64;

/* Multiplies two counts and reports whether the 64-bit product is
 * representable. */
auto checked_mul(u64 left, u64 right, u64 *product) -> bool {
  if (left != 0 && right > std::numeric_limits<u64>::max() / left) {
    return false;
  }
  *product = left * right;
  return true;
}

/* Byte size of the verification bitmap covering `bits` sequences.  Returns
 * false when the padded bit count or the byte count is not representable. */
auto bitmap_bytes_for(u64 bits, std::size_t *bytes) -> bool {
  if (bits > std::numeric_limits<u64>::max() - kBitmapPaddingBits) {
    return false;
  }
  const u64 wanted = (bits + 7) / 8;
  if (wanted > std::numeric_limits<std::size_t>::max()) {
    return false;
  }
  *bytes = static_cast<std::size_t>(wanted);
  return true;
}

/* Rejects a batch whose pipelined write buffer cannot be addressed as a
 * size_t byte count. */
auto producer_buffer_fits(u64 batch, u64 payload) -> bool {
  const u64 max_bytes = std::numeric_limits<std::size_t>::max();
  if (payload > max_bytes - kFrameOverhead) {
    return false;
  }
  return batch <= max_bytes / (payload + kFrameOverhead);
}

/* Compares a list length reported by Redis with the 64-bit in-flight window.
 * A negative length is protocol junk; treat it as empty instead of narrowing
 * the window through a signed cast. */
auto exceeds_window(std::int64_t length, u64 window) -> bool {
  return length > 0 && static_cast<u64>(length) > window;
}

/* Parse a complete signed protocol count.  A partial conversion, trailing
 * junk, or an overflowing value is a malformed reply, not a length. */
auto parse_protocol_length(const char *text, std::int64_t *out) -> bool {
  if (text == nullptr || *text == '\0') {
    return false;
  }
  /* RESP lengths are a bare decimal or `-<decimal>`; strtoll would also
   * accept leading whitespace and a `+` sign, which are frame junk. */
  const std::string_view digits(text);
  if (digits.front() == '-') {
    if (digits.size() < 2 || digits[1] < '0' || digits[1] > '9') {
      return false;
    }
  } else if (digits.front() < '0' || digits.front() > '9') {
    return false;
  }
  char *end = nullptr;
  errno = 0;
  const std::int64_t value = std::strtoll(text, &end, 10);
  if (errno != 0 || end == text || *end != '\0') {
    return false;
  }
  *out = value;
  return true;
}

/* A count-producing command (LPUSH, LLEN) must answer with an integer reply
 * and a non-negative value.  Treating `+OK`, a bulk string, an array, or a
 * negative integer as success would hide a protocol or server failure. */
auto is_nonnegative_integer_reply(char kind, std::int64_t value) -> bool {
  return kind == ':' && value >= 0;
}

/* `warmup + reps` must stay representable so the orchestrator's run loop
 * cannot wrap, and at least one measured repetition is required. */
auto measured_run_total(std::uint32_t warmup, std::uint32_t reps,
                        std::uint32_t *total) -> bool {
  if (reps == 0) {
    return false;
  }
  if (warmup > std::numeric_limits<std::uint32_t>::max() - reps) {
    return false;
  }
  *total = warmup + reps;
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

  void write_raw(std::string_view text) {
    if (std::fwrite(text.data(), 1, text.size(), file_) != text.size()) {
      ok_ = false;
    }
  }

  template <typename... Args>
  void write(std::format_string<Args...> format, Args &&...args) {
    write_raw(std::format(format, std::forward<Args>(args)...));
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

auto ensure_dir(const std::string &path) -> bool {
  return ::mkdir(path.c_str(), kPrivateDirMode) == 0 || errno == EEXIST;
}

/* ------------------------------------------------------------------ */
/* RESP client.                                                        */

class redis_connection {
public:
  redis_connection() = default;

  /* Test seam: adopt an already-connected stream so `--selftest` can drive
   * the reply parser over a socket pair without a Redis server. */
  explicit redis_connection(int descriptor) : fd_(descriptor) {}

  redis_connection(const redis_connection &) = delete;
  auto operator=(const redis_connection &) -> redis_connection & = delete;
  redis_connection(redis_connection &&) = delete;
  auto operator=(redis_connection &&) -> redis_connection & = delete;

  ~redis_connection() { close(); }

  auto connect_unix(const std::string &path) -> bool {
    fd_ = ::socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd_ < 0) {
      mpmc_bench::print(stderr, "resp_bench: socket: {}\n",
                        mpmc_bench::error_text(errno));
      return false;
    }
    sockaddr_un address{};
    std::memset(&address, 0, sizeof(address));
    address.sun_family = AF_UNIX;
    if (path.size() >= sizeof(address.sun_path)) {
      mpmc_bench::print(stderr, "resp_bench: socket path too long\n");
      return false;
    }
    std::memcpy(&address.sun_path[0], path.c_str(), path.size() + 1);
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): POSIX socket address representation
    if (::connect(fd_, reinterpret_cast<sockaddr *>(&address),
                  sizeof(address)) != 0) {
      mpmc_bench::print(stderr, "resp_bench: connect({}): {}\n", path,
                        mpmc_bench::error_text(errno));
      return false;
    }
    int buffer = kSocketBufferBytes;
    // NOLINTNEXTLINE(misc-include-cleaner): Linux 18.1.8 glibc header model does not map <sys/socket.h> to SO_SNDBUF
    setsockopt(fd_, SOL_SOCKET, SO_SNDBUF, &buffer, sizeof(buffer));
    // NOLINTNEXTLINE(misc-include-cleaner): Linux 18.1.8 glibc header model does not map <sys/socket.h> to SO_RCVBUF
    setsockopt(fd_, SOL_SOCKET, SO_RCVBUF, &buffer, sizeof(buffer));
    return true;
  }

  void close() {
    if (fd_ >= 0) {
      ::close(fd_);
      fd_ = -1;
    }
  }

  [[nodiscard]] auto send(const std::string &bytes) const -> bool {
    return send_bytes(bytes.data(), bytes.size());
  }

  auto send_bytes(const char *data, std::size_t length) const -> bool {
    const std::span<const char> bytes(data, length);
    std::size_t done = 0;
    while (done < bytes.size()) {
      // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <sys/types.h> to ssize_t
      const ssize_t written =
          ::write(fd_, bytes.subspan(done).data(), bytes.size() - done);
      if (written < 0) {
        if (errno == EINTR) {
          continue;
        }
        return false;
      }
      done += static_cast<std::size_t>(written);
    }
    return true;
  }

  /* Test seam: shorten the deadline for one reply read so `--selftest` can
   * exercise a stalled partial frame without waiting for the production
   * bound. */
  void set_frame_deadline_ms(u64 milliseconds) {
    frame_deadline_ms_ = milliseconds;
  }

  /* Test seam: lower the line-length bound so `--selftest` can exercise an
   * oversized line without filling a socket buffer. */
  void set_max_line_bytes(std::size_t bytes) { max_line_bytes_ = bytes; }

  auto read_line(std::string *line) -> bool {
    line->clear();
    start_frame();
    for (;;) {
      if (begin_ == end_) {
        if (!fill()) {
          return false;
        }
      }
      const char character = buffer_.at(begin_++);
      if (character == '\0') {
        /* A NUL byte cannot appear in a RESP protocol line; accepting it
         * would let a truncated or desynchronised stream look valid. */
        return false;
      }
      if (character == '\r') {
        if (begin_ == end_ && !fill()) {
          return false;
        }
        if (buffer_.at(begin_) != '\n') {
          /* A bare CR is not a line terminator and must not be folded into
           * the line: the frame is malformed. */
          return false;
        }
        ++begin_;
        frame_deadline_ns_ = 0;
        return true;
      }
      if (line->size() >= max_line_bytes_) {
        /* An oversized line is a malformed frame, not part of the protocol. */
        return false;
      }
      line->push_back(character);
    }
  }

  auto read_exact(void *data, std::size_t length) -> bool {
    auto *out = static_cast<std::uint8_t *>(data);
    const std::span<std::uint8_t> destination(out, length);
    const std::span<const char> buffered(buffer_);
    std::size_t done = 0;
    start_frame();
    while (done < destination.size()) {
      if (begin_ != end_) {
        const std::size_t available = end_ - begin_;
        const std::size_t take = std::min(available, destination.size() - done);
        std::memcpy(destination.subspan(done).data(),
                    buffered.subspan(begin_, take).data(), take);
        begin_ += take;
        done += take;
        continue;
      }
      if (!wait_readable()) {
        return false;
      }
      // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <sys/types.h> to ssize_t
      const ssize_t got = ::read(fd_, destination.subspan(done).data(),
                                 destination.size() - done);
      if (got < 0) {
        if (errno == EINTR) {
          continue;
        }
        return false;
      }
      if (got == 0) {
        return false;
      }
      done += static_cast<std::size_t>(got);
    }
    frame_deadline_ns_ = 0;
    return true;
  }

  /* Consume and discard `length` payload bytes without allocating. */
  auto discard_exact(std::size_t length) -> bool {
    std::array<std::uint8_t, kDiscardScratchBytes> scratch{};
    while (length != 0) {
      const std::size_t take = std::min(length, scratch.size());
      if (!read_exact(scratch.data(), take)) {
        return false;
      }
      length -= take;
    }
    return true;
  }

  /* Reads one reply.  Bulk payloads go to `bulk`; integers to `integer`.
   * `kind` receives the RESP type byte.  `nil` reports a `$-1` nil bulk
   * string so it cannot be confused with an empty `$0` payload.  Nested
   * arrays are not needed by this benchmark (BRPOP returns a flat key/value
   * pair). */
  static auto read_integer_reply(const std::string &line,
                                 std::int64_t *integer) -> bool {
    std::int64_t value = 0;
    /* Validate the integer even when the caller discards it: a partial
     * conversion or trailing junk is a malformed reply. */
    if (!parse_protocol_length(std::next(line.c_str(), 1), &value)) {
      return false;
    }
    if (integer != nullptr) {
      *integer = value;
    }
    return true;
  }

  auto read_bulk_reply(const std::string &line, std::string *bulk,
                       bool *nil) -> bool {
    std::int64_t length = 0;
    if (!parse_protocol_length(std::next(line.c_str(), 1), &length)) {
      return false;
    }
    if (length == -1) {
      if (nil != nullptr) {
        *nil = true;
      }
      if (bulk != nullptr) {
        /* A nil reply carries no payload; never leave a previous value in
         * the caller's buffer. */
        bulk->clear();
      }
      return true; /* RESP defines only $-1 as a nil bulk string. */
    }
    if (length < 0 || length > kMaxProtocolBulkBytes) {
      return false;
    }
    if (bulk != nullptr) {
      bulk->resize(static_cast<std::size_t>(length));
      if (length != 0 && !read_exact(bulk->data(), bulk->size())) {
        return false;
      }
    } else if (!discard_exact(static_cast<std::size_t>(length))) {
      return false;
    }
    return read_crlf();
  }

  auto read_reply(char *kind, std::int64_t *integer, std::string *bulk,
                  bool *nil = nullptr) -> bool {
    std::string line;
    if (!read_line(&line) || line.empty()) {
      return false;
    }
    if (nil != nullptr) {
      *nil = false;
    }
    *kind = line[0];
    if (line[0] == '+' || line[0] == '-') {
      /* Simple string or error: the line itself is the reply.  Only ':'
       * carries an integer, so there is nothing to parse here. */
      return true;
    }
    if (line[0] == ':') {
      return read_integer_reply(line, integer);
    }
    if (line[0] == '$') {
      return read_bulk_reply(line, bulk, nil);
    }
    return false;
  }

  /* Reads one bulk-string member.  Nil, integer, simple-string, and error
   * members are rejected: a two-element BRPOP reply must be exactly two
   * non-nil bulk strings. */
  auto read_bulk_member(std::string *out) -> bool {
    char kind = 0;
    bool nil = false;
    if (!read_reply(&kind, nullptr, out, &nil)) {
      return false;
    }
    return kind == '$' && !nil;
  }

  /* BRPOP returns *2 [key, value] or *-1 on timeout. */
  auto read_brpop(std::string *value, bool *timeout) -> bool {
    std::string line;
    if (!read_line(&line) || line.empty() || line[0] != '*') {
      return false;
    }
    std::int64_t count = 0;
    if (!parse_protocol_length(std::next(line.c_str(), 1), &count)) {
      return false;
    }
    if (count == -1) {
      *timeout = true;
      /* A timeout carries no payload; never leave a previous value in the
       * caller's buffer. */
      value->clear();
      return true;
    }
    if (count < 0) {
      return false; /* RESP defines only *-1 as a timeout. */
    }
    *timeout = false;
    if (count != 2) {
      return false;
    }
    std::string key;
    return read_bulk_member(&key) && read_bulk_member(value);
  }

  /* RPOP returns a bulk string or nil. */
  auto read_lpop(std::string *value, bool *nil) -> bool {
    std::string line;
    if (!read_line(&line) || line.empty() || line[0] != '$') {
      return false;
    }
    std::int64_t length = 0;
    if (!parse_protocol_length(std::next(line.c_str(), 1), &length)) {
      return false;
    }
    if (length == -1) {
      *nil = true;
      /* A nil reply carries no payload; never leave a previous value in the
       * caller's buffer. */
      value->clear();
      return true;
    }
    if (length < 0 || length > kMaxProtocolBulkBytes) {
      return false;
    }
    *nil = false;
    value->resize(static_cast<std::size_t>(length));
    if (length != 0 && !read_exact(value->data(), value->size())) {
      return false;
    }
    return read_crlf();
  }

  /* Sends one command and reads its reply.  Returns false on an I/O or
   * framing failure; the reply type is left to the caller because each
   * command has an exact expected reply. */
  auto command(const std::vector<std::string> &arguments, char *kind,
               std::int64_t *integer) -> bool {
    std::string encoded;
    encoded.reserve(kCommandReserveBytes);
    encoded += '*';
    encoded += std::to_string(arguments.size());
    encoded += "\r\n";
    for (const std::string &argument : arguments) {
      encoded += '$';
      encoded += std::to_string(argument.size());
      encoded += "\r\n";
      encoded += argument;
      encoded += "\r\n";
    }
    if (!send(encoded)) {
      return false;
    }
    return read_reply(kind, integer, nullptr);
  }

  /* Deletes the benchmark list and requires a non-negative integer reply.  A
   * failed reset must fail the run: stale entries would corrupt verification. */
  auto reset_list(const std::string &list) -> bool {
    char kind = 0;
    std::int64_t removed = 0;
    if (!command({"DEL", list}, &kind, &removed)) {
      return false;
    }
    return is_nonnegative_integer_reply(kind, removed);
  }

private:
  /* Starts the deadline for the current line or bulk read. */
  void start_frame() {
    if (frame_deadline_ns_ == 0) {
      frame_deadline_ns_ =
          mpmc_bench::now_nanos() + frame_deadline_ms_ * kNanosecondsPerMs;
    }
  }

  /* Waits until the socket is readable or the current frame deadline expires.
   * A peer that trickles bytes forever still fails at the deadline. */
  auto wait_readable() -> bool {
    if (frame_deadline_ns_ == 0) {
      start_frame();
    }
    for (;;) {
      const u64 now = mpmc_bench::now_nanos();
      if (now >= frame_deadline_ns_) {
        return false;
      }
      const u64 remaining_ms =
          (frame_deadline_ns_ - now + 999999ULL) / 1000000ULL;
      // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <poll.h> to pollfd
      struct pollfd poller {};
      poller.fd = fd_;
      // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <poll.h> to POLLIN
      poller.events = POLLIN;
      poller.revents = 0;
      const int ready =
          ::poll( // NOLINT(misc-include-cleaner): macOS SDK model gap
              &poller, 1,
              static_cast<int>(std::min<u64>(
                  remaining_ms,
                  static_cast<u64>(std::numeric_limits<int>::max()))));
      if (ready < 0) {
        if (errno == EINTR) {
          continue;
        }
        return false;
      }
      if (ready == 0) {
        return false;
      }
      return true;
    }
  }

  /* Fills the internal buffer with the next available chunk. */
  auto fill() -> bool {
    for (;;) {
      if (!wait_readable()) {
        return false;
      }
      // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <sys/types.h> to ssize_t
      const ssize_t got = ::read(fd_, buffer_.data(), buffer_.size());
      if (got < 0) {
        if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) {
          continue;
        }
        return false;
      }
      if (got == 0) {
        return false;
      }
      begin_ = 0;
      end_ = static_cast<std::size_t>(got);
      return true;
    }
  }

  /* RESP line and bulk terminators are exactly CRLF; accepting any two
   * bytes would let a desynchronised stream look like a valid reply. */
  auto read_crlf() -> bool {
    std::array<char, 2> crlf{};
    if (!read_exact(crlf.data(), crlf.size())) {
      return false;
    }
    return crlf[0] == '\r' && crlf[1] == '\n';
  }

  int fd_ = -1;
  std::array<char, kReadBufferBytes> buffer_{};
  std::size_t begin_ = 0;
  std::size_t end_ = 0;
  u64 frame_deadline_ms_ = kFrameDeadlineMs;
  u64 frame_deadline_ns_ = 0;
  std::size_t max_line_bytes_ = kMaxProtocolLineBytes;
};

/* ------------------------------------------------------------------ */
/* Parser self-test.  A socket pair stands in for the Redis connection so
 * `--selftest` exercises the reply parser without a server or network. */

/* Feed one reply through the parser, then close the write side so a
 * truncated reply hits EOF instead of blocking. */
template <typename Check>
auto selftest_parse_bytes(const char *reply, std::size_t length,
                          Check check) -> bool {
  std::array<int, 2> pair = {-1, -1};
  if (::socketpair(AF_UNIX, SOCK_STREAM, 0, pair.data()) != 0) {
    return false;
  }
  bool succeeded = mpmc_bench::write_all(pair[1], reply, length);
  if (succeeded && ::shutdown(pair[1], SHUT_WR) != 0) {
    succeeded = false;
  }
  if (succeeded) {
    redis_connection connection(pair[0]);
    succeeded = check(connection);
  } else {
    ::close(pair[0]);
  }
  ::close(pair[1]);
  return succeeded;
}

template <typename Check>
auto selftest_parse(const char *reply, Check check) -> bool {
  return selftest_parse_bytes(reply, std::strlen(reply), check);
}

/* Feed a short reply with a lowered line bound. */
template <typename Check>
auto selftest_parse_limited(const char *reply, std::size_t max_line,
                            Check check) -> bool {
  std::array<int, 2> pair = {-1, -1};
  if (::socketpair(AF_UNIX, SOCK_STREAM, 0, pair.data()) != 0) {
    return false;
  }
  bool succeeded = mpmc_bench::write_all(pair[1], reply, std::strlen(reply));
  if (succeeded && ::shutdown(pair[1], SHUT_WR) != 0) {
    succeeded = false;
  }
  if (succeeded) {
    redis_connection connection(pair[0]);
    connection.set_max_line_bytes(max_line);
    succeeded = check(connection);
  } else {
    ::close(pair[0]);
  }
  ::close(pair[1]);
  return succeeded;
}

/* Feed a partial reply without closing the write side, so the parser hits the
 * shortened frame deadline instead of an EOF. */
template <typename Check>
auto selftest_partial_parse(const char *reply, u64 deadline_ms,
                            Check check) -> bool {
  std::array<int, 2> pair = {-1, -1};
  if (::socketpair(AF_UNIX, SOCK_STREAM, 0, pair.data()) != 0) {
    return false;
  }
  bool succeeded = mpmc_bench::write_all(pair[1], reply, std::strlen(reply));
  if (succeeded) {
    redis_connection connection(pair[0]);
    connection.set_frame_deadline_ms(deadline_ms);
    succeeded = check(connection);
  } else {
    ::close(pair[0]);
  }
  ::close(pair[1]);
  return succeeded;
}

auto run_bitmap_selftest() -> int;

void expect_selftest(int *failures, const char *name, bool succeeded) {
  if (!succeeded) {
    mpmc_bench::print(stdout, "resp_bench: selftest FAIL: {}\n", name);
    ++*failures;
  }
}

auto run_selftest() -> int {
  int failures = 0;

  expect_selftest(&failures, "integer reply",
                  selftest_parse(":12345\r\n", [](redis_connection &channel) {
                    char kind = 0;
                    std::int64_t value = 0;
                    return channel.read_reply(&kind, &value, nullptr) &&
                           kind == ':' && value == kProtocolInteger;
                  }));
  expect_selftest(&failures, "integer reply without output",
                  selftest_parse(":-42\r\n", [](redis_connection &channel) {
                    char kind = 0;
                    return channel.read_reply(&kind, nullptr, nullptr) &&
                           kind == ':';
                  }));
  expect_selftest(&failures, "integer trailing junk",
                  selftest_parse(":12x\r\n", [](redis_connection &channel) {
                    char kind = 0;
                    std::int64_t value = 0;
                    return !channel.read_reply(&kind, &value, nullptr);
                  }));
  expect_selftest(&failures, "integer trailing junk without output",
                  selftest_parse(":12x\r\n", [](redis_connection &channel) {
                    char kind = 0;
                    return !channel.read_reply(&kind, nullptr, nullptr);
                  }));
  expect_selftest(
      &failures, "integer overflow",
      selftest_parse(":9223372036854775808\r\n", [](redis_connection &channel) {
        char kind = 0;
        std::int64_t value = 0;
        return !channel.read_reply(&kind, &value, nullptr);
      }));
  expect_selftest(&failures, "simple string",
                  selftest_parse("+OK\r\n", [](redis_connection &channel) {
                    char kind = 0;
                    return channel.read_reply(&kind, nullptr, nullptr) &&
                           kind == '+';
                  }));
  expect_selftest(&failures, "error string",
                  selftest_parse("-ERR bad\r\n", [](redis_connection &channel) {
                    char kind = 0;
                    return channel.read_reply(&kind, nullptr, nullptr) &&
                           kind == '-';
                  }));
  expect_selftest(
      &failures, "bulk reply",
      selftest_parse("$5\r\nhello\r\n", [](redis_connection &channel) {
        char kind = 0;
        std::string bulk;
        return channel.read_reply(&kind, nullptr, &bulk) && kind == '$' &&
               bulk == "hello";
      }));
  expect_selftest(
      &failures, "bulk reply discarded",
      selftest_parse("$5\r\nhello\r\n", [](redis_connection &channel) {
        char kind = 0;
        return channel.read_reply(&kind, nullptr, nullptr) && kind == '$';
      }));
  expect_selftest(&failures, "bulk nil",
                  selftest_parse("$-1\r\n", [](redis_connection &channel) {
                    char kind = 0;
                    return channel.read_reply(&kind, nullptr, nullptr) &&
                           kind == '$';
                  }));
  expect_selftest(&failures, "bulk malformed negative",
                  selftest_parse("$-2\r\n", [](redis_connection &channel) {
                    char kind = 0;
                    return !channel.read_reply(&kind, nullptr, nullptr);
                  }));
  expect_selftest(
      &failures, "bulk oversized",
      selftest_parse("$1073741825\r\n", [](redis_connection &channel) {
        char kind = 0;
        return !channel.read_reply(&kind, nullptr, nullptr);
      }));
  expect_selftest(
      &failures, "bulk truncated terminator",
      selftest_parse("$5\r\nabc\r\n", [](redis_connection &channel) {
        char kind = 0;
        std::string bulk;
        return !channel.read_reply(&kind, nullptr, &bulk);
      }));
  expect_selftest(&failures, "bulk wrong terminator",
                  selftest_parse("$3\r\nabcXY", [](redis_connection &channel) {
                    char kind = 0;
                    std::string bulk;
                    return !channel.read_reply(&kind, nullptr, &bulk);
                  }));
  expect_selftest(&failures, "bulk wrong terminator discarded",
                  selftest_parse("$3\r\nabcXY", [](redis_connection &channel) {
                    char kind = 0;
                    return !channel.read_reply(&kind, nullptr, nullptr);
                  }));
  expect_selftest(
      &failures, "lpop value",
      selftest_parse("$5\r\nhello\r\n", [](redis_connection &channel) {
        std::string value;
        bool nil = true;
        return channel.read_lpop(&value, &nil) && !nil && value == "hello";
      }));
  expect_selftest(&failures, "lpop nil clears output",
                  selftest_parse("$-1\r\n", [](redis_connection &channel) {
                    std::string value = "sentinel";
                    bool nil = false;
                    return channel.read_lpop(&value, &nil) && nil &&
                           value.empty();
                  }));
  expect_selftest(&failures, "lpop malformed negative",
                  selftest_parse("$-2\r\n", [](redis_connection &channel) {
                    std::string value;
                    bool nil = false;
                    return !channel.read_lpop(&value, &nil);
                  }));
  expect_selftest(&failures, "lpop wrong terminator",
                  selftest_parse("$3\r\nabcXY", [](redis_connection &channel) {
                    std::string value;
                    bool nil = false;
                    return !channel.read_lpop(&value, &nil);
                  }));
  expect_selftest(&failures, "brpop timeout clears output",
                  selftest_parse("*-1\r\n", [](redis_connection &channel) {
                    std::string value = "sentinel";
                    bool timeout = false;
                    return channel.read_brpop(&value, &timeout) && timeout &&
                           value.empty();
                  }));
  expect_selftest(&failures, "brpop malformed negative",
                  selftest_parse("*-2\r\n", [](redis_connection &channel) {
                    std::string value;
                    bool timeout = false;
                    return !channel.read_brpop(&value, &timeout);
                  }));
  expect_selftest(&failures, "brpop pair",
                  selftest_parse("*2\r\n$3\r\nkey\r\n$5\r\nvalue\r\n",
                                 [](redis_connection &channel) {
                                   std::string value;
                                   bool timeout = false;
                                   return channel.read_brpop(&value,
                                                             &timeout) &&
                                          !timeout && value == "value";
                                 }));

  expect_selftest(&failures, "bare cr is not a terminator",
                  selftest_parse("+OK\rX", [](redis_connection &channel) {
                    char kind = 0;
                    return !channel.read_reply(&kind, nullptr, nullptr);
                  }));
  expect_selftest(&failures, "partial line times out",
                  selftest_partial_parse(
                      "+OK", kPartialTimeoutMs, [](redis_connection &channel) {
                        char kind = 0;
                        return !channel.read_reply(&kind, nullptr, nullptr);
                      }));
  expect_selftest(&failures, "partial crlf times out",
                  selftest_partial_parse("+OK\r", kPartialTimeoutMs,
                                         [](redis_connection &channel) {
                                           char kind = 0;
                                           return !channel.read_reply(
                                               &kind, nullptr, nullptr);
                                         }));
  expect_selftest(&failures, "oversized line",
                  selftest_parse_limited(
                      "+1234567890123456789\r\n", kLimitedLineBytes,
                      [](redis_connection &channel) {
                        char kind = 0;
                        return !channel.read_reply(&kind, nullptr, nullptr);
                      }));
  expect_selftest(&failures, "partial bulk times out",
                  selftest_partial_parse("$5\r\nabc", kPartialTimeoutMs,
                                         [](redis_connection &channel) {
                                           char kind = 0;
                                           std::string bulk;
                                           return !channel.read_reply(
                                               &kind, nullptr, &bulk);
                                         }));
  expect_selftest(&failures, "nul in protocol line",
                  selftest_parse_bytes(":12\0\r\n", kProtocolLineBytes,
                                       [](redis_connection &channel) {
                                         char kind = 0;
                                         std::int64_t value = 0;
                                         return !channel.read_reply(
                                             &kind, &value, nullptr);
                                       }));
  expect_selftest(&failures, "empty bulk is not nil",
                  selftest_parse("$0\r\n\r\n", [](redis_connection &channel) {
                    char kind = 0;
                    std::string bulk = "sentinel";
                    bool nil = true;
                    const bool succeeded =
                        channel.read_reply(&kind, nullptr, &bulk, &nil);
                    return succeeded && kind == '$' && !nil && bulk.empty();
                  }));
  expect_selftest(&failures, "nil bulk clears output",
                  selftest_parse("$-1\r\n", [](redis_connection &channel) {
                    char kind = 0;
                    std::string bulk = "sentinel";
                    bool nil = false;
                    return channel.read_reply(&kind, nullptr, &bulk, &nil) &&
                           kind == '$' && nil && bulk.empty();
                  }));
  expect_selftest(&failures, "reset accepts integer reply",
                  selftest_parse(":0\r\n", [](redis_connection &channel) {
                    return channel.reset_list("bench");
                  }));
  expect_selftest(&failures, "reset accepts positive integer reply",
                  selftest_parse(":3\r\n", [](redis_connection &channel) {
                    return channel.reset_list("bench");
                  }));
  expect_selftest(&failures, "reset rejects simple string reply",
                  selftest_parse("+OK\r\n", [](redis_connection &channel) {
                    return !channel.reset_list("bench");
                  }));
  expect_selftest(&failures, "reset rejects error reply",
                  selftest_parse("-ERR bad\r\n", [](redis_connection &channel) {
                    return !channel.reset_list("bench");
                  }));
  expect_selftest(&failures, "reset rejects negative integer reply",
                  selftest_parse(":-1\r\n", [](redis_connection &channel) {
                    return !channel.reset_list("bench");
                  }));
  expect_selftest(&failures, "reset rejects bulk reply",
                  selftest_parse("$1\r\n0\r\n", [](redis_connection &channel) {
                    return !channel.reset_list("bench");
                  }));
  expect_selftest(
      &failures, "brpop rejects integer key",
      selftest_parse("*2\r\n:1\r\n$5\r\nvalue\r\n",
                     [](redis_connection &channel) {
                       std::string value;
                       bool timeout = true;
                       return !channel.read_brpop(&value, &timeout) && !timeout;
                     }));
  expect_selftest(
      &failures, "brpop rejects integer value",
      selftest_parse("*2\r\n$3\r\nkey\r\n:2\r\n",
                     [](redis_connection &channel) {
                       std::string value;
                       bool timeout = true;
                       return !channel.read_brpop(&value, &timeout) && !timeout;
                     }));
  expect_selftest(
      &failures, "brpop rejects simple string",
      selftest_parse("*2\r\n+key\r\n$5\r\nvalue\r\n",
                     [](redis_connection &channel) {
                       std::string value;
                       bool timeout = true;
                       return !channel.read_brpop(&value, &timeout) && !timeout;
                     }));
  expect_selftest(
      &failures, "brpop rejects nil key",
      selftest_parse("*2\r\n$-1\r\n$5\r\nvalue\r\n",
                     [](redis_connection &channel) {
                       std::string value;
                       bool timeout = true;
                       return !channel.read_brpop(&value, &timeout) && !timeout;
                     }));
  expect_selftest(
      &failures, "brpop rejects nil value",
      selftest_parse("*2\r\n$3\r\nkey\r\n$-1\r\n",
                     [](redis_connection &channel) {
                       std::string value;
                       bool timeout = true;
                       return !channel.read_brpop(&value, &timeout) && !timeout;
                     }));
  expect_selftest(
      &failures, "brpop rejects error key",
      selftest_parse("*2\r\n-ERR bad\r\n$5\r\nvalue\r\n",
                     [](redis_connection &channel) {
                       std::string value;
                       bool timeout = true;
                       return !channel.read_brpop(&value, &timeout) && !timeout;
                     }));
  expect_selftest(
      &failures, "brpop rejects error value",
      selftest_parse("*2\r\n$3\r\nkey\r\n-ERR bad\r\n",
                     [](redis_connection &channel) {
                       std::string value;
                       bool timeout = true;
                       return !channel.read_brpop(&value, &timeout) && !timeout;
                     }));
  expect_selftest(&failures, "empty integer",
                  selftest_parse(":\r\n", [](redis_connection &channel) {
                    char kind = 0;
                    std::int64_t value = 0;
                    return !channel.read_reply(&kind, &value, nullptr);
                  }));
  expect_selftest(&failures, "whitespace integer",
                  selftest_parse(": 1\r\n", [](redis_connection &channel) {
                    char kind = 0;
                    std::int64_t value = 0;
                    return !channel.read_reply(&kind, &value, nullptr);
                  }));
  expect_selftest(&failures, "integer command replies",
                  is_nonnegative_integer_reply(':', 0) &&
                      is_nonnegative_integer_reply(':', kLegalIntegerReply) &&
                      !is_nonnegative_integer_reply(':', -1) &&
                      !is_nonnegative_integer_reply('+', 0) &&
                      !is_nonnegative_integer_reply('$', 0) &&
                      !is_nonnegative_integer_reply('*', 2) &&
                      !is_nonnegative_integer_reply('-', 0));
  std::uint32_t run_total = 0;
  expect_selftest(&failures, "zero measured reps",
                  !measured_run_total(0, 0, &run_total) &&
                      !measured_run_total(3, 0, &run_total));
  expect_selftest(&failures, "legal run total",
                  measured_run_total(0, 1, &run_total) && run_total == 1 &&
                      measured_run_total(2, kMeasuredWarmup, &run_total) &&
                      run_total == kLegalRunTotal);
  expect_selftest(
      &failures, "run total overflow",
      !measured_run_total(std::numeric_limits<std::uint32_t>::max(), 1,
                          &run_total) &&
          !measured_run_total(1, std::numeric_limits<std::uint32_t>::max(),
                              &run_total) &&
          !measured_run_total(std::numeric_limits<std::uint32_t>::max(),
                              std::numeric_limits<std::uint32_t>::max(),
                              &run_total));
  failures += run_bitmap_selftest();

  if (failures != 0) {
    mpmc_bench::print(stdout, "resp_bench: selftest failed: {} check(s)\n",
                      failures);
    return 1;
  }
  mpmc_bench::print(stdout, "resp_bench: selftest ok\n");
  return 0;
}

void append_lpush(std::string *out, const std::string &list,
                  const std::string &payload) {
  *out += "*3\r\n$5\r\nLPUSH\r\n";
  *out += '$';
  *out += std::to_string(list.size());
  *out += "\r\n";
  *out += list;
  *out += "\r\n";
  *out += '$';
  *out += std::to_string(payload.size());
  *out += "\r\n";
  *out += payload;
  *out += "\r\n";
}

void append_command(std::string *out, const std::vector<std::string> &args) {
  *out += '*';
  *out += std::to_string(args.size());
  *out += "\r\n";
  for (const std::string &arg : args) {
    *out += '$';
    *out += std::to_string(arg.size());
    *out += "\r\n";
    *out += arg;
    *out += "\r\n";
  }
}

/* ------------------------------------------------------------------ */
/* Worker roles.                                                       */

void fill_producer_payload(const options &opts, u64 sequence,
                           std::vector<std::uint8_t> *payload) {
  if (opts.payload < sizeof(mpmc_bench::message_header)) {
    return;
  }
  if (opts.verify == "full") {
    mpmc_bench::fill_message(
        payload->data(), opts.payload,
        {static_cast<std::uint32_t>(opts.index), sequence});
  } else {
    mpmc_bench::fill_header(payload->data(),
                            {static_cast<std::uint32_t>(opts.index), sequence});
  }
}

auto read_nonnegative_reply(redis_connection *connection, std::int64_t *value,
                            const char *error) -> bool {
  char kind = 0;
  if (!connection->read_reply(&kind, value, nullptr) ||
      !is_nonnegative_integer_reply(kind, *value)) {
    mpmc_bench::print(stderr, "resp_bench: {}\n", error);
    return false;
  }
  return true;
}

auto wait_for_window(redis_connection *connection, const options &opts,
                     std::int64_t *length) -> bool {
  while (exceeds_window(*length, opts.window)) {
    /* Backpressure: do not let the Redis list grow without bound. */
    std::string poll;
    append_command(&poll, {"LLEN", opts.list});
    if (!connection->send(poll)) {
      return false;
    }
    if (!read_nonnegative_reply(connection, length, "LLEN poll failed")) {
      return false;
    }
    if (exceeds_window(*length, opts.window)) {
      std::this_thread::sleep_for(std::chrono::microseconds(kPollSleepUs));
    }
  }
  return true;
}

auto worker_producer(const options &opts) -> int {
  redis_connection connection;
  if (!connection.connect_unix(opts.socket_path)) {
    return 3;
  }
  const std::uint8_t ready = 1;
  std::uint8_t start_flag = 0;
  if (!mpmc_bench::write_all(3, &ready, 1) ||
      !mpmc_bench::read_all(4, &start_flag, 1)) {
    return 4;
  }
  std::vector<std::uint8_t> payload(static_cast<std::size_t>(opts.payload));
  u64 sent = 0;
  while (sent < opts.count) {
    const u64 batch = std::min<u64>(opts.batch, opts.count - sent);
    std::string out;
    if (!producer_buffer_fits(batch, opts.payload)) {
      mpmc_bench::print(stderr, "resp_bench: batch buffer overflows size_t\n");
      return 2;
    }
    out.reserve(static_cast<std::size_t>(batch) *
                (opts.payload + kFrameOverhead));
    for (u64 i = 0; i < batch; ++i) {
      fill_producer_payload(opts, sent + i, &payload);
      append_lpush(
          &out, opts.list,
          // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): wire bytes are an object representation
          std::string(reinterpret_cast<char *>(payload.data()),
                      static_cast<std::size_t>(opts.payload)));
    }
    append_command(&out, {"LLEN", opts.list});
    if (!connection.send(out)) {
      return kProducerExit;
    }
    for (u64 i = 0; i < batch; ++i) {
      std::int64_t integer = 0;
      if (!read_nonnegative_reply(&connection, &integer, "LPUSH failed")) {
        return kProducerExit;
      }
    }
    std::int64_t length = 0;
    if (!read_nonnegative_reply(&connection, &length, "LLEN failed")) {
      return kProducerExit;
    }
    sent += batch;
    if (!wait_for_window(&connection, opts, &length)) {
      return kProducerExit;
    }
  }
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

struct consumer_accounting {
  std::vector<std::uint8_t> bitmap;
  std::vector<u64> counts;
  u64 received = 0;
  u64 duplicates = 0;
  u64 errors = 0;
};

void account_message(const options &opts, const std::string &message,
                     consumer_accounting *state) {
  if (message.size() != opts.payload) {
    ++state->errors;
    return;
  }
  if (opts.payload != 0) {
    mpmc_bench::message_header header{};
    bool succeeded = mpmc_bench::read_message_header(
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): wire bytes are an object representation
        reinterpret_cast<const std::uint8_t *>(message.data()), message.size(),
        &header);
    if (succeeded && opts.verify == "full") {
      succeeded = mpmc_bench::verify_message(
          // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): wire bytes are an object representation
          reinterpret_cast<const std::uint8_t *>(message.data()),
          message.size(), {header.producer, header.sequence});
    }
    if (!succeeded || header.producer >= opts.producers ||
        header.sequence >= opts.per_producer) {
      ++state->errors;
      return;
    }
    const u64 bit =
        static_cast<u64>(header.producer) * opts.per_producer + header.sequence;
    const auto mask = static_cast<std::uint8_t>(1U << (bit & 7U));
    if ((state->bitmap[bit >> 3U] & mask) != 0) {
      ++state->duplicates;
    } else {
      state->bitmap[bit >> 3U] |= mask;
    }
    ++state->counts[header.producer];
  }
  ++state->received;
}

auto receive_batch(redis_connection *connection, const options &opts,
                   consumer_accounting *state, std::string *payload) -> bool {
  const u64 batch = std::min<u64>(opts.batch, opts.quota - state->received);
  std::string request;
  request.reserve(static_cast<std::size_t>(batch) * kRequestReservePerItem);
  for (u64 i = 0; i < batch; ++i) {
    append_command(&request, {"RPOP", opts.list});
  }
  if (!connection->send(request)) {
    ++state->errors;
    return false;
  }
  u64 got = 0;
  for (u64 i = 0; i < batch; ++i) {
    bool nil = false;
    if (!connection->read_lpop(payload, &nil)) {
      ++state->errors;
      return false;
    }
    if (nil) {
      continue;
    }
    ++got;
    account_message(opts, *payload, state);
    if (state->errors != 0) {
      return false;
    }
  }
  if (got < batch && got == 0) {
    /* Drain anything still queued by the remainder of the batch before
     * blocking: the RPOP commands already sent may still have returned
     * nil because the list was momentarily empty. */
    std::string brpop;
    append_command(&brpop, {"BRPOP", opts.list, "0"});
    if (!connection->send(brpop)) {
      ++state->errors;
      return false;
    }
    bool timeout = false;
    if (!connection->read_brpop(payload, &timeout) || timeout) {
      ++state->errors;
      return false;
    }
    account_message(opts, *payload, state);
    if (state->errors != 0) {
      return false;
    }
  }
  return true;
}

auto write_consumer_bitmap(const options &opts,
                           const consumer_file_header &header,
                           const consumer_accounting &state) -> bool {
  gsl::owner<FILE *> file = std::fopen(opts.bitmap.c_str(), "wb");
  if (file == nullptr) {
    mpmc_bench::print(stderr, "resp_bench: cannot write bitmap {}: {}\n",
                      opts.bitmap, mpmc_bench::error_text(errno));
    return false;
  }
  bool write_ok =
      std::fwrite(&header, sizeof(header), 1, file) == 1 &&
      write_binary(file, state.counts.data(), state.counts.size() * sizeof(u64),
                   true) &&
      write_binary(file, state.bitmap.data(), state.bitmap.size(), true);
  if (std::ferror(file) != 0) {
    write_ok = false;
  }
  if (std::fclose(file) != 0) {
    write_ok = false;
  }
  if (!write_ok) {
    mpmc_bench::print(stderr, "resp_bench: failed to write bitmap {}\n",
                      opts.bitmap);
  }
  return write_ok;
}

auto worker_consumer(const options &opts) -> int {
  redis_connection connection;
  if (!connection.connect_unix(opts.socket_path)) {
    return 3;
  }
  const std::uint8_t ready = 1;
  std::uint8_t start_flag = 0;
  if (!mpmc_bench::write_all(3, &ready, 1) ||
      !mpmc_bench::read_all(4, &start_flag, 1)) {
    return 4;
  }
  u64 total = 0;
  if (!checked_mul(static_cast<u64>(opts.producers), opts.per_producer,
                   &total)) {
    mpmc_bench::print(stderr, "resp_bench: message count overflows u64\n");
    return 2;
  }
  const u64 total_bits = opts.payload == 0 ? 0 : total;
  std::size_t bitmap_bytes = 0;
  if (!bitmap_bytes_for(total_bits, &bitmap_bytes)) {
    mpmc_bench::print(stderr, "resp_bench: bitmap size overflows\n");
    return 2;
  }
  consumer_accounting state;
  state.bitmap.assign(bitmap_bytes, 0);
  state.counts.assign(opts.producers, 0);
  std::string payload;

  while (state.received < opts.quota) {
    if (!receive_batch(&connection, opts, &state, &payload)) {
      break;
    }
  }

  const double end_time = mpmc_bench::now_seconds();
  if (!opts.bitmap.empty()) {
    consumer_file_header header{};
    header.magic = kConsumerFileMagic;
    header.producers = opts.producers;
    header.per_producer = opts.per_producer;
    header.count = state.received;
    header.duplicates = state.duplicates;
    header.errors = state.errors;
    header.end_time = end_time;
    if (!write_consumer_bitmap(opts, header, state)) {
      return kConsumerWriteExit;
    }
  }
  return (state.errors == 0 && state.duplicates == 0) ? 0
                                                      : kConsumerMismatchExit;
}

/* ------------------------------------------------------------------ */
/* Orchestrator helpers.                                               */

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
    buffer.at(static_cast<std::size_t>(length)) = '\0';
    return {buffer.data()};
  }
  return {};
#else
  return {};
#endif
}

struct child_handle {
  // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <sys/types.h> to pid_t
  pid_t pid = -1;
  int ready_fd = -1;
  int start_fd = -1;
};

void set_cloexec(int descriptor) {
  // NOLINTNEXTLINE(misc-include-cleaner, cppcoreguidelines-pro-type-vararg, hicpp-vararg): macOS SDK header model does not map <fcntl.h> to fcntl/F_GETFD; fcntl is variadic by POSIX
  const int flags = fcntl(descriptor, F_GETFD);
  if (flags >= 0) {
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg, hicpp-vararg): fcntl is variadic by POSIX
    fcntl(
        // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <fcntl.h> to F_SETFD
        descriptor, F_SETFD,
        // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <fcntl.h> to FD_CLOEXEC
        static_cast<unsigned>(flags) | static_cast<unsigned>(FD_CLOEXEC));
  }
}

auto spawn_worker(const std::string &self,
                  const std::vector<std::string> &args) -> child_handle {
  std::array<int, 2> ready_pipe = {-1, -1};
  std::array<int, 2> start_pipe = {-1, -1};
  if (pipe(ready_pipe.data()) != 0 || pipe(start_pipe.data()) != 0) {
    die("pipe failed: {}", mpmc_bench::error_text(errno));
  }
  set_cloexec(ready_pipe[0]);
  set_cloexec(ready_pipe[1]);
  set_cloexec(start_pipe[0]);
  set_cloexec(start_pipe[1]);
  std::vector<std::string> arguments;
  arguments.reserve(2 + args.size());
  arguments.push_back(self);
  arguments.emplace_back("--worker=1");
  for (const std::string &argument : args) {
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
    die("fork failed: {}", mpmc_bench::error_text(errno));
  }
  if (pid == 0) {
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
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg, hicpp-vararg): fcntl is variadic by POSIX
    fcntl(3, F_SETFD, 0);
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg, hicpp-vararg): fcntl is variadic by POSIX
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
  // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <poll.h> to poll
  const int ready = poll(&poller, 1, timeout_ms);
  if (ready <= 0) {
    return false;
  }
  const ssize_t got = read(descriptor, byte, 1);
  return got == 1;
}

struct wait_state {
  std::vector<bool> reaped;
  std::size_t remaining = 0;
  bool all_zero = true;
};

void reap_children(std::vector<child_handle> *children, wait_state *state,
                   int *first_bad) {
  for (std::size_t i = 0; i < children->size(); ++i) {
    if (state->reaped[i]) {
      continue;
    }
    int status = 0;
    const pid_t result = waitpid((*children)[i].pid, &status, WNOHANG);
    if (result == (*children)[i].pid) {
      state->reaped[i] = true;
      --state->remaining;
      if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        state->all_zero = false;
        if (first_bad != nullptr && *first_bad == 0) {
          *first_bad = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
        }
      }
    }
  }
}

void kill_remaining(std::vector<child_handle> *children, wait_state *state,
                    int *first_bad) {
  for (std::size_t i = 0; i < children->size(); ++i) {
    if (!state->reaped[i]) {
      // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <signal.h> to SIGKILL
      kill((*children)[i].pid, SIGKILL);
      waitpid((*children)[i].pid, nullptr, 0);
    }
  }
  state->all_zero = false;
  if (first_bad != nullptr && *first_bad == 0) {
    *first_bad = -2;
  }
  state->remaining = 0;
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

auto wait_children(std::vector<child_handle> *children, int timeout_ms,
                   int *first_bad) -> bool {
  wait_state state;
  state.reaped.assign(children->size(), false);
  state.remaining = children->size();
  const u64 deadline =
      mpmc_bench::now_nanos() + static_cast<u64>(timeout_ms) * 1000000ULL;
  bool killed = false;
  while (state.remaining != 0) {
    reap_children(children, &state, first_bad);
    if (state.remaining == 0) {
      break;
    }
    if (!killed && mpmc_bench::now_nanos() >= deadline) {
      kill_remaining(children, &state, first_bad);
      killed = true;
    }
    std::this_thread::sleep_for(std::chrono::microseconds(kReapSleepUs));
  }
  close_child_fds(children);
  return state.all_zero;
}

struct aggregate {
  bool ok = false;
  u64 count = 0;
  u64 duplicates = 0;
  u64 errors = 0;
  double end_time = 0.0;
  std::string error;
};

auto read_consumer_file(const options &opts, std::uint32_t rep,
                        std::uint32_t consumer_index,
                        std::vector<std::uint8_t> *combined,
                        std::vector<u64> *totals,
                        consumer_file_header *header_out) -> std::string {
  std::array<char, kBitmapPathBytes> path{};
  mpmc_bench::copy_text(
      std::format("{}/rep{}.c{}.bin", opts.work_dir, rep, consumer_index),
      path.data(), path.size());
  gsl::owner<FILE *> file = std::fopen(path.data(), "rb");
  if (file == nullptr) {
    return "missing consumer bitmap";
  }
  consumer_file_header header{};
  if (std::fread(&header, sizeof(header), 1, file) != 1 ||
      std::ferror(file) != 0 || header.magic != kConsumerFileMagic) {
    (void)std::fclose(file);
    return "bad consumer header";
  }
  std::vector<u64> counts(opts.producers, 0);
  const std::size_t count_items =
      counts.empty()
          ? 0
          : std::fread(counts.data(), sizeof(u64), counts.size(), file);
  if (count_items != counts.size() || std::ferror(file) != 0) {
    (void)std::fclose(file);
    return "truncated counts";
  }
  if (!combined->empty()) {
    std::vector<std::uint8_t> local(combined->size(), 0);
    /* The header and count reads above established the stream position.
     * A short bitmap read is a truncated record; a read error is reported
     * by ferror.  Neither is an acceptable fixed-layout outcome. */
    const std::size_t bitmap_items =
        std::fread(local.data(), 1, local.size(), file);
    if (bitmap_items != local.size() || std::ferror(file) != 0) {
      (void)std::fclose(file);
      return "truncated bitmap";
    }
    for (std::size_t i = 0; i < combined->size(); ++i) {
      (*combined)[i] |= local[i];
    }
  }
  /* A valid record ends exactly after its bitmap.  Probe the stream state
   * instead of assuming the fixed layout consumed the whole file. */
  const int trailing = std::fgetc(file);
  const bool probe_failed = trailing == EOF && std::ferror(file) != 0;
  if (trailing != EOF || probe_failed) {
    (void)std::fclose(file);
    return probe_failed ? "bitmap read error" : "trailing bytes";
  }
  (void)std::fclose(file);
  *header_out = header;
  for (std::uint32_t producer_index = 0; producer_index < opts.producers;
       ++producer_index) {
    (*totals)[producer_index] += counts[producer_index];
  }
  return {};
}

auto check_bitmap_totals(const options &opts, u64 total,
                         const aggregate &result,
                         const std::vector<u64> &totals) -> std::string {
  if (result.count != total) {
    return "consumer count mismatch";
  }
  if (opts.payload == 0) {
    return {};
  }
  for (std::uint32_t producer_index = 0; producer_index < opts.producers;
       ++producer_index) {
    if (totals[producer_index] != opts.per_producer) {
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

auto read_bitmaps(const options &opts, std::uint32_t rep) -> aggregate {
  aggregate result;
  result.ok = true;
  u64 total = 0;
  if (!checked_mul(static_cast<u64>(opts.producers), opts.per_producer,
                   &total)) {
    result.ok = false;
    result.error = "message count overflows";
    return result;
  }
  const u64 total_bits = opts.payload == 0 ? 0 : total;
  std::size_t bitmap_bytes = 0;
  if (!bitmap_bytes_for(total_bits, &bitmap_bytes)) {
    result.ok = false;
    result.error = "bitmap size overflows";
    return result;
  }
  std::vector<std::uint8_t> combined(bitmap_bytes, 0);
  std::vector<u64> totals(opts.producers, 0);
  for (std::uint32_t consumer_index = 0; consumer_index < opts.consumers;
       ++consumer_index) {
    consumer_file_header header{};
    const std::string error = read_consumer_file(opts, rep, consumer_index,
                                                 &combined, &totals, &header);
    if (!error.empty()) {
      result.ok = false;
      result.error = error;
      break;
    }
    result.count += header.count;
    result.duplicates += header.duplicates;
    result.errors += header.errors;
    result.end_time = std::max(result.end_time, header.end_time);
  }
  if (!result.ok) {
    return result;
  }
  std::string error = check_bitmap_totals(opts, total, result, totals);
  if (!error.empty()) {
    result.ok = false;
    result.error = error;
    return result;
  }
  error = check_bitmap_coverage(opts, total_bits, combined);
  if (!error.empty()) {
    result.ok = false;
    result.error = error;
    return result;
  }
  if (result.duplicates != 0 || result.errors != 0) {
    result.ok = false;
    result.error = "verification errors";
  }
  return result;
}

void expect_bitmap(int *failures, const char *name, bool succeeded) {
  if (!succeeded) {
    mpmc_bench::print(stderr, "selftest FAIL: {}\n", name);
    ++*failures;
  }
}

struct record_flags {
  bool header_ok;
  bool counts_ok;
  bool bitmap_ok;
  bool trailing;
};

auto write_bitmap_record(const std::string &dir, const char *name,
                         record_flags flags) -> bool {
  const std::string path = dir + "/" + name;
  gsl::owner<FILE *> file = std::fopen(path.c_str(), "wb");
  if (file == nullptr) {
    return false;
  }
  const consumer_file_header record{kConsumerFileMagic, 1, 1, 1, 0, 0, 0.0};
  const std::uint64_t count_value = 1;
  const std::uint8_t bitmap_value = 0x01;
  bool succeeded = true;
  if (flags.header_ok) {
    succeeded = std::fwrite(&record, sizeof(record), 1, file) == 1;
  } else {
    succeeded = std::fwrite(&record, 1, 3, file) == 3;
  }
  if (succeeded && flags.counts_ok) {
    succeeded = std::fwrite(&count_value, sizeof(count_value), 1, file) == 1;
  }
  if (succeeded && flags.bitmap_ok) {
    succeeded = std::fwrite(&bitmap_value, 1, 1, file) == 1;
  }
  if (succeeded && flags.trailing) {
    const std::uint8_t extra = 0;
    succeeded = std::fwrite(&extra, 1, 1, file) == 1;
  }
  if (std::fclose(file) != 0) {
    succeeded = false;
  }
  return succeeded;
}

auto run_bitmap_selftest() -> int {
  int failures = 0;
  std::array<char, kPathBufferBytes> template_path{};
  // The selftest runs before any benchmark worker exists, so the host
  // environment is read single-threaded.
  // NOLINTNEXTLINE(concurrency-mt-unsafe): selftest runs before worker start.
  const char *base = std::getenv("TEST_TMPDIR");
  if (base == nullptr) {
    // NOLINTNEXTLINE(concurrency-mt-unsafe): selftest runs before worker start.
    base = std::getenv("TMPDIR");
  }
  if (base == nullptr) {
    base = "/tmp";
  }
  mpmc_bench::copy_text(std::format("{}/mpmc-bitmap-selftest.XXXXXX", base),
                        template_path.data(), template_path.size());
  char *directory = ::mkdtemp(template_path.data());
  if (directory == nullptr) {
    expect_bitmap(&failures, "create temporary directory", false);
    return failures;
  }
  const std::string dir(directory);
  options opts;
  opts.work_dir = dir;
  opts.producers = 1;
  opts.consumers = 1;
  opts.payload = kDefaultPayload;
  opts.per_producer = 1;
  if (!write_bitmap_record(dir, "rep0.c0.bin", {true, true, true, false})) {
    expect_bitmap(&failures, "write valid record", false);
    return failures;
  }
  const aggregate valid = read_bitmaps(opts, 0);
  expect_bitmap(&failures, "valid record accepted",
                valid.ok && valid.error.empty() && valid.count == 1 &&
                    valid.duplicates == 0 && valid.errors == 0);
  if (!write_bitmap_record(dir, "rep0.c0.bin", {true, true, false, false})) {
    expect_bitmap(&failures, "write truncated bitmap", false);
    return failures;
  }
  const aggregate truncated_bitmap = read_bitmaps(opts, 0);
  expect_bitmap(&failures, "truncated bitmap rejected",
                !truncated_bitmap.ok &&
                    truncated_bitmap.error == "truncated bitmap");
  if (!write_bitmap_record(dir, "rep0.c0.bin", {true, false, false, false})) {
    expect_bitmap(&failures, "write truncated counts", false);
    return failures;
  }
  const aggregate truncated_counts = read_bitmaps(opts, 0);
  expect_bitmap(&failures, "truncated counts rejected",
                !truncated_counts.ok &&
                    truncated_counts.error == "truncated counts");
  if (!write_bitmap_record(dir, "rep0.c0.bin", {false, false, false, false})) {
    expect_bitmap(&failures, "write truncated header", false);
    return failures;
  }
  const aggregate truncated_header = read_bitmaps(opts, 0);
  expect_bitmap(&failures, "truncated header rejected",
                !truncated_header.ok &&
                    truncated_header.error == "bad consumer header");
  if (!write_bitmap_record(dir, "rep0.c0.bin", {true, true, true, true})) {
    expect_bitmap(&failures, "write trailing byte", false);
    return failures;
  }
  const aggregate trailing = read_bitmaps(opts, 0);
  expect_bitmap(&failures, "trailing byte rejected",
                !trailing.ok && trailing.error == "trailing bytes");
  (void)std::remove((dir + "/rep0.c0.bin").c_str());
  (void)::rmdir(dir.c_str());
  return failures;
}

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

struct run_result {
  bool ok = false;
  bool warmup = false;
  double seconds = 0.0;
  u64 messages = 0;
  std::string error;
};

void spawn_producers(const std::string &self, const options &opts,
                     std::vector<child_handle> *children) {
  for (std::uint32_t producer_index = 0; producer_index < opts.producers;
       ++producer_index) {
    children->push_back(spawn_worker(
        self,
        {"--role=producer", "--socket=" + opts.socket_path,
         "--list=" + opts.list, "--payload=" + std::to_string(opts.payload),
         "--count=" + std::to_string(opts.per_producer),
         "--producers=" + std::to_string(opts.producers),
         "--window=" + std::to_string(opts.window),
         "--batch=" + std::to_string(opts.batch), "--verify=" + opts.verify,
         "--index=" + std::to_string(producer_index)}));
  }
}

struct consumer_spawn {
  u64 total;
  std::uint32_t rep;
};

void spawn_consumers(const std::string &self, const options &opts,
                     consumer_spawn spec, std::vector<child_handle> *children) {
  const u64 total = spec.total;
  const std::uint32_t rep = spec.rep;
  for (std::uint32_t consumer_index = 0; consumer_index < opts.consumers;
       ++consumer_index) {
    const u64 quota = total / opts.consumers +
                      (consumer_index < total % opts.consumers ? 1 : 0);
    std::array<char, kBitmapPathBytes> bitmap{};
    mpmc_bench::copy_text(
        std::format("{}/rep{}.c{}.bin", opts.work_dir, rep, consumer_index),
        bitmap.data(), bitmap.size());
    children->push_back(spawn_worker(
        self,
        {"--role=consumer", "--socket=" + opts.socket_path,
         "--list=" + opts.list, "--payload=" + std::to_string(opts.payload),
         "--quota=" + std::to_string(quota),
         "--producers=" + std::to_string(opts.producers),
         "--per-producer=" + std::to_string(opts.per_producer),
         "--batch=" + std::to_string(opts.batch), "--verify=" + opts.verify,
         "--bitmap=" + std::string(bitmap.data())}));
  }
}

auto start_children(std::vector<child_handle> *children, int timeout_ms,
                    double *start_time) -> bool {
  bool all_ready = true;
  for (const child_handle &child : *children) {
    std::uint8_t byte = 0;
    if (!read_byte_with_timeout(child.ready_fd, &byte, timeout_ms) ||
        byte != 1) {
      all_ready = false;
      break;
    }
  }
  *start_time = mpmc_bench::now_seconds();
  if (all_ready) {
    const std::uint8_t start_flag = 1;
    for (const child_handle &child : *children) {
      if (!mpmc_bench::write_all(child.start_fd, &start_flag, 1)) {
        all_ready = false;
      }
    }
  }
  for (child_handle &child : *children) {
    if (child.start_fd >= 0) {
      close(child.start_fd);
      child.start_fd = -1;
    }
  }
  return all_ready;
}

auto run_once(const std::string &self, const options &opts, std::uint32_t rep,
              bool warmup) -> run_result {
  run_result result;
  result.warmup = warmup;
  /* Parse rejects these; keep the division and producer loop safe if a future
   * caller constructs options directly. */
  if (opts.producers == 0 || opts.consumers == 0 || opts.batch == 0) {
    result.error = "invalid worker geometry";
    return result;
  }
  u64 total = 0;
  if (!checked_mul(static_cast<u64>(opts.producers), opts.per_producer,
                   &total)) {
    result.error = "message count overflows";
    return result;
  }
  result.messages = total;

  {
    redis_connection connection;
    if (!connection.connect_unix(opts.socket_path) ||
        !connection.reset_list(opts.list)) {
      result.error = "redis DEL reset failed";
      return result;
    }
  }

  std::vector<child_handle> children;
  children.reserve(static_cast<std::size_t>(opts.producers) + opts.consumers);
  spawn_producers(self, opts, &children);
  spawn_consumers(self, opts, {total, rep}, &children);

  double start = 0.0;
  const bool all_ready = start_children(&children, 60000, &start);
  int first_bad = 0;
  const bool all_zero = wait_children(&children, 600000, &first_bad);
  const aggregate counts = read_bitmaps(opts, rep);
  const double end =
      counts.end_time > start ? counts.end_time : mpmc_bench::now_seconds();
  result.seconds = end - start;
  if (!all_ready) {
    result.error = "worker not ready";
  } else if (!all_zero) {
    result.error = "worker exit status " + std::to_string(first_bad);
  } else if (!counts.ok) {
    result.error = counts.error;
  } else {
    result.ok = true;
  }
  return result;
}

struct parse_outputs {
  bool *orchestrator;
  bool *help;
};

struct option_pair {
  std::string argument;
  std::string value;
};

auto parse_u64_option(const option_pair &option) -> u64 {
  u64 parsed = 0;
  if (!parse_u64(option.value.c_str(), &parsed)) {
    die("bad number for {}", option.argument);
  }
  return parsed;
}

/* Options that feed 32-bit counters must round-trip through uint32_t;
 * reject an oversized value before narrowing it. */
auto parse_u32_option(const option_pair &option) -> std::uint32_t {
  const u64 parsed = parse_u64_option(option);
  if (parsed > std::numeric_limits<std::uint32_t>::max()) {
    die("{} exceeds the 32-bit option range", option.argument);
  }
  return static_cast<std::uint32_t>(parsed);
}

auto apply_worker_option(options *opts, parse_outputs outputs,
                         const option_pair &option) -> bool {
  if (option.argument == "--worker") {
    opts->worker = option.value;
    *outputs.orchestrator = false;
    return true;
  }
  if (option.argument == "--role") {
    opts->worker = option.value;
    return true;
  }
  return false;
}

auto apply_count64_option(options *opts, const option_pair &option) -> bool {
  if (option.argument == "--payload") {
    opts->payload = parse_u64_option(option);
  } else if (option.argument == "--count" || option.argument == "--messages") {
    opts->count = parse_u64_option(option);
  } else if (option.argument == "--quota") {
    /* 64-bit: an orchestrator-computed share of a large run must fit even
     * when producers * count exceeds uint32_t.  Zero is a valid idle
     * consumer. */
    opts->quota = parse_u64_option(option);
  } else if (option.argument == "--window") {
    opts->window = parse_u64_option(option);
  } else if (option.argument == "--batch") {
    opts->batch = parse_u64_option(option);
  } else if (option.argument == "--per-producer") {
    opts->per_producer = parse_u64_option(option);
  } else {
    return false;
  }
  return true;
}

auto apply_count32_option(options *opts, const option_pair &option) -> bool {
  if (option.argument == "--producers") {
    opts->producers = parse_u32_option(option);
  } else if (option.argument == "--consumers") {
    opts->consumers = parse_u32_option(option);
  } else if (option.argument == "--reps") {
    opts->reps = parse_u32_option(option);
  } else if (option.argument == "--warmup") {
    opts->warmup = parse_u32_option(option);
  } else if (option.argument == "--index") {
    opts->index = parse_u32_option(option);
  } else {
    return false;
  }
  return true;
}

auto apply_string_option(options *opts, const option_pair &option) -> bool {
  if (option.argument == "--socket") {
    opts->socket_path = option.value;
  } else if (option.argument == "--list") {
    opts->list = option.value;
  } else if (option.argument == "--verify") {
    opts->verify = option.value;
  } else if (option.argument == "--work-dir") {
    opts->work_dir = option.value;
  } else if (option.argument == "--json") {
    opts->json = option.value;
  } else if (option.argument == "--label") {
    opts->label = option.value;
  } else if (option.argument == "--bitmap") {
    opts->bitmap = option.value;
  } else if (option.argument == "--server-version") {
    opts->server_version = option.value;
  } else {
    return false;
  }
  return true;
}

auto parse(int argc, char **argv, parse_outputs outputs) -> options {
  options opts;
  *outputs.orchestrator = true;
  *outputs.help = false;
  const std::span<char *> arguments(argv, static_cast<std::size_t>(argc));
  for (std::size_t i = 1; i < arguments.size(); ++i) {
    std::string argument = arguments[i];
    std::string value;
    const std::size_t equals_position = argument.find('=');
    if (equals_position != std::string::npos) {
      value = argument.substr(equals_position + 1);
      argument = argument.substr(0, equals_position);
    } else if (i + 1 < arguments.size()) {
      value = arguments[++i];
    }
    const option_pair option{argument, value};
    if (apply_worker_option(&opts, outputs, option) ||
        apply_count64_option(&opts, option) ||
        apply_count32_option(&opts, option) ||
        apply_string_option(&opts, option)) {
      continue;
    }
    if (option.argument == "--help" || option.argument == "-h") {
      mpmc_bench::print(
          stdout, "usage: resp_bench --socket PATH [--producers N] "
                  "[--consumers N] [--payload N] [--count N] [--reps N] "
                  "[--warmup N] [--window N] [--batch N] [--json FILE]\n");
      /* Help is terminal: `main` returns before starting a benchmark. */
      *outputs.help = true;
      return opts;
    }
    die("unknown argument {}", option.argument);
  }
  /* `--count 0` selects the default payload-sized count when orchestrating,
   * and `--quota 0` is a valid idle consumer when there are more consumers
   * than messages.  `--warmup 0` is valid.  Every other zero would stall or
   * divide by zero below, so reject it before any worker starts. */
  if (opts.producers == 0) {
    die("--producers must be at least 1");
  }
  if (opts.consumers == 0) {
    die("--consumers must be at least 1");
  }
  if (opts.batch == 0) {
    die("--batch must be at least 1");
  }
  if (opts.window == 0) {
    die("--window must be at least 1");
  }
  if (opts.reps == 0) {
    die("--reps must be at least 1");
  }
  /* Validate the run count once, before any worker starts: an overflowing
   * `warmup + reps` would otherwise wrap the orchestrator loop. */
  std::uint32_t run_total = 0;
  if (!measured_run_total(opts.warmup, opts.reps, &run_total)) {
    die("--warmup + --reps overflows the run counter");
  }
  /* 64-bit batch and payload are accepted, but a producer reserves
   * batch * (payload + kFrameOverhead) bytes and that product must not wrap a
   * size_t. */
  if (!producer_buffer_fits(opts.batch, opts.payload)) {
    die("--batch times (--payload + {}) overflows size_t", kFrameOverhead);
  }
  return opts;
}

void apply_orchestrator_defaults(options *opts) {
  if (opts->socket_path.empty()) {
    die("--socket is required");
  }
  if (opts->count == 0) {
    opts->count = opts->payload >= kLargePayloadThreshold ? kSmallPayloadCount
                                                          : kLargePayloadCount;
  }
  opts->per_producer = opts->count;
  if (opts->work_dir.empty()) {
    opts->work_dir = "bench-redis-work";
  }
  if (!ensure_dir(opts->work_dir)) {
    die("cannot create {}", opts->work_dir);
  }
}

void print_resp_header(const options &opts) {
  mpmc_bench::print(
      stdout,
      "resp_bench: redis P={} C={} payload={} count/producer={} window={} "
      "batch={} verify={} server={}\n",
      opts.producers, opts.consumers, opts.payload, opts.count, opts.window,
      opts.batch, opts.verify, opts.server_version);
}

void print_resp_run(const options &opts, const run_result &result,
                    std::uint32_t rep, bool warmup) {
  const double rate =
      result.seconds > 0.0
          ? static_cast<double>(result.messages) / result.seconds
          : 0.0;
  mpmc_bench::print(
      stdout, "run {}{}: {} {:.6f} s  {:.2f} M msg/s  {:.3f} GiB/s  {}\n", rep,
      warmup ? " (warmup)" : "", result.ok ? "ok" : "FAIL", result.seconds,
      rate / kMicrosecondsPerSecond,
      rate * static_cast<double>(opts.payload) / kBytesPerGiB, result.error);
  (void)std::fflush(stdout);
}

void run_resp_reps(const std::string &self, const options &opts,
                   std::vector<run_result> *runs, std::vector<double> *rates,
                   std::size_t *failures) {
  for (std::uint32_t rep = 0; rep < opts.warmup + opts.reps; ++rep) {
    const bool warmup = rep < opts.warmup;
    const std::uint32_t measured_rep = warmup ? 0 : rep - opts.warmup;
    const run_result result = run_once(self, opts, measured_rep, warmup);
    runs->push_back(result);
    print_resp_run(opts, result, rep, warmup);
    if (!warmup) {
      if (result.ok) {
        rates->push_back(result.seconds > 0.0
                             ? static_cast<double>(result.messages) /
                                   result.seconds
                             : 0.0);
      } else {
        ++*failures;
      }
    }
  }
}

void print_resp_summary(const options &opts, const std::vector<double> &rates,
                        std::size_t failures) {
  const double med = median(rates);
  mpmc_bench::print(
      stdout,
      "summary redis {}P/{}C payload {} B: median {:.2f} M msg/s (min {:.2f}, "
      "max {:.2f}), {:.3f} GiB/s, failed {}/{}\n",
      opts.producers, opts.consumers, opts.payload,
      med / kMicrosecondsPerSecond,
      rates.empty() ? 0.0
                    : *std::min_element(rates.begin(), rates.end()) /
                          kMicrosecondsPerSecond,
      rates.empty() ? 0.0
                    : *std::max_element(rates.begin(), rates.end()) /
                          kMicrosecondsPerSecond,
      med * static_cast<double>(opts.payload) / kBytesPerGiB, failures,
      opts.reps);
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

auto write_resp_json(const options &opts, const std::vector<run_result> &runs,
                     const std::vector<double> &rates, double med) -> bool {
  if (opts.json.empty()) {
    return true;
  }
  gsl::owner<FILE *> file = std::fopen(opts.json.c_str(), "wb");
  if (file == nullptr) {
    mpmc_bench::print(stderr, "resp_bench: cannot write {}: {}\n", opts.json,
                      mpmc_bench::error_text(errno));
    return false;
  }
  artifact_writer writer(file);
  writer.write_raw("{\n  \"schema\": \"mpmc-shm-bench/1\",\n");
  writer.write_raw("  \"implementation\": \"redis\",\n");
  writer.write("  \"server_version\": \"{}\",\n",
               mpmc_bench::json_escape(opts.server_version));
  writer.write_raw("  \"mode\": \"throughput\",\n");
  writer.write("  \"producers\": {}, \"consumers\": {},\n", opts.producers,
               opts.consumers);
  writer.write("  \"payload_bytes\": {},\n", opts.payload);
  writer.write_raw("  \"commands\": \"LPUSH/RPOP+BRPOP\",\n");
  writer.write("  \"window\": {},\n", opts.window);
  writer.write("  \"batch\": {},\n", opts.batch);
  writer.write("  \"verify\": \"{}\",\n", opts.verify);
  writer.write("  \"host\": \"{}\",\n",
               mpmc_bench::json_escape(mpmc_bench::host_description()));
  writer.write_raw("  \"runs\": [\n");
  for (std::size_t i = 0; i < runs.size(); ++i) {
    const run_result &run = runs[i];
    const double rate = run.seconds > 0.0
                            ? static_cast<double>(run.messages) / run.seconds
                            : 0.0;
    writer.write("    {{\"rep\": {}, \"warmup\": {}, \"ok\": {}, "
                 "\"seconds\": {:.9g}, \"msg_per_s\": {:.9g}, \"error\": "
                 "\"{}\"}}{}\n",
                 i, run.warmup ? "true" : "false", run.ok ? "true" : "false",
                 run.seconds, rate, mpmc_bench::json_escape(run.error),
                 i + 1 == runs.size() ? "" : ",");
  }
  writer.write_raw("  ],\n");
  writer.write(
      "  \"summary\": {{\"msg_per_s_median\": {:.9g}, "
      "\"msg_per_s_min\": {:.9g}, \"msg_per_s_max\": {:.9g}, "
      "\"measured_runs\": {}, \"failed_runs\": {}}}\n",
      med, rates.empty() ? 0.0 : *std::min_element(rates.begin(), rates.end()),
      rates.empty() ? 0.0 : *std::max_element(rates.begin(), rates.end()),
      rates.size(), failed_run_count(runs));
  writer.write_raw("}\n");
  if (!writer.finish()) {
    mpmc_bench::print(stderr, "resp_bench: failed to write {}\n", opts.json);
    return false;
  }
  return true;
}

auto run_orchestrator(const options &input) -> int {
  options opts = input;
  apply_orchestrator_defaults(&opts);
  const std::string self = self_path();
  print_resp_header(opts);

  std::vector<run_result> runs;
  std::vector<double> rates;
  std::size_t failures = 0;
  run_resp_reps(self, opts, &runs, &rates, &failures);
  const double med = median(rates);
  print_resp_summary(opts, rates, failures);

  const bool json_ok = write_resp_json(opts, runs, rates, med);
  return failures == 0 && json_ok ? 0 : 1;
}

} /* namespace */

auto main(int argc, char **argv) -> int try {
  /* Run the parser checks before option parsing so the mode needs no
   * socket, no Redis server, and no benchmark arguments. */
  const std::span<char *> arguments(argv, static_cast<std::size_t>(argc));
  for (std::size_t i = 1; i < arguments.size(); ++i) {
    if (std::strcmp(arguments[i], "--selftest") == 0) {
      return run_selftest();
    }
  }
  bool orchestrator = true;
  bool help = false;
  options opts = parse(argc, argv, {&orchestrator, &help});
  if (help) {
    return 0;
  }
  if (orchestrator) {
    return run_orchestrator(opts);
  }
  if (opts.worker == "producer") {
    return worker_producer(opts);
  }
  if (opts.worker == "consumer") {
    return worker_consumer(opts);
  }
  die("unknown worker role {}", opts.worker);
  return 2;
} catch (const std::exception &e) {
  mpmc_bench::print(stderr, "resp_bench: uncaught exception: {}\n", e.what());
  return 1;
} catch (...) {
  mpmc_bench::print(stderr, "resp_bench: uncaught unknown exception\n");
  return 1;
}
