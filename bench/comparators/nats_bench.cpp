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
 * NATS comparator: core NATS over loopback TCP, queue group, 1P1C and 4P4C.
 *
 * A hand-written NATS text-protocol client keeps the harness free of a
 * system libnats.  Producers and consumers share one anonymous mmap (the
 * workers fork without exec) that tracks published and received counts; this
 * bounds in-flight messages to `--window` and gives a race-free completion
 * condition for competing consumers, without application-level acks.
 *
 * Build:
 *   clang++ -O3 -std=c++20 -I include bench/comparators/nats_bench.cpp \
 *       -lpthread -o .bench/build/nats_bench
 */
#include "../shm/bench_common.h"

#include <algorithm>
#include <array>
#include <atomic>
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
#include <limits>
#include <netdb.h>
// NOLINTNEXTLINE(misc-include-cleaner): IPPROTO_TCP is used through <netinet/in.h>; LLVM 18 reports the header unused
#include <netinet/in.h>
#include <netinet/tcp.h>
// NOLINTNEXTLINE(misc-include-cleaner): placement new is declared by <new>
#include <new>
#include <poll.h>
// NOLINTNEXTLINE(modernize-deprecated-headers, hicpp-deprecated-headers): SIGKILL is a POSIX symbol that the include model maps from <signal.h>
#include <signal.h>
#include <span>
#include <string>
#include <string_view>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
// NOLINTNEXTLINE(misc-include-cleaner): macOS SDK model: <sys/types.h> provides pid_t/ssize_t/off_t it cannot map
#include <sys/types.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

