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
 *   clang++ -O3 -std=c++17 -I include bench/comparators/resp_bench.cpp \
 *       -lpthread -o .bench/build/resp_bench
 */
#include "../shm/bench_common.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <exception>
#include <limits>
// NOLINTNEXTLINE(modernize-deprecated-headers): PATH_MAX is a POSIX symbol that the include model maps from <limits.h>
#include <limits.h>
// NOLINTNEXTLINE(modernize-deprecated-headers): SIGKILL is a POSIX symbol that the include model maps from <signal.h>
#include <signal.h>
// NOLINTNEXTLINE(modernize-deprecated-headers): realpath is a POSIX symbol that the include model maps from <stdlib.h>
#include <stdlib.h>
#include <string>
#include <fcntl.h>
#include <poll.h>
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

// NOLINTNEXTLINE(cert-dcl50-cpp): intentional printf-style diagnostic helper
__attribute__((noreturn, format(printf, 1, 2))) void die(const char *format,
                                                         ...) {
  va_list args;
  va_start(args, format);
  (void)std::fprintf(stderr, "resp_bench: ");
  (void)std::vfprintf(stderr, format, args);
  (void)std::fprintf(stderr, "\n");
  va_end(args);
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
  if (bits > std::numeric_limits<u64>::max() - 7) {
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
  if (text[0] == '-') {
    if (text[1] < '0' || text[1] > '9') {
      return false;
    }
  } else if (text[0] < '0' || text[0] > '9') {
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
  explicit artifact_writer(FILE *file) : file_(file) {}
  artifact_writer(const artifact_writer &) = delete;
  auto operator=(const artifact_writer &) -> artifact_writer & = delete;
  ~artifact_writer() = default;

  // NOLINTNEXTLINE(cert-dcl50-cpp): intentional printf-style artifact writer
  __attribute__((format(printf, 2, 3))) void write(const char *format, ...) {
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
  FILE *file_;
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
  return ::mkdir(path.c_str(), 0700) == 0 || errno == EEXIST;
}

/* ------------------------------------------------------------------ */
/* RESP client.                                                        */

class redis_connection {
public:
  redis_connection() = default;

  /* Test seam: adopt an already-connected stream so `--selftest` can drive
   * the reply parser over a socket pair without a Redis server. */
  explicit redis_connection(int descriptor) : fd_(descriptor) {}

  ~redis_connection() { close(); }

  auto connect_unix(const std::string &path) -> bool {
    fd_ = ::socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd_ < 0) {
      (void)std::fprintf(stderr, "resp_bench: socket: %s\n",
                         mpmc_bench::error_text(errno).c_str());
      return false;
    }
    sockaddr_un address;
    std::memset(&address, 0, sizeof(address));
    address.sun_family = AF_UNIX;
    if (path.size() >= sizeof(address.sun_path)) {
      (void)std::fprintf(stderr, "resp_bench: socket path too long\n");
      return false;
    }
    std::memcpy(address.sun_path, path.c_str(), path.size() + 1);
    if (::connect(fd_, reinterpret_cast<sockaddr *>(&address),
                  sizeof(address)) != 0) {
      (void)std::fprintf(stderr, "resp_bench: connect(%s): %s\n", path.c_str(),
                         mpmc_bench::error_text(errno).c_str());
      return false;
    }
    int buffer = 4 * 1024 * 1024;
    setsockopt(fd_, SOL_SOCKET, SO_SNDBUF, &buffer, sizeof(buffer));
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
    std::size_t done = 0;
    while (done < length) {
      // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <sys/types.h> to ssize_t
      const ssize_t written = ::write(fd_, data + done, length - done);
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
      const char character = buffer_[begin_++];
      if (character == '\0') {
        /* A NUL byte cannot appear in a RESP protocol line; accepting it
         * would let a truncated or desynchronised stream look valid. */
        return false;
      }
      if (character == '\r') {
        if (begin_ == end_ && !fill()) {
          return false;
        }
        if (buffer_[begin_] != '\n') {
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
    std::size_t done = 0;
    start_frame();
    while (done < length) {
      if (begin_ != end_) {
        const std::size_t available = end_ - begin_;
        const std::size_t take = std::min(available, length - done);
        std::memcpy(out + done, buffer_.data() + begin_, take);
        begin_ += take;
        done += take;
        continue;
      }
      if (!wait_readable()) {
        return false;
      }
      // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <sys/types.h> to ssize_t
      const ssize_t got = ::read(fd_, out + done, length - done);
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
    std::array<std::uint8_t, 4096> scratch{};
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
      std::int64_t value = 0;
      /* Validate the integer even when the caller discards it: a partial
       * conversion or trailing junk is a malformed reply. */
      if (!parse_protocol_length(line.c_str() + 1, &value)) {
        return false;
      }
      if (integer != nullptr) {
        *integer = value;
      }
      return true;
    }
    if (line[0] == '$') {
      std::int64_t length = 0;
      if (!parse_protocol_length(line.c_str() + 1, &length)) {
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
    if (!parse_protocol_length(line.c_str() + 1, &count)) {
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
    if (!parse_protocol_length(line.c_str() + 1, &length)) {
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
    encoded.reserve(64);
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
          mpmc_bench::now_nanos() + frame_deadline_ms_ * 1000000ULL;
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
      struct pollfd poller;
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
  std::array<char, 1U << 16U> buffer_{};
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

auto run_selftest() -> int {
  int failures = 0;
  const auto expect = [&failures](const char *name, bool succeeded) {
    if (!succeeded) {
      std::printf("resp_bench: selftest FAIL: %s\n", name);
      ++failures;
    }
  };

  expect("integer reply",
         selftest_parse(":12345\r\n", [](redis_connection &channel) {
           char kind = 0;
           std::int64_t value = 0;
           return channel.read_reply(&kind, &value, nullptr) && kind == ':' &&
                  value == 12345;
         }));
  expect("integer reply without output",
         selftest_parse(":-42\r\n", [](redis_connection &channel) {
           char kind = 0;
           return channel.read_reply(&kind, nullptr, nullptr) && kind == ':';
         }));
  expect("integer trailing junk",
         selftest_parse(":12x\r\n", [](redis_connection &channel) {
           char kind = 0;
           std::int64_t value = 0;
           return !channel.read_reply(&kind, &value, nullptr);
         }));
  expect("integer trailing junk without output",
         selftest_parse(":12x\r\n", [](redis_connection &channel) {
           char kind = 0;
           return !channel.read_reply(&kind, nullptr, nullptr);
         }));
  expect(
      "integer overflow",
      selftest_parse(":9223372036854775808\r\n", [](redis_connection &channel) {
        char kind = 0;
        std::int64_t value = 0;
        return !channel.read_reply(&kind, &value, nullptr);
      }));
  expect("simple string",
         selftest_parse("+OK\r\n", [](redis_connection &channel) {
           char kind = 0;
           return channel.read_reply(&kind, nullptr, nullptr) && kind == '+';
         }));
  expect("error string",
         selftest_parse("-ERR bad\r\n", [](redis_connection &channel) {
           char kind = 0;
           return channel.read_reply(&kind, nullptr, nullptr) && kind == '-';
         }));
  expect("bulk reply",
         selftest_parse("$5\r\nhello\r\n", [](redis_connection &channel) {
           char kind = 0;
           std::string bulk;
           return channel.read_reply(&kind, nullptr, &bulk) && kind == '$' &&
                  bulk == "hello";
         }));
  expect("bulk reply discarded",
         selftest_parse("$5\r\nhello\r\n", [](redis_connection &channel) {
           char kind = 0;
           return channel.read_reply(&kind, nullptr, nullptr) && kind == '$';
         }));
  expect("bulk nil", selftest_parse("$-1\r\n", [](redis_connection &channel) {
           char kind = 0;
           return channel.read_reply(&kind, nullptr, nullptr) && kind == '$';
         }));
  expect("bulk malformed negative",
         selftest_parse("$-2\r\n", [](redis_connection &channel) {
           char kind = 0;
           return !channel.read_reply(&kind, nullptr, nullptr);
         }));
  expect("bulk oversized",
         selftest_parse("$1073741825\r\n", [](redis_connection &channel) {
           char kind = 0;
           return !channel.read_reply(&kind, nullptr, nullptr);
         }));
  expect("bulk truncated terminator",
         selftest_parse("$5\r\nabc\r\n", [](redis_connection &channel) {
           char kind = 0;
           std::string bulk;
           return !channel.read_reply(&kind, nullptr, &bulk);
         }));
  expect("bulk wrong terminator",
         selftest_parse("$3\r\nabcXY", [](redis_connection &channel) {
           char kind = 0;
           std::string bulk;
           return !channel.read_reply(&kind, nullptr, &bulk);
         }));
  expect("bulk wrong terminator discarded",
         selftest_parse("$3\r\nabcXY", [](redis_connection &channel) {
           char kind = 0;
           return !channel.read_reply(&kind, nullptr, nullptr);
         }));
  expect("lpop value",
         selftest_parse("$5\r\nhello\r\n", [](redis_connection &channel) {
           std::string value;
           bool nil = true;
           return channel.read_lpop(&value, &nil) && !nil && value == "hello";
         }));
  expect("lpop nil clears output",
         selftest_parse("$-1\r\n", [](redis_connection &channel) {
           std::string value = "sentinel";
           bool nil = false;
           return channel.read_lpop(&value, &nil) && nil && value.empty();
         }));
  expect("lpop malformed negative",
         selftest_parse("$-2\r\n", [](redis_connection &channel) {
           std::string value;
           bool nil = false;
           return !channel.read_lpop(&value, &nil);
         }));
  expect("lpop wrong terminator",
         selftest_parse("$3\r\nabcXY", [](redis_connection &channel) {
           std::string value;
           bool nil = false;
           return !channel.read_lpop(&value, &nil);
         }));
  expect("brpop timeout clears output",
         selftest_parse("*-1\r\n", [](redis_connection &channel) {
           std::string value = "sentinel";
           bool timeout = false;
           return channel.read_brpop(&value, &timeout) && timeout &&
                  value.empty();
         }));
  expect("brpop malformed negative",
         selftest_parse("*-2\r\n", [](redis_connection &channel) {
           std::string value;
           bool timeout = false;
           return !channel.read_brpop(&value, &timeout);
         }));
  expect("brpop pair", selftest_parse("*2\r\n$3\r\nkey\r\n$5\r\nvalue\r\n",
                                      [](redis_connection &channel) {
                                        std::string value;
                                        bool timeout = false;
                                        return channel.read_brpop(&value,
                                                                  &timeout) &&
                                               !timeout && value == "value";
                                      }));

  expect("bare cr is not a terminator",
         selftest_parse("+OK\rX", [](redis_connection &channel) {
           char kind = 0;
           return !channel.read_reply(&kind, nullptr, nullptr);
         }));
  expect("partial line times out",
         selftest_partial_parse("+OK", 50, [](redis_connection &channel) {
           char kind = 0;
           return !channel.read_reply(&kind, nullptr, nullptr);
         }));
  expect("partial crlf times out",
         selftest_partial_parse("+OK\r", 50, [](redis_connection &channel) {
           char kind = 0;
           return !channel.read_reply(&kind, nullptr, nullptr);
         }));
  expect("oversized line",
         selftest_parse_limited(
             "+1234567890123456789\r\n", 16, [](redis_connection &channel) {
               char kind = 0;
               return !channel.read_reply(&kind, nullptr, nullptr);
             }));
  expect("partial bulk times out",
         selftest_partial_parse("$5\r\nabc", 50, [](redis_connection &channel) {
           char kind = 0;
           std::string bulk;
           return !channel.read_reply(&kind, nullptr, &bulk);
         }));
  expect("nul in protocol line",
         selftest_parse_bytes(":12\0\r\n", 6, [](redis_connection &channel) {
           char kind = 0;
           std::int64_t value = 0;
           return !channel.read_reply(&kind, &value, nullptr);
         }));
  expect("empty bulk is not nil",
         selftest_parse("$0\r\n\r\n", [](redis_connection &channel) {
           char kind = 0;
           std::string bulk = "sentinel";
           bool nil = true;
           const bool succeeded =
               channel.read_reply(&kind, nullptr, &bulk, &nil);
           return succeeded && kind == '$' && !nil && bulk.empty();
         }));
  expect("nil bulk clears output",
         selftest_parse("$-1\r\n", [](redis_connection &channel) {
           char kind = 0;
           std::string bulk = "sentinel";
           bool nil = false;
           return channel.read_reply(&kind, nullptr, &bulk, &nil) &&
                  kind == '$' && nil && bulk.empty();
         }));
  expect("reset accepts integer reply",
         selftest_parse(":0\r\n", [](redis_connection &channel) {
           return channel.reset_list("bench");
         }));
  expect("reset accepts positive integer reply",
         selftest_parse(":3\r\n", [](redis_connection &channel) {
           return channel.reset_list("bench");
         }));
  expect("reset rejects simple string reply",
         selftest_parse("+OK\r\n", [](redis_connection &channel) {
           return !channel.reset_list("bench");
         }));
  expect("reset rejects error reply",
         selftest_parse("-ERR bad\r\n", [](redis_connection &channel) {
           return !channel.reset_list("bench");
         }));
  expect("reset rejects negative integer reply",
         selftest_parse(":-1\r\n", [](redis_connection &channel) {
           return !channel.reset_list("bench");
         }));
  expect("reset rejects bulk reply",
         selftest_parse("$1\r\n0\r\n", [](redis_connection &channel) {
           return !channel.reset_list("bench");
         }));
  expect("brpop rejects integer key",
         selftest_parse(
             "*2\r\n:1\r\n$5\r\nvalue\r\n", [](redis_connection &channel) {
               std::string value;
               bool timeout = true;
               return !channel.read_brpop(&value, &timeout) && !timeout;
             }));
  expect("brpop rejects integer value",
         selftest_parse(
             "*2\r\n$3\r\nkey\r\n:2\r\n", [](redis_connection &channel) {
               std::string value;
               bool timeout = true;
               return !channel.read_brpop(&value, &timeout) && !timeout;
             }));
  expect("brpop rejects simple string",
         selftest_parse(
             "*2\r\n+key\r\n$5\r\nvalue\r\n", [](redis_connection &channel) {
               std::string value;
               bool timeout = true;
               return !channel.read_brpop(&value, &timeout) && !timeout;
             }));
  expect("brpop rejects nil key",
         selftest_parse(
             "*2\r\n$-1\r\n$5\r\nvalue\r\n", [](redis_connection &channel) {
               std::string value;
               bool timeout = true;
               return !channel.read_brpop(&value, &timeout) && !timeout;
             }));
  expect("brpop rejects nil value",
         selftest_parse(
             "*2\r\n$3\r\nkey\r\n$-1\r\n", [](redis_connection &channel) {
               std::string value;
               bool timeout = true;
               return !channel.read_brpop(&value, &timeout) && !timeout;
             }));
  expect("brpop rejects error key",
         selftest_parse("*2\r\n-ERR bad\r\n$5\r\nvalue\r\n",
                        [](redis_connection &channel) {
                          std::string value;
                          bool timeout = true;
                          return !channel.read_brpop(&value, &timeout) &&
                                 !timeout;
                        }));
  expect("brpop rejects error value",
         selftest_parse(
             "*2\r\n$3\r\nkey\r\n-ERR bad\r\n", [](redis_connection &channel) {
               std::string value;
               bool timeout = true;
               return !channel.read_brpop(&value, &timeout) && !timeout;
             }));
  expect("empty integer",
         selftest_parse(":\r\n", [](redis_connection &channel) {
           char kind = 0;
           std::int64_t value = 0;
           return !channel.read_reply(&kind, &value, nullptr);
         }));
  expect("whitespace integer",
         selftest_parse(": 1\r\n", [](redis_connection &channel) {
           char kind = 0;
           std::int64_t value = 0;
           return !channel.read_reply(&kind, &value, nullptr);
         }));
  expect("integer command replies",
         is_nonnegative_integer_reply(':', 0) &&
             is_nonnegative_integer_reply(':', 7) &&
             !is_nonnegative_integer_reply(':', -1) &&
             !is_nonnegative_integer_reply('+', 0) &&
             !is_nonnegative_integer_reply('$', 0) &&
             !is_nonnegative_integer_reply('*', 2) &&
             !is_nonnegative_integer_reply('-', 0));
  std::uint32_t run_total = 0;
  expect("zero measured reps", !measured_run_total(0, 0, &run_total) &&
                                   !measured_run_total(3, 0, &run_total));
  expect("legal run total",
         measured_run_total(0, 1, &run_total) && run_total == 1 &&
             measured_run_total(2, 5, &run_total) && run_total == 7);
  expect("run total overflow",
         !measured_run_total(std::numeric_limits<std::uint32_t>::max(), 1,
                             &run_total) &&
             !measured_run_total(1, std::numeric_limits<std::uint32_t>::max(),
                                 &run_total) &&
             !measured_run_total(std::numeric_limits<std::uint32_t>::max(),
                                 std::numeric_limits<std::uint32_t>::max(),
                                 &run_total));
  failures += run_bitmap_selftest();

  if (failures != 0) {
    std::printf("resp_bench: selftest failed: %d check(s)\n", failures);
    return 1;
  }
  std::printf("resp_bench: selftest ok\n");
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
      (void)std::fprintf(stderr, "resp_bench: batch buffer overflows size_t\n");
      return 2;
    }
    out.reserve(static_cast<std::size_t>(batch) *
                (opts.payload + kFrameOverhead));
    for (u64 i = 0; i < batch; ++i) {
      if (opts.payload >= sizeof(mpmc_bench::message_header)) {
        if (opts.verify == "full") {
          mpmc_bench::fill_message(
              payload.data(), opts.payload,
              {static_cast<std::uint32_t>(opts.index), sent + i});
        } else {
          mpmc_bench::fill_header(
              payload.data(),
              {static_cast<std::uint32_t>(opts.index), sent + i});
        }
      }
      append_lpush(&out, opts.list,
                   std::string(reinterpret_cast<char *>(payload.data()),
                               static_cast<std::size_t>(opts.payload)));
    }
    append_command(&out, {"LLEN", opts.list});
    if (!connection.send(out)) {
      return 5;
    }
    for (u64 i = 0; i < batch; ++i) {
      char kind = 0;
      std::int64_t integer = 0;
      if (!connection.read_reply(&kind, &integer, nullptr) ||
          !is_nonnegative_integer_reply(kind, integer)) {
        (void)std::fprintf(stderr, "resp_bench: LPUSH failed\n");
        return 5;
      }
    }
    std::int64_t length = 0;
    char kind = 0;
    if (!connection.read_reply(&kind, &length, nullptr) ||
        !is_nonnegative_integer_reply(kind, length)) {
      (void)std::fprintf(stderr, "resp_bench: LLEN failed\n");
      return 5;
    }
    sent += batch;
    while (exceeds_window(length, opts.window)) {
      /* Backpressure: do not let the Redis list grow without bound. */
      std::string poll;
      append_command(&poll, {"LLEN", opts.list});
      if (!connection.send(poll)) {
        return 5;
      }
      if (!connection.read_reply(&kind, &length, nullptr) ||
          !is_nonnegative_integer_reply(kind, length)) {
        (void)std::fprintf(stderr, "resp_bench: LLEN poll failed\n");
        return 5;
      }
      if (exceeds_window(length, opts.window)) {
        std::this_thread::sleep_for(std::chrono::microseconds(50));
      }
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
    (void)std::fprintf(stderr, "resp_bench: message count overflows u64\n");
    return 2;
  }
  const u64 total_bits = opts.payload == 0 ? 0 : total;
  std::size_t bitmap_bytes = 0;
  if (!bitmap_bytes_for(total_bits, &bitmap_bytes)) {
    (void)std::fprintf(stderr, "resp_bench: bitmap size overflows\n");
    return 2;
  }
  std::vector<std::uint8_t> bitmap(bitmap_bytes, 0);
  std::vector<u64> counts(opts.producers, 0);
  u64 received = 0;
  u64 duplicates = 0;
  u64 errors = 0;
  std::string payload;
  const auto account = [&](const std::string &message) {
    if (message.size() != opts.payload) {
      ++errors;
      return;
    }
    if (opts.payload != 0) {
      mpmc_bench::message_header header;
      bool succeeded = mpmc_bench::read_message_header(
          reinterpret_cast<const std::uint8_t *>(message.data()),
          message.size(), &header);
      if (succeeded && opts.verify == "full") {
        succeeded = mpmc_bench::verify_message(
            reinterpret_cast<const std::uint8_t *>(message.data()),
            message.size(), {header.producer, header.sequence});
      }
      if (!succeeded || header.producer >= opts.producers ||
          header.sequence >= opts.per_producer) {
        ++errors;
        return;
      }
      const u64 bit = static_cast<u64>(header.producer) * opts.per_producer +
                      header.sequence;
      const auto mask = static_cast<std::uint8_t>(1U << (bit & 7U));
      if ((bitmap[bit >> 3U] & mask) != 0) {
        ++duplicates;
      } else {
        bitmap[bit >> 3U] |= mask;
      }
      ++counts[header.producer];
    }
    ++received;
  };

  while (received < opts.quota) {
    const u64 batch = std::min<u64>(opts.batch, opts.quota - received);
    std::string request;
    request.reserve(static_cast<std::size_t>(batch) * 32);
    for (u64 i = 0; i < batch; ++i) {
      append_command(&request, {"RPOP", opts.list});
    }
    if (!connection.send(request)) {
      ++errors;
      break;
    }
    u64 got = 0;
    for (u64 i = 0; i < batch; ++i) {
      bool nil = false;
      if (!connection.read_lpop(&payload, &nil)) {
        ++errors;
        break;
      }
      if (nil) {
        continue;
      }
      ++got;
      account(payload);
      if (errors != 0) {
        break;
      }
    }
    if (errors != 0) {
      break;
    }
    if (got < batch) {
      /* Drain anything still queued by the remainder of the batch before
       * blocking: the RPOP commands already sent may still have returned
       * nil because the list was momentarily empty. */
      if (got == 0) {
        std::string brpop;
        append_command(&brpop, {"BRPOP", opts.list, "0"});
        if (!connection.send(brpop)) {
          ++errors;
          break;
        }
        bool timeout = false;
        if (!connection.read_brpop(&payload, &timeout) || timeout) {
          ++errors;
          break;
        }
        account(payload);
        if (errors != 0) {
          break;
        }
      }
    }
  }

  const double end_time = mpmc_bench::now_seconds();
  if (!opts.bitmap.empty()) {
    FILE *file = std::fopen(opts.bitmap.c_str(), "wb");
    if (file == nullptr) {
      (void)std::fprintf(stderr, "resp_bench: cannot write bitmap %s: %s\n",
                         opts.bitmap.c_str(),
                         mpmc_bench::error_text(errno).c_str());
      return 6;
    }
    consumer_file_header header;
    header.magic = kConsumerFileMagic;
    header.producers = opts.producers;
    header.per_producer = opts.per_producer;
    header.count = received;
    header.duplicates = duplicates;
    header.errors = errors;
    header.end_time = end_time;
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
      (void)std::fprintf(stderr, "resp_bench: failed to write bitmap %s\n",
                         opts.bitmap.c_str());
      return 6;
    }
  }
  return (errors == 0 && duplicates == 0) ? 0 : 7;
}

/* ------------------------------------------------------------------ */
/* Orchestrator helpers.                                               */

auto self_path() -> std::string {
  std::array<char, 4096> buffer{};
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

struct child_handle {
  // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <sys/types.h> to pid_t
  pid_t pid = -1;
  int ready_fd = -1;
  int start_fd = -1;
};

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
                  const std::vector<std::string> &args) -> child_handle {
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
  arguments.reserve(2 + args.size());
  arguments.push_back(self);
  arguments.emplace_back("--worker=1");
  for (const std::string &argument : args) {
    arguments.push_back(argument);
  }
  std::vector<char *> argv;
  argv.reserve(arguments.size() + 1);
  for (const std::string &argument : arguments) {
    argv.push_back(const_cast<char *>(argument.c_str()));
  }
  argv.push_back(nullptr);
  const pid_t pid = fork();
  if (pid < 0) {
    die("fork failed: %s", mpmc_bench::error_text(errno).c_str());
  }
  if (pid == 0) {
    close(ready_pipe[0]);
    close(start_pipe[1]);
    if (ready_pipe[1] != 3) {
      if (dup2(ready_pipe[1], 3) < 0) {
        _exit(120);
      }
      close(ready_pipe[1]);
    }
    if (start_pipe[0] != 4) {
      if (dup2(start_pipe[0], 4) < 0) {
        _exit(120);
      }
      close(start_pipe[0]);
    }
    fcntl(3, F_SETFD, 0);
    fcntl(4, F_SETFD, 0);
    execv(self.c_str(), argv.data());
    _exit(121);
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
  struct pollfd poller;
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

auto wait_children(std::vector<child_handle> *children, int timeout_ms,
                   int *first_bad) -> bool {
  std::vector<bool> reaped(children->size(), false);
  std::size_t remaining = children->size();
  bool all_zero = true;
  const u64 deadline =
      mpmc_bench::now_nanos() + static_cast<u64>(timeout_ms) * 1000000ULL;
  bool killed = false;
  while (remaining != 0) {
    for (std::size_t i = 0; i < children->size(); ++i) {
      if (reaped[i]) {
        continue;
      }
      int status = 0;
      const pid_t result = waitpid((*children)[i].pid, &status, WNOHANG);
      if (result == (*children)[i].pid) {
        reaped[i] = true;
        --remaining;
        if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
          all_zero = false;
          if (first_bad != nullptr && *first_bad == 0) {
            *first_bad = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
          }
        }
      }
    }
    if (remaining == 0) {
      break;
    }
    if (!killed && mpmc_bench::now_nanos() >= deadline) {
      for (std::size_t i = 0; i < children->size(); ++i) {
        if (!reaped[i]) {
          // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <signal.h> to SIGKILL
          kill((*children)[i].pid, SIGKILL);
          waitpid((*children)[i].pid, nullptr, 0);
        }
      }
      killed = true;
      all_zero = false;
      if (first_bad != nullptr && *first_bad == 0) {
        *first_bad = -2;
      }
      remaining = 0;
    }
    std::this_thread::sleep_for(std::chrono::microseconds(100));
  }
  for (const child_handle &child : *children) {
    if (child.ready_fd >= 0) {
      close(child.ready_fd);
    }
    if (child.start_fd >= 0) {
      close(child.start_fd);
    }
  }
  return all_zero;
}

struct aggregate {
  bool ok = false;
  u64 count = 0;
  u64 duplicates = 0;
  u64 errors = 0;
  double end_time = 0.0;
  std::string error;
};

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
    std::array<char, 1024> path{};
    (void)std::snprintf(path.data(), path.size(), "%s/rep%u.c%u.bin",
                        opts.work_dir.c_str(), rep, consumer_index);
    FILE *file = std::fopen(path.data(), "rb");
    if (file == nullptr) {
      result.ok = false;
      result.error = "missing consumer bitmap";
      break;
    }
    consumer_file_header header;
    if (std::fread(&header, sizeof(header), 1, file) != 1 ||
        std::ferror(file) != 0 || header.magic != kConsumerFileMagic) {
      (void)std::fclose(file);
      result.ok = false;
      result.error = "bad consumer header";
      break;
    }
    std::vector<u64> counts(opts.producers, 0);
    const std::size_t count_items =
        counts.empty()
            ? 0
            : std::fread(counts.data(), sizeof(u64), counts.size(), file);
    if (count_items != counts.size() || std::ferror(file) != 0) {
      (void)std::fclose(file);
      result.ok = false;
      result.error = "truncated counts";
      break;
    }
    if (!combined.empty()) {
      std::vector<std::uint8_t> local(combined.size(), 0);
      /* The header and count reads above established the stream position.
       * A short bitmap read is a truncated record; a read error is reported
       * by ferror.  Neither is an acceptable fixed-layout outcome. */
      const std::size_t bitmap_items =
          std::fread(local.data(), 1, local.size(), file);
      if (bitmap_items != local.size() || std::ferror(file) != 0) {
        (void)std::fclose(file);
        result.ok = false;
        result.error = "truncated bitmap";
        break;
      }
      for (std::size_t i = 0; i < combined.size(); ++i) {
        combined[i] |= local[i];
      }
    }
    /* A valid record ends exactly after its bitmap.  Probe the stream state
     * instead of assuming the fixed layout consumed the whole file. */
    const int trailing = std::fgetc(file);
    if (trailing != EOF || std::ferror(file) != 0) {
      (void)std::fclose(file);
      result.ok = false;
      result.error = trailing == EOF ? "bitmap read error" : "trailing bytes";
      break;
    }
    (void)std::fclose(file);
    result.count += header.count;
    result.duplicates += header.duplicates;
    result.errors += header.errors;
    result.end_time = std::max(result.end_time, header.end_time);
    for (std::uint32_t producer_index = 0; producer_index < opts.producers;
         ++producer_index) {
      totals[producer_index] += counts[producer_index];
    }
  }
  if (!result.ok) {
    return result;
  }
  if (result.count != total) {
    result.ok = false;
    result.error = "consumer count mismatch";
    return result;
  }
  if (opts.payload != 0) {
    for (std::uint32_t producer_index = 0; producer_index < opts.producers;
         ++producer_index) {
      if (totals[producer_index] != opts.per_producer) {
        result.ok = false;
        result.error = "per-producer count mismatch";
        return result;
      }
    }
    for (std::size_t i = 0; i < combined.size(); ++i) {
      const std::uint8_t expected =
          (i + 1 == combined.size() && total_bits % 8 != 0)
              ? static_cast<std::uint8_t>((1U << (total_bits % 8)) - 1U)
              : 0xffU;
      if ((combined[i] & expected) != expected) {
        result.ok = false;
        result.error = "lost sequence in bitmap";
        return result;
      }
    }
  }
  if (result.duplicates != 0 || result.errors != 0) {
    result.ok = false;
    result.error = "verification errors";
  }
  return result;
}

auto run_bitmap_selftest() -> int {
  int failures = 0;
  const auto expect = [&failures](const char *name, bool succeeded) {
    if (!succeeded) {
      (void)std::fprintf(stderr, "selftest FAIL: %s\n", name);
      ++failures;
    }
  };
  std::array<char, 4096> template_path{};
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
  (void)std::snprintf(template_path.data(), template_path.size(),
                      "%s/mpmc-bitmap-selftest.XXXXXX", base);
  char *directory = ::mkdtemp(template_path.data());
  if (directory == nullptr) {
    expect("create temporary directory", false);
    return failures;
  }
  const std::string dir(directory);
  options opts;
  opts.work_dir = dir;
  opts.producers = 1;
  opts.consumers = 1;
  opts.payload = 64;
  opts.per_producer = 1;
  const auto write_record = [&dir](const char *name, bool header_ok,
                                   bool counts_ok, bool bitmap_ok,
                                   bool trailing) {
    const std::string path = dir + "/" + name;
    FILE *file = std::fopen(path.c_str(), "wb");
    if (file == nullptr) {
      return false;
    }
    const consumer_file_header record{kConsumerFileMagic, 1, 1, 1, 0, 0, 0.0};
    const std::uint64_t count_value = 1;
    const std::uint8_t bitmap_value = 0x01;
    bool succeeded = true;
    if (header_ok) {
      succeeded = std::fwrite(&record, sizeof(record), 1, file) == 1;
    } else {
      succeeded = std::fwrite(&record, 1, 3, file) == 3;
    }
    if (succeeded && counts_ok) {
      succeeded = std::fwrite(&count_value, sizeof(count_value), 1, file) == 1;
    }
    if (succeeded && bitmap_ok) {
      succeeded = std::fwrite(&bitmap_value, 1, 1, file) == 1;
    }
    if (succeeded && trailing) {
      const std::uint8_t extra = 0;
      succeeded = std::fwrite(&extra, 1, 1, file) == 1;
    }
    if (std::fclose(file) != 0) {
      succeeded = false;
    }
    return succeeded;
  };
  if (!write_record("rep0.c0.bin", true, true, true, false)) {
    expect("write valid record", false);
    return failures;
  }
  const aggregate valid = read_bitmaps(opts, 0);
  expect("valid record accepted",
         valid.ok && valid.error.empty() && valid.count == 1 &&
             valid.duplicates == 0 && valid.errors == 0);
  if (!write_record("rep0.c0.bin", true, true, false, false)) {
    expect("write truncated bitmap", false);
    return failures;
  }
  const aggregate truncated_bitmap = read_bitmaps(opts, 0);
  expect("truncated bitmap rejected",
         !truncated_bitmap.ok && truncated_bitmap.error == "truncated bitmap");
  if (!write_record("rep0.c0.bin", true, false, false, false)) {
    expect("write truncated counts", false);
    return failures;
  }
  const aggregate truncated_counts = read_bitmaps(opts, 0);
  expect("truncated counts rejected",
         !truncated_counts.ok && truncated_counts.error == "truncated counts");
  if (!write_record("rep0.c0.bin", false, false, false, false)) {
    expect("write truncated header", false);
    return failures;
  }
  const aggregate truncated_header = read_bitmaps(opts, 0);
  expect("truncated header rejected",
         !truncated_header.ok &&
             truncated_header.error == "bad consumer header");
  if (!write_record("rep0.c0.bin", true, true, true, true)) {
    expect("write trailing byte", false);
    return failures;
  }
  const aggregate trailing = read_bitmaps(opts, 0);
  expect("trailing byte rejected",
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
    return 0.5 * (values[middle - 1] + values[middle]);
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
  for (std::uint32_t producer_index = 0; producer_index < opts.producers;
       ++producer_index) {
    children.push_back(spawn_worker(
        self,
        {"--role=producer", "--socket=" + opts.socket_path,
         "--list=" + opts.list, "--payload=" + std::to_string(opts.payload),
         "--count=" + std::to_string(opts.per_producer),
         "--producers=" + std::to_string(opts.producers),
         "--window=" + std::to_string(opts.window),
         "--batch=" + std::to_string(opts.batch), "--verify=" + opts.verify,
         "--index=" + std::to_string(producer_index)}));
  }
  for (std::uint32_t consumer_index = 0; consumer_index < opts.consumers;
       ++consumer_index) {
    const u64 quota = total / opts.consumers +
                      (consumer_index < total % opts.consumers ? 1 : 0);
    std::array<char, 1024> bitmap{};
    (void)std::snprintf(bitmap.data(), bitmap.size(), "%s/rep%u.c%u.bin",
                        opts.work_dir.c_str(), rep, consumer_index);
    children.push_back(spawn_worker(
        self,
        {"--role=consumer", "--socket=" + opts.socket_path,
         "--list=" + opts.list, "--payload=" + std::to_string(opts.payload),
         "--quota=" + std::to_string(quota),
         "--producers=" + std::to_string(opts.producers),
         "--per-producer=" + std::to_string(opts.per_producer),
         "--batch=" + std::to_string(opts.batch), "--verify=" + opts.verify,
         "--bitmap=" + std::string(bitmap.data())}));
  }

  bool all_ready = true;
  for (const child_handle &child : children) {
    std::uint8_t byte = 0;
    if (!read_byte_with_timeout(child.ready_fd, &byte, 60000) || byte != 1) {
      all_ready = false;
      break;
    }
  }
  const double start = mpmc_bench::now_seconds();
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

auto parse(int argc, char **argv, parse_outputs outputs) -> options {
  options opts;
  *outputs.orchestrator = true;
  *outputs.help = false;
  for (int i = 1; i < argc; ++i) {
    std::string argument = argv[i];
    std::string value;
    const std::size_t equals_position = argument.find('=');
    if (equals_position != std::string::npos) {
      value = argument.substr(equals_position + 1);
      argument = argument.substr(0, equals_position);
    } else if (i + 1 < argc) {
      value = argv[++i];
    }
    const auto number = [&]() {
      u64 parsed = 0;
      if (!parse_u64(value.c_str(), &parsed)) {
        die("bad number for %s", argument.c_str());
      }
      return parsed;
    };
    /* Options that feed 32-bit counters must round-trip through uint32_t;
     * reject an oversized value before narrowing it. */
    const auto number32 = [&]() {
      const u64 parsed = number();
      if (parsed > std::numeric_limits<std::uint32_t>::max()) {
        die("%s exceeds the 32-bit option range", argument.c_str());
      }
      return parsed;
    };
    if (argument == "--worker") {
      opts.worker = value;
      *outputs.orchestrator = false;
    } else if (argument == "--role") {
      opts.worker = value;
    } else if (argument == "--socket") {
      opts.socket_path = value;
    } else if (argument == "--list") {
      opts.list = value;
    } else if (argument == "--payload") {
      opts.payload = number();
    } else if (argument == "--count" || argument == "--messages") {
      opts.count = number();
    } else if (argument == "--quota") {
      /* 64-bit: an orchestrator-computed share of a large run must fit even
       * when producers * count exceeds uint32_t.  Zero is a valid idle
       * consumer. */
      opts.quota = number();
    } else if (argument == "--window") {
      opts.window = number();
    } else if (argument == "--batch") {
      opts.batch = number();
    } else if (argument == "--producers") {
      opts.producers = static_cast<std::uint32_t>(number32());
    } else if (argument == "--consumers") {
      opts.consumers = static_cast<std::uint32_t>(number32());
    } else if (argument == "--reps") {
      opts.reps = static_cast<std::uint32_t>(number32());
    } else if (argument == "--warmup") {
      opts.warmup = static_cast<std::uint32_t>(number32());
    } else if (argument == "--verify") {
      opts.verify = value;
    } else if (argument == "--index") {
      opts.index = static_cast<std::uint32_t>(number32());
    } else if (argument == "--work-dir") {
      opts.work_dir = value;
    } else if (argument == "--json") {
      opts.json = value;
    } else if (argument == "--label") {
      opts.label = value;
    } else if (argument == "--bitmap") {
      opts.bitmap = value;
    } else if (argument == "--per-producer") {
      opts.per_producer = number();
    } else if (argument == "--server-version") {
      opts.server_version = value;
    } else if (argument == "--help" || argument == "-h") {
      std::printf("usage: resp_bench --socket PATH [--producers N] "
                  "[--consumers N] [--payload N] [--count N] [--reps N] "
                  "[--warmup N] [--window N] [--batch N] [--json FILE]\n");
      /* Help is terminal: `main` returns before starting a benchmark. */
      *outputs.help = true;
      return opts;
    } else {
      die("unknown argument %s", argument.c_str());
    }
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
    die("--batch times (--payload + %llu) overflows size_t",
        static_cast<unsigned long long>(kFrameOverhead));
  }
  return opts;
}

auto run_orchestrator(const options &input) -> int {
  options opts = input;
  if (opts.socket_path.empty()) {
    die("--socket is required");
  }
  if (opts.count == 0) {
    opts.count = opts.payload >= (1U << 20U) ? 16384 : 2000000;
  }
  opts.per_producer = opts.count;
  if (opts.work_dir.empty()) {
    opts.work_dir = "bench-redis-work";
  }
  if (!ensure_dir(opts.work_dir)) {
    die("cannot create %s", opts.work_dir.c_str());
  }
  const std::string self = self_path();
  std::printf("resp_bench: redis P=%u C=%u payload=%llu count/producer=%llu "
              "window=%llu "
              "batch=%llu verify=%s server=%s\n",
              opts.producers, opts.consumers,
              static_cast<unsigned long long>(opts.payload),
              static_cast<unsigned long long>(opts.count),
              static_cast<unsigned long long>(opts.window),
              static_cast<unsigned long long>(opts.batch), opts.verify.c_str(),
              opts.server_version.c_str());

  std::vector<run_result> runs;
  std::vector<double> rates;
  std::size_t failures = 0;
  for (std::uint32_t rep = 0; rep < opts.warmup + opts.reps; ++rep) {
    const bool warmup = rep < opts.warmup;
    const std::uint32_t measured_rep = warmup ? 0 : rep - opts.warmup;
    const run_result result = run_once(self, opts, measured_rep, warmup);
    runs.push_back(result);
    const double rate =
        result.seconds > 0.0
            ? static_cast<double>(result.messages) / result.seconds
            : 0.0;
    std::printf("run %u%s: %s %.6f s  %.2f M msg/s  %.3f GiB/s  %s\n", rep,
                warmup ? " (warmup)" : "", result.ok ? "ok" : "FAIL",
                result.seconds, rate / 1e6,
                rate * static_cast<double>(opts.payload) / 1073741824.0,
                result.error.c_str());
    (void)std::fflush(stdout);
    if (!warmup) {
      if (result.ok) {
        rates.push_back(rate);
      } else {
        ++failures;
      }
    }
  }
  const double med = median(rates);
  std::printf(
      "summary redis %uP/%uC payload %llu B: median %.2f M msg/s (min %.2f, "
      "max %.2f), %.3f GiB/s, failed %zu/%u\n",
      opts.producers, opts.consumers,
      static_cast<unsigned long long>(opts.payload), med / 1e6,
      rates.empty() ? 0.0 : *std::min_element(rates.begin(), rates.end()) / 1e6,
      rates.empty() ? 0.0 : *std::max_element(rates.begin(), rates.end()) / 1e6,
      med * static_cast<double>(opts.payload) / 1073741824.0, failures,
      opts.reps);

  bool json_ok = true;
  if (!opts.json.empty()) {
    FILE *file = std::fopen(opts.json.c_str(), "wb");
    if (file == nullptr) {
      (void)std::fprintf(stderr, "resp_bench: cannot write %s: %s\n",
                         opts.json.c_str(),
                         mpmc_bench::error_text(errno).c_str());
      json_ok = false;
    } else {
      artifact_writer writer(file);
      writer.write("{\n  \"schema\": \"mpmc-shm-bench/1\",\n");
      writer.write("  \"implementation\": \"redis\",\n");
      writer.write("  \"server_version\": \"%s\",\n",
                   mpmc_bench::json_escape(opts.server_version).c_str());
      writer.write("  \"mode\": \"throughput\",\n");
      writer.write("  \"producers\": %u, \"consumers\": %u,\n", opts.producers,
                   opts.consumers);
      writer.write("  \"payload_bytes\": %llu,\n",
                   static_cast<unsigned long long>(opts.payload));
      writer.write("  \"commands\": \"LPUSH/RPOP+BRPOP\",\n");
      writer.write("  \"window\": %llu,\n",
                   static_cast<unsigned long long>(opts.window));
      writer.write("  \"batch\": %llu,\n",
                   static_cast<unsigned long long>(opts.batch));
      writer.write("  \"verify\": \"%s\",\n", opts.verify.c_str());
      writer.write(
          "  \"host\": \"%s\",\n",
          mpmc_bench::json_escape(mpmc_bench::host_description()).c_str());
      writer.write("  \"runs\": [\n");
      for (std::size_t i = 0; i < runs.size(); ++i) {
        const run_result &run = runs[i];
        const double rate =
            run.seconds > 0.0 ? static_cast<double>(run.messages) / run.seconds
                              : 0.0;
        writer.write("    {\"rep\": %zu, \"warmup\": %s, \"ok\": %s, "
                     "\"seconds\": %.9g, \"msg_per_s\": %.9g, \"error\": "
                     "\"%s\"}%s\n",
                     i, run.warmup ? "true" : "false",
                     run.ok ? "true" : "false", run.seconds, rate,
                     mpmc_bench::json_escape(run.error).c_str(),
                     i + 1 == runs.size() ? "" : ",");
      }
      writer.write("  ],\n");
      writer.write(
          "  \"summary\": {\"msg_per_s_median\": %.9g, "
          "\"msg_per_s_min\": %.9g, \"msg_per_s_max\": %.9g, "
          "\"measured_runs\": %zu, \"failed_runs\": %zu}\n",
          med,
          rates.empty() ? 0.0 : *std::min_element(rates.begin(), rates.end()),
          rates.empty() ? 0.0 : *std::max_element(rates.begin(), rates.end()),
          rates.size(), [&runs]() {
            std::size_t failed = 0;
            for (const run_result &run : runs) {
              if (!run.warmup && !run.ok) {
                ++failed;
              }
            }
            return failed;
          }());
      writer.write("}\n");
      if (!writer.finish()) {
        (void)std::fprintf(stderr, "resp_bench: failed to write %s\n",
                           opts.json.c_str());
        json_ok = false;
      }
    }
  }
  return failures == 0 && json_ok ? 0 : 1;
}

} /* namespace */

auto main(int argc, char **argv) -> int try {
  /* Run the parser checks before option parsing so the mode needs no
   * socket, no Redis server, and no benchmark arguments. */
  for (int i = 1; i < argc; ++i) {
    if (std::strcmp(argv[i], "--selftest") == 0) {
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
  die("unknown worker role %s", opts.worker.c_str());
  return 2;
} catch (const std::exception &e) {
  (void)std::fprintf(stderr, "resp_bench: uncaught exception: %s\n", e.what());
  return 1;
} catch (...) {
  (void)std::fprintf(stderr, "resp_bench: uncaught unknown exception\n");
  return 1;
}
