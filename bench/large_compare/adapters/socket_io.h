/*
 * Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
 * SPDX-License-Identifier: CPAL-1.0
 *
 * Small non-blocking socket helpers for the Redis and NATS adapters.
 * Every operation is bounded by the run deadline; a timeout is reported to the
 * caller so it can check the abort word instead of blocking forever.
 */

#ifndef LARGE_COMPARE_ADAPTERS_SOCKET_IO_H // NOLINT(llvm-header-guard): the preferred guard embeds the checkout path
#define LARGE_COMPARE_ADAPTERS_SOCKET_IO_H

#include "common/stats.h"

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <iterator>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <span>
#include <string>
#include <sys/socket.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <unistd.h>
#include <vector>

namespace large_compare {

inline constexpr std::size_t kSocketBufferBytes = 512;
inline constexpr std::uint64_t kSocketBufferMaxBytes = UINT64_C(1) << 20U;
inline constexpr std::uint64_t kPollMaxWaitMs = 100;

class fd_guard {
public:
  fd_guard() = default;
  explicit fd_guard(int descriptor) : fd_(descriptor) {}
  ~fd_guard() { reset(); }
  fd_guard(const fd_guard &) = delete;
  auto operator=(const fd_guard &) -> fd_guard & = delete;
  fd_guard(fd_guard &&other) noexcept : fd_(other.fd_) { other.fd_ = -1; }
  auto operator=(fd_guard &&other) noexcept -> fd_guard & {
    if (this != &other) {
      reset();
      fd_ = other.fd_;
      other.fd_ = -1;
    }
    return *this;
  }
  [[nodiscard]] auto get() const -> int { return fd_; }
  [[nodiscard]] auto valid() const -> bool { return fd_ >= 0; }
  void reset(int descriptor = -1) {
    if (fd_ >= 0) {
      ::close(fd_);
    }
    fd_ = descriptor;
  }

private:
  int fd_ = -1;
};

inline auto set_nonblocking(int descriptor) -> bool {
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg, hicpp-vararg): fcntl is variadic by POSIX
  const int flags = ::fcntl(descriptor, F_GETFL, 0);
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg, hicpp-vararg): fcntl is variadic by POSIX
  return flags >= 0 && ::fcntl(descriptor, F_SETFL,
                               static_cast<unsigned>(flags) |
                                   static_cast<unsigned>(O_NONBLOCK)) == 0;
}

/*
 * Requested and observed socket tuning. `error` carries non-fatal notes for a
 * buffer request the kernel rejected; TCP_NODELAY is fatal when requested.
 */
struct socket_tuning {
  int sndbuf_requested = 0;
  int rcvbuf_requested = 0;
  int sndbuf = 0;
  int rcvbuf = 0;
  bool sndbuf_ok = false;
  bool rcvbuf_ok = false;
  bool tcp_nodelay = false;
  std::string error;
};

struct socket_buffer_request {
  int fd;
  int sndbuf;
  int rcvbuf;
};

inline void tune_socket_buffers(const socket_buffer_request &request,
                                socket_tuning &out) {
  out.sndbuf_requested = request.sndbuf;
  out.rcvbuf_requested = request.rcvbuf;
  if (request.sndbuf > 0 &&
      ::setsockopt(request.fd, SOL_SOCKET, SO_SNDBUF, &request.sndbuf,
                   sizeof(request.sndbuf)) != 0) {
    out.error = std::string("SO_SNDBUF: ") + error_text(errno);
  }
  if (request.rcvbuf > 0 &&
      ::setsockopt(request.fd, SOL_SOCKET, SO_RCVBUF, &request.rcvbuf,
                   sizeof(request.rcvbuf)) != 0) {
    if (!out.error.empty()) {
      out.error += "; ";
    }
    out.error += std::string("SO_RCVBUF: ") + error_text(errno);
  }
  int value = 0;
  socklen_t length = sizeof(value);
  if (::getsockopt(request.fd, SOL_SOCKET, SO_SNDBUF, &value, &length) == 0) {
    out.sndbuf = value;
    out.sndbuf_ok = true;
  }
  value = 0;
  length = sizeof(value);
  if (::getsockopt(request.fd, SOL_SOCKET, SO_RCVBUF, &value, &length) == 0) {
    out.rcvbuf = value;
    out.rcvbuf_ok = true;
  }
}

