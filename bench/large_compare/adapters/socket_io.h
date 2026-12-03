/*
 * Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
 * SPDX-License-Identifier: CPAL-1.0
 *
 * Small non-blocking socket helpers for the Redis and NATS adapters.
 * Every operation is bounded by the run deadline; a timeout is reported to the
 * caller so it can check the abort word instead of blocking forever.
 */

#ifndef LARGE_COMPARE_ADAPTERS_SOCKET_IO_H
#define LARGE_COMPARE_ADAPTERS_SOCKET_IO_H

#include "common/stats.h"

#include <algorithm>
#include <cerrno>
#include <fcntl.h>
#include <cstdint>
#include <cstring>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <string>
#include <sys/socket.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <unistd.h>
#include <vector>

namespace large_compare {

class fd_guard {
public:
  fd_guard() = default;
  explicit fd_guard(int fd) : fd_(fd) {}
  ~fd_guard() { reset(); }
  fd_guard(const fd_guard &) = delete;
  fd_guard &operator=(const fd_guard &) = delete;
  fd_guard(fd_guard &&other) noexcept : fd_(other.fd_) { other.fd_ = -1; }
  fd_guard &operator=(fd_guard &&other) noexcept {
    if (this != &other) {
      reset();
      fd_ = other.fd_;
      other.fd_ = -1;
    }
    return *this;
  }
  int get() const { return fd_; }
  bool valid() const { return fd_ >= 0; }
  void reset(int fd = -1) {
    if (fd_ >= 0) {
      ::close(fd_);
    }
    fd_ = fd;
  }

private:
  int fd_ = -1;
};

inline bool set_nonblocking(int fd) {
  const int flags = ::fcntl(fd, F_GETFL, 0);
  return flags >= 0 && ::fcntl(fd, F_SETFL,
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

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): benchmark helper parameters are role-specific; call sites pass named values
inline void tune_socket_buffers(int fd, int sndbuf, int rcvbuf,
                                socket_tuning &out) {
  out.sndbuf_requested = sndbuf;
  out.rcvbuf_requested = rcvbuf;
  if (sndbuf > 0 &&
      ::setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof(sndbuf)) != 0) {
    out.error = std::string("SO_SNDBUF: ") + error_text(errno);
  }
  if (rcvbuf > 0 &&
      ::setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf)) != 0) {
    if (!out.error.empty()) {
      out.error += "; ";
    }
    out.error += std::string("SO_RCVBUF: ") + error_text(errno);
  }
  int value = 0;
  socklen_t length = sizeof(value);
  if (::getsockopt(fd, SOL_SOCKET, SO_SNDBUF, &value, &length) == 0) {
    out.sndbuf = value;
    out.sndbuf_ok = true;
  }
  value = 0;
  length = sizeof(value);
  if (::getsockopt(fd, SOL_SOCKET, SO_RCVBUF, &value, &length) == 0) {
    out.rcvbuf = value;
    out.rcvbuf_ok = true;
  }
}