namespace {

using u64 = std::uint64_t;
constexpr std::uint32_t kConsumerFileMagic = 0x4e415431U; /* "NAT1" */
constexpr u64 kDecimalBase = 10;
constexpr u64 kBitmapPaddingBits = 7;
constexpr unsigned kPrivateDirMode = 0700;
constexpr int kSocketBufferBytes = 4 * 1024 * 1024;
constexpr std::size_t kMsgFieldMin = 4;
constexpr std::size_t kMsgFieldMax = 5;
constexpr unsigned char kPrintableMax = 127;
constexpr std::size_t kReadBufferBytes = 1U << 16U;
constexpr int kPartialTimeoutMs = 50;
constexpr unsigned kSleepUs = 100;
constexpr int kProducerExit = 5;
constexpr int kConsumerWriteExit = 6;
constexpr int kConsumerMismatchExit = 7;
constexpr std::size_t kPathBufferBytes = 4096;
constexpr std::size_t kBitmapPathBytes = 1024;
constexpr int kReadyTimeoutMs = 60000;
constexpr u64 kMaxPort = 65535;
constexpr u64 kLargePayloadThreshold = 1U << 20U;
constexpr u64 kSmallPayloadCount = 4096;
constexpr u64 kLargePayloadCount = 1000000;
constexpr u64 kDefaultPayload = 64;
constexpr double kMedianFactor = 0.5;
constexpr std::uint32_t kMeasuredWarmup = 5;
constexpr std::uint32_t kLegalRunTotal = 7;
constexpr double kMicrosecondsPerSecond = 1e6;
constexpr double kBytesPerGiB = 1073741824.0;

/* Hard safety bound for a protocol-declared message size.  The benchmark
 * payloads are far smaller than this; the limit keeps a corrupt server frame
 * from driving an unbounded allocation before the payload is validated. */
// NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <stdint.h> to UINT64_C
constexpr u64 kMaxProtocolBytes = UINT64_C(1) << 30U;

/* A protocol line (INFO, PING, or a MSG header) is short.  A peer that
 * streams bytes without a CRLF must not grow the pending buffer without a
 * bound. */
constexpr std::size_t kMaxProtocolLineBytes = 8192;

/* How long an idle consumer waits for the next frame before re-checking the
 * shared completion counter. */
constexpr int kIdleTimeoutMs = 200;

/* Once a line or payload read has started, it must finish within this
 * deadline.  Without it a peer that stalls mid-frame would leave the consumer
 * retrying partial reads until the orchestrator's much longer watchdog fired. */
constexpr u64 kFrameDeadlineMs = 60000;

/* Protocol read result.  An idle timeout is not an error: the consumer loop
 * re-checks the shared completion counter and reads again.  EOF and socket
 * errors are fatal for the row. */
enum class io_status : std::uint8_t { ok, timeout, eof, error };

struct shared_state {
  std::atomic<u64> published;
  std::atomic<u64> received;
};

struct options {
  std::string worker;
  std::string host = "127.0.0.1";
  int port = 4222;
  std::string subject = "bench";
  std::string queue = "q";
  u64 payload = 64;
  u64 count = 0;
  u64 quota = 0;
  u64 window = 4096;
  u64 batch = 64;
  std::uint32_t producers = 1;
  std::uint32_t consumers = 1;
  std::uint32_t reps = 5;
  std::uint32_t warmup = 1;
  std::string verify = "full";
  std::string work_dir;
  std::string json;
  std::string label = "nats";
  std::uint32_t index = 0;
  std::string bitmap;
  u64 per_producer = 0;
  std::string server_version;
  shared_state *state = nullptr;
};

template <typename... Args>
// NOLINTNEXTLINE(misc-include-cleaner): LLVM 18 include model does not map std::format_string to <format>
[[noreturn]] void die(std::format_string<Args...> format,
                      Args &&...args) noexcept {
  try {
    const std::string text = std::format(format, std::forward<Args>(args)...);
    mpmc_bench::print(stderr, "nats_bench: {}\n", text);
  } catch (...) {
    mpmc_bench::print(stderr, "nats_bench: fatal formatting failure\n");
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

/* MSG byte counts are bare unsigned decimal digits with no sign or
 * whitespace; `strtoull` would also accept a leading `+` or space. */
auto parse_msg_bytes(const char *text, u64 *out) -> bool {
  if (text == nullptr || *text == '\0') {
    return false;
  }
  u64 value = 0;
  for (const char character : std::string_view(text)) {
    if (character < '0' || character > '9') {
      return false;
    }
    const auto digit = static_cast<u64>(character - '0');
    if (value > (std::numeric_limits<u64>::max() - digit) / kDecimalBase) {
      return false;
    }
    value = value * kDecimalBase + digit;
  }
  *out = value;
  return true;
}

/* Framing bytes a producer reserves for each payload when it sizes its
 * pipelined write buffer as `batch * (payload + kFrameOverhead)`. */
constexpr u64 kFrameOverhead = 40;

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

auto ensure_dir(const std::string &path) -> bool {
  return ::mkdir(path.c_str(), kPrivateDirMode) == 0 || errno == EEXIST;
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

/* ------------------------------------------------------------------ */
/* Minimal NATS client.                                                */

class nats_client {
public:
  nats_client() = default;

  /* Test seam: adopt an already-connected stream so `--selftest` can drive
   * the frame parser over a socket pair without a NATS server. */
  explicit nats_client(int descriptor) : fd_(descriptor) {}

  nats_client(const nats_client &) = delete;
  auto operator=(const nats_client &) -> nats_client & = delete;
  nats_client(nats_client &&) = delete;
  auto operator=(nats_client &&) -> nats_client & = delete;

  ~nats_client() {
    if (fd_ >= 0) {
      ::close(fd_);
    }
  }

  auto connect(const std::string &host, int port, std::string *info) -> bool {
    addrinfo hints{};
    std::memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo *result = nullptr;
    const std::string service = std::to_string(port);
    if (getaddrinfo(host.c_str(), service.c_str(), &hints, &result) != 0 ||
        result == nullptr) {
      return false;
    }
    fd_ = ::socket(result->ai_family, result->ai_socktype, result->ai_protocol);
    if (fd_ < 0) {
      freeaddrinfo(result);
      return false;
    }
    if (::connect(fd_, result->ai_addr, result->ai_addrlen) != 0) {
      freeaddrinfo(result);
      return false;
    }
    freeaddrinfo(result);
    int one = 1;
    setsockopt(fd_, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    int buffer = kSocketBufferBytes;
    // NOLINTNEXTLINE(misc-include-cleaner): Linux 18.1.8 glibc header model does not map <sys/socket.h> to SO_SNDBUF
    setsockopt(fd_, SOL_SOCKET, SO_SNDBUF, &buffer, sizeof(buffer));
    // NOLINTNEXTLINE(misc-include-cleaner): Linux 18.1.8 glibc header model does not map <sys/socket.h> to SO_RCVBUF
    setsockopt(fd_, SOL_SOCKET, SO_RCVBUF, &buffer, sizeof(buffer));
    std::string line;
    if (read_line(&line) != io_status::ok) {
      return false;
    }
    if (!line.starts_with("INFO ")) {
      return false;
    }
    if (info != nullptr) {
      *info = line;
    }
    return true;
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

  /* Test seam: shorten the deadline for one protocol read so `--selftest`
   * can exercise a stalled partial frame without waiting for the production
   * bound. */
  void set_frame_deadline_ms(u64 milliseconds) {
    frame_deadline_ms_ = milliseconds;
  }

  /* Reads a complete CRLF-terminated protocol line.  An idle timeout is
   * reported only when no byte of the line has arrived; a line that stalls
   * after its first byte is a frame error. */
  auto read_line(std::string *line) -> io_status {
    line->clear();
    if (!pending_.empty()) {
      start_frame();
    }
    for (;;) {
      const std::size_t newline = pending_.find('\n');
      if (newline != std::string::npos) {
        if (newline == 0 || pending_[newline - 1] != '\r') {
          /* NATS line frames end in exactly CRLF.  A bare LF means the
           * stream is desynchronised and the frame is invalid. */
          return io_status::error;
        }
        if (newline - 1 > kMaxProtocolLineBytes) {
          return io_status::error;
        }
        line->assign(pending_.data(), newline - 1);
        pending_.erase(0, newline + 1);
        frame_deadline_ns_ = 0;
        return io_status::ok;
      }
      if (pending_.size() > kMaxProtocolLineBytes) {
        return io_status::error;
      }
      if (begin_ == end_) {
        const io_status status = fill();
        if (status != io_status::ok) {
          return status;
        }
      }
      start_frame();
      const std::span<const char> buffered(buffer_);
      const std::span<const char> chunk =
          buffered.subspan(begin_, end_ - begin_);
      pending_.append(chunk.data(), chunk.size());
      begin_ = end_;
    }
  }

  auto read_msg_frame(const std::string &line, std::string *out) -> bool {
    u64 bytes = 0;
    if (!parse_msg_header(line, &bytes)) {
      return false;
    }
    out->resize(static_cast<std::size_t>(bytes));
    if (bytes != 0 && read_exact(out->data(), static_cast<std::size_t>(
                                                  bytes)) != io_status::ok) {
      return false;
    }
    std::array<char, 2> crlf{};
    /* The payload is followed by exactly CRLF.  Any other two bytes mean the
     * stream is desynchronised and the frame is invalid. */
    return read_exact(crlf.data(), crlf.size()) == io_status::ok &&
           crlf[0] == '\r' && crlf[1] == '\n';
  }

  /* Reads one protocol frame.  Returns:
   *   1  message in `out`
   *   0  idle timeout with no byte of the next frame received
   *  -1  EOF, fatal socket error, or server error */
  auto read_message(std::string *out) -> int {
    for (;;) {
      std::string line;
      const io_status status = read_line(&line);
      if (status == io_status::timeout) {
        return 0;
      }
      if (status != io_status::ok) {
        return -1;
      }
      if (line.starts_with("MSG ")) {
        return read_msg_frame(line, out) ? 1 : -1;
      }
      if (line == "PING") {
        if (!send("PONG\r\n")) {
          return -1;
        }
        continue;
      }
      if (line == "PONG" || line == "+OK" || line.starts_with("INFO ")) {
        continue;
      }
      if (line.starts_with("-ERR")) {
        mpmc_bench::print(stderr, "nats_bench: server error: {}\n", line);
        return -1;
      }
      /* The client understands only the frames a subscribed NATS client can
       * receive.  Silently skipping an unknown line would desynchronise the
       * stream and could hide a protocol violation. */
      mpmc_bench::print(stderr, "nats_bench: unexpected protocol line: {}\n",
                        line);
      return -1;
    }
  }

  auto wait_pong() -> bool {
    for (;;) {
      std::string line;
      if (read_line(&line) != io_status::ok) {
        return false;
      }
      if (line == "PONG") {
        return true;
      }
      if (line == "PING") {
        if (!send("PONG\r\n")) {
          return false;
        }
      } else if (line.starts_with("-ERR")) {
        mpmc_bench::print(stderr, "nats_bench: server error: {}\n", line);
        return false;
      } else if (!line.starts_with("INFO ")) {
        mpmc_bench::print(stderr, "nats_bench: unexpected protocol line: {}\n",
                          line);
        return false;
      }
    }
  }

private:
  static void split(const std::string &text, char separator,
                    std::vector<std::string> *out) {
    std::size_t start = 0;
    for (;;) {
      const std::size_t position = text.find(separator, start);
      if (position == std::string::npos) {
        out->push_back(text.substr(start));
        return;
      }
      out->push_back(text.substr(start, position - start));
      start = position + 1;
    }
  }

  /* MSG <subject> <sid> [reply] <bytes>: exactly four or five non-empty
   * printable fields with the byte count last.  Extra, empty, or malformed
   * fields desynchronise the framing and are rejected. */
  static auto parse_msg_header(const std::string &line, u64 *bytes) -> bool {
    std::vector<std::string> fields;
    split(line, ' ', &fields);
    if (fields.size() != kMsgFieldMin && fields.size() != kMsgFieldMax) {
      return false;
    }
    for (const std::string &field : fields) {
      if (field.empty()) {
        return false;
      }
      for (const char character : field) {
        const auto byte = static_cast<unsigned char>(character);
        if (byte <= ' ' || byte == kPrintableMax) {
          return false;
        }
      }
    }
    if (fields[0] != "MSG") {
      return false;
    }
    u64 parsed = 0;
    if (!parse_msg_bytes(fields.back().c_str(), &parsed) ||
        parsed > kMaxProtocolBytes) {
      return false;
    }
    *bytes = parsed;
    return true;
  }

  /* Starts the deadline for the current line or payload read. */
  void start_frame() {
    if (frame_deadline_ns_ == 0) {
      frame_deadline_ns_ =
          mpmc_bench::now_nanos() + frame_deadline_ms_ * UINT64_C(1000000);
    }
  }

  /* Waits until the socket is readable.  Before a frame starts this is a
   * bounded idle wait; once a frame has started, reaching the frame deadline
   * is a fatal frame error instead of another retry. */
  [[nodiscard]] auto wait_readable() const -> io_status {
    for (;;) {
      int timeout_ms = kIdleTimeoutMs;
      const bool framed = frame_deadline_ns_ != 0;
      if (framed) {
        const u64 now = mpmc_bench::now_nanos();
        if (now >= frame_deadline_ns_) {
          return io_status::error;
        }
        const u64 remaining_ms = (frame_deadline_ns_ - now + 999999) / 1000000;
        timeout_ms = static_cast<int>(std::min<u64>(
            remaining_ms, static_cast<u64>(std::numeric_limits<int>::max())));
      }
      // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <poll.h> to pollfd
      struct pollfd poller {};
      poller.fd = fd_;
      // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <poll.h> to POLLIN
      poller.events = POLLIN;
      poller.revents = 0;
      // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <poll.h> to poll
      const int ready = ::poll(&poller, 1, timeout_ms);
      if (ready < 0) {
        if (errno == EINTR) {
          continue;
        }
        return io_status::error;
      }
      if (ready == 0) {
        return framed ? io_status::error : io_status::timeout;
      }
      /* POLLNVAL and POLLERR also land here; the following read reports the
       * fatal error. */
      return io_status::ok;
    }
  }

  /* Reads the next available chunk into `buffer_`. */
  auto fill() -> io_status {
    for (;;) {
      const io_status status = wait_readable();
      if (status != io_status::ok) {
        return status;
      }
      // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <sys/types.h> to ssize_t
      const ssize_t got = ::read(fd_, buffer_.data(), buffer_.size());
      if (got < 0) {
        if (errno == EINTR) {
          continue;
        }
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
          continue;
        }
        return io_status::error;
      }
      if (got == 0) {
        return io_status::eof;
      }
      begin_ = 0;
      end_ = static_cast<std::size_t>(got);
      return io_status::ok;
    }
  }

  /* Reads exactly `length` payload bytes.  A partial payload must finish
   * within the frame deadline; it is never retried past it. */
  auto read_exact(void *data, std::size_t length) -> io_status {
    auto *out = static_cast<std::uint8_t *>(data);
    const std::span<std::uint8_t> destination(out, length);
    std::size_t done = 0;
    while (done < destination.size() && !pending_.empty()) {
      const std::size_t take =
          std::min(pending_.size(), destination.size() - done);
      std::memcpy(destination.subspan(done).data(), pending_.data(), take);
      pending_.erase(0, take);
      done += take;
    }
    if (done == destination.size()) {
      return io_status::ok;
    }
    start_frame();
    while (done < destination.size()) {
      const io_status status = wait_readable();
      if (status != io_status::ok) {
        return status;
      }
      // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <sys/types.h> to ssize_t
      const ssize_t got = ::read(fd_, destination.subspan(done).data(),
                                 destination.size() - done);
      if (got < 0) {
        if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) {
          continue;
        }
        return io_status::error;
      }
      if (got == 0) {
        return io_status::eof;
      }
      done += static_cast<std::size_t>(got);
    }
    frame_deadline_ns_ = 0;
    return io_status::ok;
  }

  int fd_ = -1;
  std::array<char, kReadBufferBytes> buffer_{};
  std::size_t begin_ = 0;
  std::size_t end_ = 0;
  std::string pending_;
  u64 frame_deadline_ms_ = kFrameDeadlineMs;
  u64 frame_deadline_ns_ = 0;
};

/* ------------------------------------------------------------------ */
/* Frame-parser self-test.  A socket pair stands in for the NATS
 * connection so `--selftest` exercises the MSG framing without a server. */

/* Feed one stream through the parser, then close the write side so a
 * truncated frame hits EOF instead of blocking. */
template <typename Check>
auto selftest_stream_bytes(const char *data, std::size_t length,
                           Check check) -> bool {
  std::array<int, 2> pair = {-1, -1};
  if (::socketpair(AF_UNIX, SOCK_STREAM, 0, pair.data()) != 0) {
    return false;
  }
  bool succeeded = mpmc_bench::write_all(pair[1], data, length);
  if (succeeded && ::shutdown(pair[1], SHUT_WR) != 0) {
    succeeded = false;
  }
  if (succeeded) {
    nats_client client(pair[0]);
    succeeded = check(client);
  } else {
    ::close(pair[0]);
  }
  ::close(pair[1]);
  return succeeded;
}

template <typename Check>
auto selftest_stream(const char *data, Check check) -> bool {
  return selftest_stream_bytes(data, std::strlen(data), check);
}

/* Feed a partial frame without closing the write side, so the parser hits the
 * shortened frame deadline instead of an EOF. */
template <typename Check>
auto selftest_partial_frame(const char *data, u64 deadline_ms,
                            Check check) -> bool {
  std::array<int, 2> pair = {-1, -1};
  if (::socketpair(AF_UNIX, SOCK_STREAM, 0, pair.data()) != 0) {
    return false;
  }
  bool succeeded = mpmc_bench::write_all(pair[1], data, std::strlen(data));
  if (succeeded) {
    nats_client client(pair[0]);
    client.set_frame_deadline_ms(deadline_ms);
    succeeded = check(client);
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
      mpmc_bench::print(stdout, "nats_bench: selftest FAIL: {}\n", name);
      ++failures;
    }
  };

  expect("valid msg",
         selftest_stream("MSG bench 1 5\r\nhello\r\n", [](nats_client &client) {
           std::string message;
           return client.read_message(&message) == 1 && message == "hello";
         }));
  expect("empty msg",
         selftest_stream("MSG bench 1 0\r\n\r\n", [](nats_client &client) {
           std::string message = "sentinel";
           return client.read_message(&message) == 1 && message.empty();
         }));
  expect("msg with reply subject",
         selftest_stream(
             "MSG bench 1 _INBOX.1 3\r\nabc\r\n", [](nats_client &client) {
               std::string message;
               return client.read_message(&message) == 1 && message == "abc";
             }));
  expect("clean eof", selftest_stream("", [](nats_client &client) {
           std::string message;
           return client.read_message(&message) == -1;
         }));
  expect("unknown protocol line",
         selftest_stream("WAT\r\n", [](nats_client &client) {
           std::string message;
           return client.read_message(&message) == -1;
         }));
  expect("unknown handshake line",
         selftest_stream("WAT\r\n", [](nats_client &client) {
           return !client.wait_pong();
         }));
  expect("fatal socket error", []() {
    /* A pipe write end whose read end is closed makes `read` fail with EBADF:
     * the fatal-error path, not an idle timeout or EOF. */
    std::array<int, 2> fds = {-1, -1};
    if (::pipe(fds.data()) != 0) {
      return false;
    }
    ::close(fds[0]);
    nats_client client(fds[1]);
    std::string message;
    return client.read_message(&message) == -1;
  }());
  expect("mid-frame timeout",
         selftest_partial_frame("MSG bench 1 5\r\nhel", kPartialTimeoutMs,
                                [](nats_client &client) {
                                  std::string message;
                                  return client.read_message(&message) == -1;
                                }));
  expect("mid-header timeout",
         selftest_partial_frame("MSG ben", kPartialTimeoutMs,
                                [](nats_client &client) {
                                  std::string message;
                                  return client.read_message(&message) == -1;
                                }));
  expect("bare lf header",
         selftest_stream("MSG bench 1 5\nhello\r\n", [](nats_client &client) {
           std::string message;
           return client.read_message(&message) == -1;
         }));
  expect(
      "msg extra field",
      selftest_stream("MSG bench 1 _INBOX.1 5 6\r\n", [](nats_client &client) {
        std::string message;
        return client.read_message(&message) == -1;
      }));
  expect("wrong terminator",
         selftest_stream("MSG bench 1 3\r\nabcXY", [](nats_client &client) {
           std::string message;
           return client.read_message(&message) == -1;
         }));
  expect("short payload",
         selftest_stream("MSG bench 1 5\r\nabc", [](nats_client &client) {
           std::string message;
           return client.read_message(&message) == -1;
         }));
  expect("short terminator",
         selftest_stream("MSG bench 1 3\r\nabcX", [](nats_client &client) {
           std::string message;
           return client.read_message(&message) == -1;
         }));
  expect("oversized byte count",
         selftest_stream("MSG bench 1 1073741825\r\n", [](nats_client &client) {
           std::string message;
           return client.read_message(&message) == -1;
         }));
  expect("malformed byte count",
         selftest_stream("MSG bench 1 12x\r\n", [](nats_client &client) {
           std::string message;
           return client.read_message(&message) == -1;
         }));
  expect("missing byte count",
         selftest_stream("MSG bench 1\r\n", [](nats_client &client) {
           std::string message;
           return client.read_message(&message) == -1;
         }));
  std::uint32_t run_total = 0;
  expect("zero measured reps", !measured_run_total(0, 0, &run_total) &&
                                   !measured_run_total(3, 0, &run_total));
  expect("legal run total",
         measured_run_total(0, 1, &run_total) && run_total == 1 &&
             measured_run_total(2, kMeasuredWarmup, &run_total) &&
             run_total == kLegalRunTotal);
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
    mpmc_bench::print(stdout, "nats_bench: selftest failed: {} check(s)\n",
                      failures);
    return 1;
  }
  mpmc_bench::print(stdout, "nats_bench: selftest ok\n");
  return 0;
}

void append_pub(std::string *out, const std::string &subject,
                const std::string &payload) {
  *out += "PUB ";
  *out += subject;
  *out += ' ';
  *out += std::to_string(payload.size());
  *out += "\r\n";
  *out += payload;
  *out += "\r\n";
}

/* ------------------------------------------------------------------ */
/* Worker roles (run in a forked child, so `state` is shared).         */

auto worker_producer(const options &opts) -> int {
  nats_client client;
  if (!client.connect(opts.host, opts.port, nullptr)) {
    return 3;
  }
  if (!client.send("CONNECT {\"verbose\":false,\"pedantic\":false,"
                   "\"lang\":\"c\",\"version\":\"bench\"}\r\n")) {
    mpmc_bench::print(stderr, "nats producer: CONNECT write failed\n");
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
    /* Bound in-flight messages using the shared published/received counters. */
    while (opts.state->published.load(std::memory_order_acquire) -
               opts.state->received.load(std::memory_order_acquire) >
           opts.window) {
      std::this_thread::sleep_for(std::chrono::microseconds(kSleepUs));
    }
    std::string out;
    if (!producer_buffer_fits(batch, opts.payload)) {
      mpmc_bench::print(stderr,
                        "nats producer: batch buffer overflows size_t\n");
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
      append_pub(
          &out, opts.subject,
          // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): wire bytes are an object representation
          std::string(reinterpret_cast<char *>(payload.data()),
                      static_cast<std::size_t>(opts.payload)));
    }
    if (!client.send(out)) {
      return kProducerExit;
    }
    opts.state->published.fetch_add(batch, std::memory_order_acq_rel);
    sent += batch;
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

auto account_message(const options &opts, const std::string &payload,
                     consumer_accounting *state) -> bool {
  if (payload.size() != opts.payload) {
    return false;
  }
  if (opts.payload != 0) {
    mpmc_bench::message_header header{};
    bool succeeded = mpmc_bench::read_message_header(
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): wire bytes are an object representation
        reinterpret_cast<const std::uint8_t *>(payload.data()), payload.size(),
        &header);
    if (succeeded && opts.verify == "full") {
      succeeded = mpmc_bench::verify_message(
          // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): wire bytes are an object representation
          reinterpret_cast<const std::uint8_t *>(payload.data()),
          payload.size(), {header.producer, header.sequence});
    }
    if (!succeeded || header.producer >= opts.producers ||
        header.sequence >= opts.per_producer) {
      return false;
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
  return true;
}

auto write_consumer_bitmap(const options &opts,
                           const consumer_file_header &header,
                           const consumer_accounting &state) -> bool {
  gsl::owner<FILE *> file = std::fopen(opts.bitmap.c_str(), "wb");
  if (file == nullptr) {
    mpmc_bench::print(stderr, "nats_bench: cannot write bitmap {}: {}\n",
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
    mpmc_bench::print(stderr, "nats_bench: failed to write bitmap {}\n",
                      opts.bitmap);
  }
  return write_ok;
}

auto worker_consumer(const options &opts) -> int {
  nats_client client;
  if (!client.connect(opts.host, opts.port, nullptr)) {
    return 3;
  }
  const std::string connect =
      "CONNECT {\"verbose\":false,\"pedantic\":false,\"lang\":\"c\","
      "\"version\":\"bench\"}\r\nSUB " +
      opts.subject + " " + opts.queue + " 1\r\nPING\r\n";
  if (!client.send(connect) || !client.wait_pong()) {
    mpmc_bench::print(stderr, "nats consumer: handshake failed\n");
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
    mpmc_bench::print(stderr, "nats consumer: message count overflows u64\n");
    return 2;
  }
  const u64 total_bits = opts.payload == 0 ? 0 : total;
  std::size_t bitmap_bytes = 0;
  if (!bitmap_bytes_for(total_bits, &bitmap_bytes)) {
    mpmc_bench::print(stderr, "nats consumer: bitmap size overflows\n");
    return 2;
  }
  consumer_accounting state;
  state.bitmap.assign(bitmap_bytes, 0);
  state.counts.assign(opts.producers, 0);
  std::string payload;
  double last_message_time = mpmc_bench::now_seconds();
  while (opts.state->received.load(std::memory_order_acquire) < total) {
    const int status = client.read_message(&payload);
    if (status < 0) {
      mpmc_bench::print(stderr, "nats consumer: read failed\n");
      ++state.errors;
      break;
    }
    if (status == 0) {
      continue; /* idle timeout: re-check the shared completion count */
    }
    if (!account_message(opts, payload, &state)) {
      ++state.errors;
      break;
    }
    last_message_time = mpmc_bench::now_seconds();
    opts.state->received.fetch_add(1, std::memory_order_acq_rel);
  }
  /* Time of the last delivered message, not the time this consumer noticed
   * the global completion counter after a read timeout.  Otherwise the
   * 200 ms socket timeout would inflate the run wall time. */
  const double end_time = last_message_time;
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
/* Orchestration.                                                      */

struct child_handle {
  // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <sys/types.h> to pid_t
  pid_t pid = -1;
  int ready_fd = -1;
  int start_fd = -1;
};

auto spawn(const options &opts, bool producer, std::uint32_t index,
           const std::string &bitmap) -> child_handle {
  std::array<int, 2> ready_pipe = {-1, -1};
  std::array<int, 2> start_pipe = {-1, -1};
  if (pipe(ready_pipe.data()) != 0 || pipe(start_pipe.data()) != 0) {
    die("pipe failed: {}", mpmc_bench::error_text(errno));
  }
  const pid_t pid = fork();
  if (pid < 0) {
    die("fork failed: {}", mpmc_bench::error_text(errno));
  }
  if (pid == 0) {
    close(ready_pipe[0]);
    close(start_pipe[1]);
    if (ready_pipe[1] != 3) {
      dup2(ready_pipe[1], 3);
      close(ready_pipe[1]);
    }
    if (start_pipe[0] != 4) {
      dup2(start_pipe[0], 4);
      close(start_pipe[0]);
    }
    // NOLINTNEXTLINE(misc-include-cleaner, cppcoreguidelines-pro-type-vararg, hicpp-vararg): macOS SDK header model does not map <fcntl.h> to F_SETFD; fcntl is variadic by POSIX
    fcntl(3, F_SETFD, 0);
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg, hicpp-vararg): fcntl is variadic by POSIX
    fcntl(4, F_SETFD, 0);
    options child = opts;
    child.bitmap = bitmap;
    child.index = index;
    child.worker = producer ? "producer" : "consumer";
    const int result =
        producer ? worker_producer(child) : worker_consumer(child);
    _exit(result);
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
  return read(descriptor, byte, 1) == 1;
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
    // NOLINTNEXTLINE(misc-include-cleaner): Linux 18.1.8 glibc header model does not map <sys/wait.h> to WNOHANG
    const pid_t result = waitpid((*children)[i].pid, &status, WNOHANG);
    if (result == (*children)[i].pid) {
      state->reaped[i] = true;
      --state->remaining;
      // NOLINTNEXTLINE(misc-include-cleaner): Linux 18.1.8 glibc header model does not map <sys/wait.h> to WEXITSTATUS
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
  while (state.remaining != 0) {
    reap_children(children, &state, first_bad);
    if (state.remaining == 0) {
      break;
    }
    if (mpmc_bench::now_nanos() >= deadline) {
      kill_remaining(children, &state, first_bad);
      break;
    }
    std::this_thread::sleep_for(std::chrono::microseconds(kSleepUs));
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
  // NOLINTNEXTLINE(misc-include-cleaner): Linux 18.1.8 glibc header model does not map <stdlib.h> to mkdtemp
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

struct run_result {
  bool ok = false;
  bool warmup = false;
  double seconds = 0.0;
  u64 messages = 0;
  std::string error;
};

auto run_once(const options &opts, std::uint32_t rep,
              bool warmup) -> run_result {
  run_result result;
  result.warmup = warmup;
  /* Parse rejects these; keep the producer batch loop safe if a future caller
   * constructs options directly. */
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

  /* Fresh shared counters for this repetition. */
  auto *state = static_cast<shared_state *>(
      mmap(nullptr, sizeof(shared_state), PROT_READ | PROT_WRITE,
           MAP_SHARED | MAP_ANONYMOUS, -1, 0));
  if (state == MAP_FAILED) {
    result.error = "mmap failed";
    return result;
  }
  new (state) shared_state();
  options run_opts = opts;
  run_opts.state = state;

  std::vector<child_handle> children;
  children.reserve(static_cast<std::size_t>(run_opts.producers) +
                   run_opts.consumers);
  for (std::uint32_t producer_index = 0; producer_index < run_opts.producers;
       ++producer_index) {
    children.push_back(spawn(run_opts, true, producer_index, ""));
  }
  for (std::uint32_t consumer_index = 0; consumer_index < run_opts.consumers;
       ++consumer_index) {
    std::array<char, kBitmapPathBytes> bitmap{};
    mpmc_bench::copy_text(
        std::format("{}/rep{}.c{}.bin", run_opts.work_dir, rep, consumer_index),
        bitmap.data(), bitmap.size());
    children.push_back(spawn(run_opts, false, consumer_index, bitmap.data()));
  }

  bool all_ready = true;
  for (const child_handle &child : children) {
    std::uint8_t byte = 0;
    if (!read_byte_with_timeout(child.ready_fd, &byte, kReadyTimeoutMs) ||
        byte != 1) {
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
  const aggregate counts = read_bitmaps(run_opts, rep);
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
  munmap(state, sizeof(shared_state));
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
    /* 64-bit: zero is a valid idle consumer and the value is not narrowed. */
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
  } else {
    return false;
  }
  return true;
}

auto apply_string_option(options *opts, const option_pair &option) -> bool {
  if (option.argument == "--host") {
    opts->host = option.value;
  } else if (option.argument == "--subject") {
    opts->subject = option.value;
  } else if (option.argument == "--queue") {
    opts->queue = option.value;
  } else if (option.argument == "--verify") {
    opts->verify = option.value;
  } else if (option.argument == "--work-dir") {
    opts->work_dir = option.value;
  } else if (option.argument == "--json") {
    opts->json = option.value;
  } else if (option.argument == "--label") {
    opts->label = option.value;
  } else if (option.argument == "--server-version") {
    opts->server_version = option.value;
  } else {
    return false;
  }
  return true;
}

auto apply_special_option(options *opts, const option_pair &option) -> bool {
  if (option.argument != "--port") {
    return false;
  }
  const u64 parsed = parse_u64_option(option);
  if (parsed == 0 || parsed > kMaxPort) {
    die("--port must be between 1 and 65535");
  }
  opts->port = static_cast<int>(parsed);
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
        apply_string_option(&opts, option) ||
        apply_special_option(&opts, option)) {
      continue;
    }
    if (option.argument == "--help" || option.argument == "-h") {
      mpmc_bench::print(
          stdout, "usage: nats_bench --port N [--producers N] [--consumers N] "
                  "[--payload N] [--count N] [--window N] [--batch N] "
                  "[--reps N] [--json FILE]\n");
      /* Help is terminal: `main` returns before starting a benchmark. */
      *outputs.help = true;
      return opts;
    }
    die("unknown argument {}", option.argument);
  }
  /* `--count 0` selects the default count when orchestrating and
   * `--warmup 0` is valid.  A zero producer, consumer, batch, window, or
   * repetition count would stall or make the run meaningless. */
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
  if (opts->count == 0) {
    opts->count = opts->payload >= kLargePayloadThreshold ? kSmallPayloadCount
                                                          : kLargePayloadCount;
  }
  opts->per_producer = opts->count;
  if (opts->work_dir.empty()) {
    opts->work_dir = "bench-nats-work";
  }
  if (!ensure_dir(opts->work_dir)) {
    die("cannot create {}", opts->work_dir);
  }
}

void print_nats_header(const options &opts) {
  mpmc_bench::print(
      stdout,
      "nats_bench: NATS {}P/{}C payload={} count/producer={} window={} "
      "batch={} verify={} server={}\n",
      opts.producers, opts.consumers, opts.payload, opts.count, opts.window,
      opts.batch, opts.verify, opts.server_version);
}

void print_nats_run(const options &opts, const run_result &result,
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

void run_nats_reps(const options &opts, std::vector<run_result> *runs,
                   std::vector<double> *rates, std::size_t *failures) {
  for (std::uint32_t rep = 0; rep < opts.warmup + opts.reps; ++rep) {
    const bool warmup = rep < opts.warmup;
    const std::uint32_t measured_rep = warmup ? 0 : rep - opts.warmup;
    const run_result result = run_once(opts, measured_rep, warmup);
    runs->push_back(result);
    print_nats_run(opts, result, rep, warmup);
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

void print_nats_summary(const options &opts, const std::vector<double> &rates,
                        std::size_t failures) {
  const double med = median(rates);
  mpmc_bench::print(
      stdout,
      "summary nats {}P/{}C payload {} B: median {:.2f} M msg/s (min {:.2f}, "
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

auto write_nats_json(const options &opts, const std::vector<run_result> &runs,
                     const std::vector<double> &rates, double med) -> bool {
  if (opts.json.empty()) {
    return true;
  }
  gsl::owner<FILE *> file = std::fopen(opts.json.c_str(), "wb");
  if (file == nullptr) {
    mpmc_bench::print(stderr, "nats_bench: cannot write {}: {}\n", opts.json,
                      mpmc_bench::error_text(errno));
    return false;
  }
  artifact_writer writer(file);
  writer.write_raw("{\n  \"schema\": \"mpmc-shm-bench/1\",\n");
  writer.write_raw("  \"implementation\": \"nats\",\n");
  writer.write("  \"server_version\": \"{}\",\n",
               mpmc_bench::json_escape(opts.server_version));
  writer.write_raw("  \"mode\": \"throughput\",\n");
  writer.write("  \"producers\": {}, \"consumers\": {},\n", opts.producers,
               opts.consumers);
  writer.write("  \"payload_bytes\": {},\n", opts.payload);
  writer.write("  \"queue_group\": \"{}\",\n", opts.queue);
  writer.write("  \"window\": {},\n", opts.window);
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
    mpmc_bench::print(stderr, "nats_bench: failed to write {}\n", opts.json);
    return false;
  }
  return true;
}

auto run_orchestrator(const options &input) -> int {
  options opts = input;
  apply_orchestrator_defaults(&opts);
  print_nats_header(opts);

  std::vector<run_result> runs;
  std::vector<double> rates;
  std::size_t failures = 0;
  run_nats_reps(opts, &runs, &rates, &failures);
  const double med = median(rates);
  print_nats_summary(opts, rates, failures);

  const bool json_ok = write_nats_json(opts, runs, rates, med);
  return failures == 0 && json_ok ? 0 : 1;
}

} /* namespace */

auto main(int argc, char **argv) -> int try {
  /* Run the frame-parser checks before option parsing so the mode needs no
   * port, no NATS server, and no benchmark arguments. */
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
  /* Workers are only started by the orchestrator's fork path. */
  die("workers are internal to the orchestrator");
  return 2;
} catch (const std::exception &e) {
  mpmc_bench::print(stderr, "nats_bench: uncaught exception: {}\n", e.what());
  return 1;
} catch (...) {
  mpmc_bench::print(stderr, "nats_bench: uncaught unknown exception\n");
  return 1;
}