/* TCP_NODELAY is a correctness/latency requirement for the NATS control path. */
inline auto enable_tcp_nodelay(int descriptor, socket_tuning &out,
                               std::string &error) -> bool {
  int one = 1;
  if (::setsockopt(descriptor, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one)) !=
      0) {
    error = std::string("setsockopt TCP_NODELAY: ") + error_text(errno);
    return false;
  }
  int observed = 0;
  socklen_t length = sizeof(observed);
  if (::getsockopt(descriptor, IPPROTO_TCP, TCP_NODELAY, &observed, &length) !=
      0) {
    error = std::string("getsockopt TCP_NODELAY: ") + error_text(errno);
    return false;
  }
  if (observed == 0) {
    error = "TCP_NODELAY did not take effect";
    return false;
  }
  out.tcp_nodelay = true;
  return true;
}

struct poll_request {
  int fd;
  std::int16_t events;
  std::uint64_t deadline_ns;
};

inline auto wait_fd(const poll_request &request) -> int {
  for (;;) {
    const std::uint64_t now = now_ns();
    if (now >= request.deadline_ns) {
      return 0;
    }
    std::uint64_t remaining = (request.deadline_ns - now) / UINT64_C(1000000);
    if (remaining == 0) {
      remaining = 1;
    }
    if (remaining > kPollMaxWaitMs) {
      remaining = kPollMaxWaitMs;
    }
    struct pollfd entry {};
    entry.fd = request.fd;
    entry.events = request.events;
    entry.revents = 0;
    const int poll_result = ::poll(&entry, 1, static_cast<int>(remaining));
    if (poll_result > 0) {
      if ((static_cast<unsigned>(entry.revents) &
           (static_cast<unsigned>(POLLERR) | static_cast<unsigned>(POLLHUP) |
            static_cast<unsigned>(POLLNVAL))) != 0) {
        return -1;
      }
      return 1;
    }
    if (poll_result == 0) {
      continue;
    }
    if (errno != EINTR) {
      return -1;
    }
  }
}

struct write_request {
  int fd;
  const void *data;
  std::size_t length;
  std::uint64_t deadline_ns;
};

inline auto write_all(const write_request &request,
                      std::string &error) -> bool {
  const std::span<const std::uint8_t> bytes(
      static_cast<const std::uint8_t *>(request.data), request.length);
  std::size_t done = 0;
  while (done < bytes.size()) {
    const ssize_t written =
        ::write(request.fd, bytes.subspan(done).data(), bytes.size() - done);
    if (written > 0) {
      done += static_cast<std::size_t>(written);
      continue;
    }
    if (written < 0 && errno == EINTR) {
      continue;
    }
    if (written < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
      const int ready = wait_fd({request.fd, POLLOUT, request.deadline_ns});
      if (ready == 1) {
        continue;
      }
      error = ready == 0 ? "socket write timed out" : "socket write failed";
      return false;
    }
    error = std::string("socket write: ") + error_text(errno);
    return false;
  }
  return true;
}

struct writev_request {
  int fd;
  struct iovec *vectors;
  int count;
  std::uint64_t deadline_ns;
};