/* TCP_NODELAY is a correctness/latency requirement for the NATS control path. */
inline bool enable_tcp_nodelay(int fd, socket_tuning &out, std::string &error) {
  int one = 1;
  if (::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one)) != 0) {
    error = std::string("setsockopt TCP_NODELAY: ") + error_text(errno);
    return false;
  }
  int observed = 0;
  socklen_t length = sizeof(observed);
  if (::getsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &observed, &length) != 0) {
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

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): benchmark helper parameters are role-specific; call sites pass named values
inline int wait_fd(int fd, short events, std::uint64_t deadline_ns) {
  for (;;) {
    const std::uint64_t now = now_ns();
    if (now >= deadline_ns) {
      return 0;
    }
    std::uint64_t remaining = (deadline_ns - now) / UINT64_C(1000000);
    if (remaining == 0) {
      remaining = 1;
    }
    if (remaining > 100) {
      remaining = 100;
    }
    struct pollfd entry;
    entry.fd = fd;
    entry.events = events;
    entry.revents = 0;
    const int rc = ::poll(&entry, 1, static_cast<int>(remaining));
    if (rc > 0) {
      if ((static_cast<unsigned>(entry.revents) &
           (static_cast<unsigned>(POLLERR) | static_cast<unsigned>(POLLHUP) |
            static_cast<unsigned>(POLLNVAL))) != 0) {
        return -1;
      }
      return 1;
    }
    if (rc == 0) {
      continue;
    }
    if (errno != EINTR) {
      return -1;
    }
  }
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): benchmark helper parameters are role-specific; call sites pass named values
inline bool write_all(int fd, const void *data, std::size_t length,
                      std::uint64_t deadline_ns, std::string &error) {
  const auto *bytes = static_cast<const std::uint8_t *>(data);
  std::size_t done = 0;
  while (done < length) {
    const ssize_t written = ::write(fd, bytes + done, length - done);
    if (written > 0) {
      done += static_cast<std::size_t>(written);
      continue;
    }
    if (written < 0 && errno == EINTR) {
      continue;
    }
    if (written < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
      const int ready = wait_fd(fd, POLLOUT, deadline_ns);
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

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): benchmark helper parameters are role-specific; call sites pass named values
inline bool writev_all(int fd, struct iovec *vectors, int count,
                       std::uint64_t deadline_ns, std::string &error) {
  int index = 0;
  while (index < count) {
    const ssize_t written = ::writev(fd, vectors + index, count - index);
    if (written > 0) {
      std::size_t remaining = static_cast<std::size_t>(written);
      while (index < count && remaining >= vectors[index].iov_len) {
        remaining -= vectors[index].iov_len;
        ++index;
      }
      if (index < count && remaining > 0) {
        auto *base = static_cast<std::uint8_t *>(vectors[index].iov_base);
        vectors[index].iov_base = base + remaining;
        vectors[index].iov_len -= remaining;
      }
      continue;
    }
    if (written < 0 && errno == EINTR) {
      continue;
    }
    if (written < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
      const int ready = wait_fd(fd, POLLOUT, deadline_ns);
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

inline bool finish_connect(int fd, std::uint64_t deadline_ns,
                           std::string &error) {
  const int ready = wait_fd(fd, POLLOUT, deadline_ns);
  if (ready != 1) {
    error = ready == 0 ? "connect timed out" : "connect failed";
    return false;
  }
  int code = 0;
  socklen_t length = sizeof(code);
  if (::getsockopt(fd, SOL_SOCKET, SO_ERROR, &code, &length) != 0) {
    error = std::string("getsockopt: ") + error_text(errno);
    return false;
  }
  if (code != 0) {
    error = std::string("connect: ") + error_text(code);
    return false;
  }
  return true;
}

inline int connect_unix(const std::string &path, std::string &error) {
  const int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
  if (fd < 0) {
    error = std::string("socket: ") + error_text(errno);
    return -1;
  }
  if (!set_nonblocking(fd)) {
    error = "could not set non-blocking mode";
    ::close(fd);
    return -1;
  }
  struct sockaddr_un address;
  std::memset(&address, 0, sizeof(address));
  address.sun_family = AF_UNIX;
  if (path.size() >= sizeof(address.sun_path)) {
    ::close(fd);
    error = "Unix socket path is too long";
    return -1;
  }
  std::memcpy(address.sun_path, path.c_str(), path.size() + 1);
  const int result = ::connect(
      fd, reinterpret_cast<struct sockaddr *>(&address), sizeof(address));
  if (result != 0) {
    if (errno != EINPROGRESS && errno != EWOULDBLOCK) {
      error = "connect " + path + ": " + error_text(errno);
      ::close(fd);
      return -1;
    }
    if (!finish_connect(fd, now_ns() + UINT64_C(5000000000), error)) {
      ::close(fd);
      return -1;
    }
  }
  return fd;
}

inline int connect_tcp(const std::string &host, int port, std::string &error) {
  struct addrinfo hints;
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
  int fd = -1;
  for (struct addrinfo *entry = result; entry != nullptr;
       entry = entry->ai_next) {
    fd = ::socket(entry->ai_family, entry->ai_socktype, entry->ai_protocol);
    if (fd < 0) {
      continue;
    }
    if (!set_nonblocking(fd)) {
      ::close(fd);
      fd = -1;
      continue;
    }
    const int status = ::connect(fd, entry->ai_addr, entry->ai_addrlen);
    if (status == 0) {
      break;
    }
    if (errno == EINPROGRESS || errno == EWOULDBLOCK) {
      if (finish_connect(fd, now_ns() + UINT64_C(5000000000), error)) {
        break;
      }
    }
    ::close(fd);
    fd = -1;
  }
  ::freeaddrinfo(result);
  if (fd < 0) {
    if (error.empty()) {
      error = "connect " + host + ":" + service + " failed";
    }
    return -1;
  }
  return fd;
}

class socket_reader {
public:
  socket_reader() { buffer_.resize(512); }
  explicit socket_reader(int fd) : fd_(fd) { buffer_.resize(512); }

  void set_fd(int fd) {
    fd_ = fd;
    begin_ = 0;
    end_ = 0;
    if (buffer_.empty()) {
      buffer_.resize(512);
    }
  }

  bool buffered() const { return begin_ < end_; }

  /* 1 = filled, 0 = deadline, -1 = fatal. */
  int read_exact(void *out, std::size_t length, std::uint64_t deadline_ns,
                 std::string &error) {
    auto *destination = static_cast<std::uint8_t *>(out);
    std::size_t done = 0;
    while (done < length) {
      if (begin_ < end_) {
        const std::size_t take = std::min(length - done, end_ - begin_);
        std::memcpy(destination + done, buffer_.data() + begin_, take);
        begin_ += take;
        done += take;
        continue;
      }
      ssize_t got = 0;
      const int result =
          read_some(destination + done, length - done, deadline_ns, got, error);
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
  // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): benchmark helper parameters are role-specific; call sites pass named values
  int read_line(std::string &line, std::size_t max_length,
                std::uint64_t deadline_ns, std::string &error) {
    for (;;) {
      const int scanned = scan_line(line, max_length, error);
      if (scanned != 0) {
        return scanned;
      }
      const int result = fill(deadline_ns, error);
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
  int read_line_available(std::string &line, std::size_t max_length,
                          std::string &error) {
    for (;;) {
      const int scanned = scan_line(line, max_length, error);
      if (scanned != 0) {
        return scanned;
      }
      if (!make_room(error)) {
        return -1;
      }
      const ssize_t got =
          ::read(fd_, buffer_.data() + end_, buffer_.size() - end_);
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
  int read_exact_available(void *out, std::size_t length, std::size_t &done,
                           std::string &error) {
    auto *destination = static_cast<std::uint8_t *>(out);
    while (done < length && begin_ < end_) {
      const std::size_t take = std::min(length - done, end_ - begin_);
      std::memcpy(destination + done, buffer_.data() + begin_, take);
      begin_ += take;
      done += take;
    }
    if (done == length) {
      return 1;
    }
    const ssize_t got = ::read(fd_, destination + done, length - done);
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
  int scan_line(std::string &line, std::size_t max_length, std::string &error) {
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
      line.assign(reinterpret_cast<const char *>(buffer_.data() + begin_),
                  length);
      begin_ = i + 1;
      return 1;
    }
    if (end_ - begin_ > max_length) {
      error = "socket line is too long";
      return -1;
    }
    return 0;
  }

  bool make_room(std::string &error) {
    if (begin_ == end_) {
      begin_ = 0;
      end_ = 0;
    }
    if (end_ == buffer_.size()) {
      if (begin_ > 0) {
        std::memmove(buffer_.data(), buffer_.data() + begin_, end_ - begin_);
        end_ -= begin_;
        begin_ = 0;
      } else {
        if (buffer_.size() >= (UINT64_C(1) << 20U)) {
          error = "socket line buffer is full";
          return false;
        }
        buffer_.resize(buffer_.size() * 2);
      }
    }
    return true;
  }

  int fill(std::uint64_t deadline_ns, std::string &error) {
    if (!make_room(error)) {
      return -1;
    }
    ssize_t got = 0;
    const int result = read_some(buffer_.data() + end_, buffer_.size() - end_,
                                 deadline_ns, got, error);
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

  // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): benchmark helper parameters are role-specific; call sites pass named values
  int read_some(void *out, std::size_t length, std::uint64_t deadline_ns,
                ssize_t &got, std::string &error) {
    for (;;) {
      const ssize_t result = ::read(fd_, out, length);
      if (result >= 0) {
        got = result;
        return 1;
      }
      if (errno == EINTR) {
        continue;
      }
      if (errno == EAGAIN || errno == EWOULDBLOCK) {
        const int ready = wait_fd(fd_, POLLIN, deadline_ns);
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

#endif /* LARGE_COMPARE_ADAPTERS_SOCKET_IO_H */