inline auto writev_all(const writev_request &request,
                       std::string &error) -> bool {
  const std::span<struct iovec> vectors(
      request.vectors, static_cast<std::size_t>(request.count));
  int index = 0;
  while (index < request.count) {
    const ssize_t written = ::writev(
        request.fd, vectors.subspan(static_cast<std::size_t>(index)).data(),
        static_cast<int>(vectors.size()) - index);
    if (written > 0) {
      auto remaining = static_cast<std::size_t>(written);
      while (index < request.count &&
             remaining >= vectors[static_cast<std::size_t>(index)].iov_len) {
        remaining -= vectors[static_cast<std::size_t>(index)].iov_len;
        ++index;
      }
      if (index < request.count && remaining > 0) {
        auto *base = static_cast<std::uint8_t *>(
            vectors[static_cast<std::size_t>(index)].iov_base);
        vectors[static_cast<std::size_t>(index)].iov_base =
            std::next(base, static_cast<std::ptrdiff_t>(remaining));
        vectors[static_cast<std::size_t>(index)].iov_len -= remaining;
      }
      continue;
    }
    if (written < 0 && errno == EINTR) {
      continue;
    }
    if (written < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
      const int ready = wait_fd({request.fd, POLLOUT, request.deadline_ns});
      if (ready == 1) {
        continue;
      }
      error = ready == 0 ? "socket write timed out" : "socket write failed";
      return false;
    }
    error = std::string("socket writev: ") + error_text(errno);
    return false;
  }
  return true;
}

inline auto finish_connect(int descriptor, std::uint64_t deadline_ns,
                           std::string &error) -> bool {
  const int ready = wait_fd({descriptor, POLLOUT, deadline_ns});
  if (ready != 1) {
    error = ready == 0 ? "connect timed out" : "connect failed";
    return false;
  }
  int code = 0;
  socklen_t length = sizeof(code);
  if (::getsockopt(descriptor, SOL_SOCKET, SO_ERROR, &code, &length) != 0) {
    error = std::string("getsockopt: ") + error_text(errno);
    return false;
  }
  if (code != 0) {
    error = std::string("connect: ") + error_text(code);
    return false;
  }
  return true;
}

inline auto connect_unix(const std::string &path, std::string &error) -> int {
  const int descriptor = ::socket(AF_UNIX, SOCK_STREAM, 0);
  if (descriptor < 0) {
    error = std::string("socket: ") + error_text(errno);
    return -1;
  }
  if (!set_nonblocking(descriptor)) {
    error = "could not set non-blocking mode";
    ::close(descriptor);
    return -1;
  }
  struct sockaddr_un address {};
  std::memset(&address, 0, sizeof(address));
  address.sun_family = AF_UNIX;
  if (path.size() >= sizeof(address.sun_path)) {
    ::close(descriptor);
    error = "Unix socket path is too long";
    return -1;
  }
  std::memcpy(&address.sun_path[0], path.c_str(), path.size() + 1);
  const int result =
      // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): POSIX socket address representation
      ::connect(descriptor, reinterpret_cast<struct sockaddr *>(&address),
                sizeof(address));
  if (result != 0) {
    if (errno != EINPROGRESS && errno != EWOULDBLOCK) {
      error = "connect " + path + ": " + error_text(errno);
      ::close(descriptor);
      return -1;
    }
    if (!finish_connect(descriptor, now_ns() + UINT64_C(5000000000), error)) {
      ::close(descriptor);
      return -1;
    }
  }
  return descriptor;
}

inline auto connect_tcp(const std::string &host, int port,
                        std::string &error) -> int {
  struct addrinfo hints {};
  std::memset(&hints, 0, sizeof(hints));
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_STREAM;
  struct addrinfo *result = nullptr;
  const std::string service = std::to_string(port);
  const int resolved =
      ::getaddrinfo(host.c_str(), service.c_str(), &hints, &result);
  if (resolved != 0) {
    error = std::string("getaddrinfo: ") + gai_strerror(resolved);
    return -1;
  }
  int descriptor = -1;
  for (struct addrinfo *entry = result; entry != nullptr;
       entry = entry->ai_next) {
    descriptor =
        ::socket(entry->ai_family, entry->ai_socktype, entry->ai_protocol);
    if (descriptor < 0) {
      continue;
    }
    if (!set_nonblocking(descriptor)) {
      ::close(descriptor);
      descriptor = -1;
      continue;
    }
    const int status = ::connect(descriptor, entry->ai_addr, entry->ai_addrlen);
    if (status == 0) {
      break;
    }
    if (errno == EINPROGRESS || errno == EWOULDBLOCK) {
      if (finish_connect(descriptor, now_ns() + UINT64_C(5000000000), error)) {
        break;
      }
    }
    ::close(descriptor);
    descriptor = -1;
  }
  ::freeaddrinfo(result);
  if (descriptor < 0) {
    if (error.empty()) {
      error = "connect " + host + ":" + service + " failed";
    }
    return -1;
  }
  return descriptor;
}

struct read_budget {
  std::size_t max_length;
  std::uint64_t deadline_ns;
};

class socket_reader {
public:
  socket_reader() { buffer_.resize(kSocketBufferBytes); }
  explicit socket_reader(int descriptor) : fd_(descriptor) {
    buffer_.resize(kSocketBufferBytes);
  }

  void set_fd(int descriptor) {
    fd_ = descriptor;
    begin_ = 0;
    end_ = 0;
    if (buffer_.empty()) {
      buffer_.resize(kSocketBufferBytes);
    }
  }

  [[nodiscard]] auto buffered() const -> bool { return begin_ < end_; }

  /* 1 = filled, 0 = deadline, -1 = fatal. */
  // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): buffer-length pair follows the POSIX read convention
  auto read_exact(void *out, std::size_t length, std::uint64_t deadline_ns,
                  std::string &error) -> int {
    const std::span<std::uint8_t> destination(static_cast<std::uint8_t *>(out),
                                              length);
    std::size_t done = 0;
    while (done < destination.size()) {
      if (begin_ < end_) {
        const std::size_t take =
            std::min(destination.size() - done, end_ - begin_);
        std::memcpy(
            destination.subspan(done).data(),
            std::span<const std::uint8_t>(buffer_).subspan(begin_).data(),
            take);
        begin_ += take;
        done += take;
        continue;
      }
      ssize_t got = 0;
      const int result =
          read_some(destination.subspan(done).data(),
                    {destination.size() - done, deadline_ns}, got, error);
      if (result != 1) {
        return result;
      }
      if (got == 0) {
        error = "connection closed";
        return -1;
      }
      done += static_cast<std::size_t>(got);
    }
    return 1;
  }

  /* 1 = line, 0 = deadline, -1 = fatal. The CRLF is stripped. */
  auto read_line(std::string &line, const read_budget &budget,
                 std::string &error) -> int {
    for (;;) {
      const int scanned = scan_line(line, budget.max_length, error);
      if (scanned != 0) {
        return scanned;
      }
      const int result = fill(budget.deadline_ns, error);
      if (result != 1) {
        return result;
      }
    }
  }

  /*
   * Nonblocking line read. Partial input stays buffered: 0 means the caller
   * must poll again later, never that bytes were discarded. 1 = line,
   * -1 = fatal. This never waits and never sleeps.
   */
  auto read_line_available(std::string &line, std::size_t max_length,
                           std::string &error) -> int {
    for (;;) {
      const int scanned = scan_line(line, max_length, error);
      if (scanned != 0) {
        return scanned;
      }
      if (!make_room(error)) {
        return -1;
      }
      const ssize_t got =
          ::read(fd_, std::span<std::uint8_t>(buffer_).subspan(end_).data(),
                 buffer_.size() - end_);
      if (got > 0) {
        end_ += static_cast<std::size_t>(got);
        continue;
      }
      if (got == 0) {
        error = "connection closed";
        return -1;
      }
      if (errno == EINTR) {
        continue;
      }
      if (errno == EAGAIN || errno == EWOULDBLOCK) {
        return 0;
      }
      error = std::string("socket read: ") + error_text(errno);
      return -1;
    }
  }

  /*
   * Nonblocking exact read. `done` is the number of bytes already stored by
   * earlier calls; 1 = complete, 0 = need more, -1 = fatal. Bytes are only
   * consumed as they are copied into the caller's buffer, so a partial body
   * can be resumed without losing input.
   */
  auto read_exact_available(void *out, std::size_t length, std::size_t &done,
                            std::string &error) -> int {
    const std::span<std::uint8_t> destination(static_cast<std::uint8_t *>(out),
                                              length);
    while (done < destination.size() && begin_ < end_) {
      const std::size_t take =
          std::min(destination.size() - done, end_ - begin_);
      std::memcpy(destination.subspan(done).data(),
                  std::span<const std::uint8_t>(buffer_).subspan(begin_).data(),
                  take);
      begin_ += take;
      done += take;
    }
    if (done == destination.size()) {
      return 1;
    }
    const ssize_t got = ::read(fd_, destination.subspan(done).data(),
                               destination.size() - done);
    if (got > 0) {
      done += static_cast<std::size_t>(got);
      return done == length ? 1 : 0;
    }
    if (got == 0) {
      error = "connection closed";
      return -1;
    }
    if (errno == EINTR) {
      return 0;
    }
    if (errno == EAGAIN || errno == EWOULDBLOCK) {
      return 0;
    }
    error = std::string("socket read: ") + error_text(errno);
    return -1;
  }

private:
  /* 1 = line found, 0 = need more bytes, -1 = fatal. */
  auto scan_line(std::string &line, std::size_t max_length,
                 std::string &error) -> int {
    for (std::size_t i = begin_; i < end_; ++i) {
      if (buffer_[i] != '\n') {
        continue;
      }
      std::size_t length = i - begin_;
      if (length > 0 && buffer_[begin_ + length - 1] == '\r') {
        --length;
      }
      if (length > max_length) {
        error = "socket line is too long";
        return -1;
      }
      const auto *text =
          // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): wire bytes are an object representation
          reinterpret_cast<const char *>(
              std::span<const std::uint8_t>(buffer_).subspan(begin_).data());
      line.assign(text, length);
      begin_ = i + 1;
      return 1;
    }
    if (end_ - begin_ > max_length) {
      error = "socket line is too long";
      return -1;
    }
    return 0;
  }

  auto make_room(std::string &error) -> bool {
    if (begin_ == end_) {
      begin_ = 0;
      end_ = 0;
    }
    if (end_ == buffer_.size()) {
      if (begin_ > 0) {
        std::memmove(
            buffer_.data(),
            std::span<const std::uint8_t>(buffer_).subspan(begin_).data(),
            end_ - begin_);
        end_ -= begin_;
        begin_ = 0;
      } else {
        if (buffer_.size() >= kSocketBufferMaxBytes) {
          error = "socket line buffer is full";
          return false;
        }
        buffer_.resize(buffer_.size() * 2);
      }
    }
    return true;
  }

  auto fill(std::uint64_t deadline_ns, std::string &error) -> int {
    if (!make_room(error)) {
      return -1;
    }
    ssize_t got = 0;
    const int result =
        read_some(std::span<std::uint8_t>(buffer_).subspan(end_).data(),
                  {buffer_.size() - end_, deadline_ns}, got, error);
    if (result != 1) {
      return result;
    }
    if (got == 0) {
      error = "connection closed";
      return -1;
    }
    end_ += static_cast<std::size_t>(got);
    return 1;
  }

  auto read_some(void *out, const read_budget &budget, ssize_t &got,
                 std::string &error) -> int {
    for (;;) {
      const ssize_t result = ::read(fd_, out, budget.max_length);
      if (result >= 0) {
        got = result;
        return 1;
      }
      if (errno == EINTR) {
        continue;
      }
      if (errno == EAGAIN || errno == EWOULDBLOCK) {
        const int ready = wait_fd({fd_, POLLIN, budget.deadline_ns});
        if (ready == 1) {
          continue;
        }
        if (ready < 0) {
          error = "socket poll failed";
        }
        return ready;
      }
      error = std::string("socket read: ") + error_text(errno);
      return -1;
    }
  }

  int fd_ = -1;
  std::vector<std::uint8_t> buffer_;
  std::size_t begin_ = 0;
  std::size_t end_ = 0;
};

} // namespace large_compare

#endif // LARGE_COMPARE_ADAPTERS_SOCKET_IO_H
