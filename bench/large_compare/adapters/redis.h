/*
 * Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
 * SPDX-License-Identifier: CPAL-1.0
 *
 * Redis 7.4 adapter: Unix socket, one LPUSH/BRPOP data connection and one
 * reverse list for cumulative credit returns. Frames are sent with writev
 * directly from the staging buffer; replies are parsed into preallocated
 * buffers, never per-message std::string payloads.
 *
 * Destructive commands are never retried after an ambiguous timeout. The
 * consumer uses BRPOP with a bounded server-side timeout, so an empty result
 * is a completed nil reply and the connection is always in a known state.
 * The producer keeps one outstanding RPOP on the ack connection; a partial or
 * timed-out reply fails the run instead of issuing a second destructive read.
 */

#ifndef LARGE_COMPARE_ADAPTERS_REDIS_H
#define LARGE_COMPARE_ADAPTERS_REDIS_H

#include "adapters/socket_io.h"
#include "transport.h"

#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

namespace large_compare {

namespace redis_detail {

struct reply_header {
  char type = 0;       /* '+', ':', '$', or '*' */
  long long value = 0; /* integer value or bulk/array length; -1 is nil */
};

/*
 * 1 = header read, 0 = deadline, -1 = fatal. An error reply ('-') is fatal
 * and its text is returned in `error`.
 */
inline int read_header(socket_reader &reader, std::uint64_t deadline_ns,
                       reply_header &header, std::string &error) {
  std::string line;
  const int result = reader.read_line(line, 4096, deadline_ns, error);
  if (result != 1) {
    return result;
  }
  if (line.size() < 2) {
    error = "short Redis reply";
    return -1;
  }
  header.type = line[0];
  if (header.type == '-') {
    error = line;
    return -1;
  }
  if (header.type == '+') {
    header.value = 0;
    return 1;
  }
  if (header.type != ':' && header.type != '$' && header.type != '*') {
    error = "unknown Redis reply type";
    return -1;
  }
  char *end = nullptr;
  errno = 0;
  const long long value = std::strtoll(line.c_str() + 1, &end, 10);
  if (errno != 0 || end == line.c_str() + 1 || *end != '\0') {
    error = "invalid Redis numeric reply";
    return -1;
  }
  header.value = value;
  return 1;
}

/* 1 = body and CRLF read, 0 = deadline, -1 = fatal. */
inline int read_bulk_body(socket_reader &reader, std::uint8_t *out,
                          std::size_t capacity, long long length,
                          std::uint64_t deadline_ns, std::string &error) {
  if (length < 0 || static_cast<std::uint64_t>(length) > capacity) {
    error = "Redis bulk reply has an invalid length";
    return -1;
  }
  const int body = reader.read_exact(out, static_cast<std::size_t>(length),
                                     deadline_ns, error);
  if (body != 1) {
    return body;
  }
  std::uint8_t crlf[2];
  const int tail = reader.read_exact(crlf, sizeof(crlf), deadline_ns, error);
  if (tail != 1) {
    return tail;
  }
  if (crlf[0] != '\r' || crlf[1] != '\n') {
    error = "Redis bulk reply is missing CRLF";
    return -1;
  }
  return 1;
}

/*
 * Parse a BRPOP two-element array reply into `frame`.
 * 1 = value, 0 = nil (the server-side timeout completed), -1 = fatal,
 * -2 = the deadline expired with an incomplete reply. A -2 result means the
 * command may still hold a popped element, so the caller must treat it as
 * terminal and must not retry the read.
 */
inline int read_brpop_reply(socket_reader &reader, std::uint8_t *frame,
                            std::size_t capacity, std::uint64_t deadline_ns,
                            long long &value_length, std::string &error) {
  reply_header header;
  const int result = read_header(reader, deadline_ns, header, error);
  if (result == 0) {
    return -2;
  }
  if (result < 0) {
    return -1;
  }
  if (header.type == '*' && header.value == -1) {
    return 0;
  }
  if (header.type != '*' || header.value != 2) {
    error = "expected a two-element Redis array reply";
    return -1;
  }

  reply_header key_header;
  const int key_result = read_header(reader, deadline_ns, key_header, error);
  if (key_result == 0) {
    return -2;
  }
  if (key_result < 0) {
    return -1;
  }
  std::uint8_t key[4096];
  if (key_header.type != '$' || key_header.value < 0 ||
      static_cast<std::uint64_t>(key_header.value) > sizeof(key)) {
    error = "invalid Redis array key element";
    return -1;
  }
  const int key_body =
      read_bulk_body(reader, key, sizeof(key), key_header.value, deadline_ns,
                     error);
  if (key_body == 0) {
    return -2;
  }
  if (key_body < 0) {
    return -1;
  }

  reply_header value_header;
  const int value_result =
      read_header(reader, deadline_ns, value_header, error);
  if (value_result == 0) {
    return -2;
  }
  if (value_result < 0) {
    return -1;
  }
  if (value_header.type != '$' || value_header.value < 0) {
    error = "invalid Redis array value element";
    return -1;
  }
  const int value_body =
      read_bulk_body(reader, frame, capacity, value_header.value, deadline_ns,
                     error);
  if (value_body == 0) {
    return -2;
  }
  if (value_body == 1) {
    value_length = value_header.value;
  }
  return value_body;
}

/*
 * Parse an RPOP bulk reply for an 8-byte cumulative ack.
 * 1 = ack, 0 = nil, -1 = fatal, -2 = deadline with an incomplete reply.
 */
inline int read_ack_reply(socket_reader &reader, std::uint8_t out[8],
                          std::uint64_t deadline_ns, std::string &error) {
  reply_header header;
  const int result = read_header(reader, deadline_ns, header, error);
  if (result == 0) {
    return -2;
  }
  if (result < 0) {
    return -1;
  }
  if (header.type == '$' && header.value == -1) {
    return 0;
  }
  if (header.type != '$' || header.value != 8) {
    error = "Redis ack has the wrong size";
    return -1;
  }
  const int body = read_bulk_body(reader, out, 8, header.value, deadline_ns,
                                  error);
  if (body == 0) {
    return -2;
  }
  return body;
}

} // namespace redis_detail

class redis_transport : public transport {
public:
  struct options {
    std::string socket_path;
    std::string data_key;
    std::string ack_key;
    std::uint64_t chunk = 0;
    /* Server-side BRPOP timeout. It bounds an empty poll without relying on
     * a client-side deadline or a second destructive command. */
    int block_timeout_ms = 50;
    std::uint64_t pipeline_depth = 4;
  };

  explicit redis_transport(options opts) : opts_(std::move(opts)) {
    if (opts_.pipeline_depth == 0) {
      opts_.pipeline_depth = 1;
    }
    if (opts_.block_timeout_ms <= 0) {
      opts_.block_timeout_ms = 50;
    }
    frame_.resize(static_cast<std::size_t>(opts_.chunk + kHeaderBytes));
    block_timeout_ = format_timeout(opts_.block_timeout_ms);
  }

  const char *name() const override { return "redis"; }
  bool is_shared_memory() const override { return false; }

  bool producer_open(std::string &error) override {
    if (!open_connections(error)) {
      return false;
    }
    const std::uint64_t deadline = now_ns() + UINT64_C(5000000000);
    const std::string command = "*3\r\n$3\r\nDEL\r\n" +
                                bulk(opts_.data_key) + bulk(opts_.ack_key);
    if (!command_integer(data_, data_reader_, command, deadline, error)) {
      set_terminal(error);
      return false;
    }
    return true;
  }

  bool consumer_open(std::string &error) override {
    return open_connections(error);
  }

  int send(frame_header &header, std::uint64_t payload_len,
           const fill_fn &fill, std::uint64_t deadline_ns,
           std::string &error) override {
    if (!check_terminal(error)) {
      return -1;
    }
    if (!data_.valid()) {
      error = "redis data connection is not open";
      return -1;
    }
    fill(frame_.data() + kHeaderBytes, payload_len);
    encode_header(frame_.data(), header);
    const std::uint64_t framed = kHeaderBytes + payload_len;
    const std::string prefix = "*3\r\n$5\r\nLPUSH\r\n" +
                               bulk(opts_.data_key) +
                               "$" + std::to_string(framed) + "\r\n";
    struct iovec vectors[3];
    vectors[0].iov_base = const_cast<char *>(prefix.data());
    vectors[0].iov_len = prefix.size();
    vectors[1].iov_base = frame_.data();
    vectors[1].iov_len = static_cast<std::size_t>(framed);
    vectors[2].iov_base = const_cast<char *>("\r\n");
    vectors[2].iov_len = 2;
    if (!writev_all(data_.get(), vectors, 3, deadline_ns, error)) {
      set_terminal("Redis LPUSH write failed with a partially written command");
      return -1;
    }
    ++outstanding_;
    if (outstanding_ >= opts_.pipeline_depth ||
        (header.flags & static_cast<std::uint16_t>(kFlagLast)) != 0) {
      if (!drain_replies(deadline_ns, error)) {
        set_terminal(error);
        return -1;
      }
    }
    return 1;
  }

  int receive(chunk_view &view, std::uint64_t deadline_ns,
              std::string &error) override {
    if (!check_terminal(error)) {
      return -1;
    }
    if (!data_.valid()) {
      error = "redis data connection is not open";
      return -1;
    }
    if (!data_pending_) {
      const std::string command = "*3\r\n$5\r\nBRPOP\r\n" +
                                  bulk(opts_.data_key) +
                                  bulk(block_timeout_);
      if (!write_all(data_.get(), command.data(), command.size(), deadline_ns,
                     error)) {
        set_terminal("Redis BRPOP command write failed");
        return -1;
      }
      data_pending_ = true;
    }
    long long value_length = 0;
    const int result = redis_detail::read_brpop_reply(
        data_reader_, frame_.data(), frame_.size(), deadline_ns, value_length,
        error);
    if (result == -2) {
      set_terminal(
          "Redis BRPOP reply was incomplete before the deadline; the "
          "outstanding destructive command is terminal");
      return -1;
    }
    data_pending_ = false;
    if (result < 0) {
      set_terminal(error);
      return -1;
    }
    if (result == 0) {
      return 0;
    }
    view.data = frame_.data();
    view.size = static_cast<std::uint64_t>(value_length);
    view.token = nullptr;
    return 1;
  }

  int release(chunk_view &view, std::string &error) override {
    (void)view;
    (void)error;
    return 1;
  }

  int send_ack(std::uint64_t bytes, std::uint64_t deadline_ns,
               std::string &error) override {
    if (!check_terminal(error)) {
      return -1;
    }
    if (!ack_.valid()) {
      error = "redis ack connection is not open";
      return -1;
    }
    std::uint8_t count[8];
    put_u64(count, bytes);
    const std::string prefix = "*3\r\n$5\r\nLPUSH\r\n" +
                               bulk(opts_.ack_key) + "$8\r\n";
    struct iovec vectors[3];
    vectors[0].iov_base = const_cast<char *>(prefix.data());
    vectors[0].iov_len = prefix.size();
    vectors[1].iov_base = count;
    vectors[1].iov_len = sizeof(count);
    vectors[2].iov_base = const_cast<char *>("\r\n");
    vectors[2].iov_len = 2;
    if (!writev_all(ack_.get(), vectors, 3, deadline_ns, error)) {
      set_terminal("Redis ack LPUSH write failed");
      return -1;
    }
    if (!expect_integer(ack_reader_, deadline_ns, error)) {
      set_terminal(error.empty() ? "Redis ack reply timed out"
                                 : "Redis ack reply is terminal: " + error);
      return -1;
    }
    return 1;
  }

  int poll_ack(std::uint64_t &bytes, std::uint64_t deadline_ns,
               std::string &error) override {
    if (!check_terminal(error)) {
      return -1;
    }
    if (!ack_.valid()) {
      error = "redis ack connection is not open";
      return -1;
    }
    if (!ack_pending_) {
      const std::string command = "*2\r\n$4\r\nRPOP\r\n" +
                                  bulk(opts_.ack_key);
      if (!write_all(ack_.get(), command.data(), command.size(), deadline_ns,
                     error)) {
        set_terminal("Redis ack RPOP command write failed");
        return -1;
      }
      ack_pending_ = true;
    }
    std::uint8_t payload[8];
    const int result = redis_detail::read_ack_reply(
        ack_reader_, payload, deadline_ns, error);
    if (result == -2) {
      set_terminal(
          "Redis ack RPOP reply was incomplete before the deadline; the "
          "outstanding destructive command is terminal");
      return -1;
    }
    ack_pending_ = false;
    if (result < 0) {
      set_terminal(error);
      return -1;
    }
    if (result == 0) {
      return 0;
    }
    bytes = get_u64(payload);
    return 1;
  }

  void close() override {
    data_.reset();
    ack_.reset();
  }

  std::string config_json() const override {
    return "{\"socket\":\"" + json_escape(opts_.socket_path) +
           "\",\"data_key\":\"" + json_escape(opts_.data_key) +
           "\",\"ack_key\":\"" + json_escape(opts_.ack_key) +
           "\",\"chunk\":" + std::to_string(opts_.chunk) +
           ",\"data_mode\":\"brpop\",\"block_timeout_ms\":" +
           std::to_string(opts_.block_timeout_ms) +
           ",\"ack_mode\":\"rpop\""
           ",\"pipeline_depth\":" + std::to_string(opts_.pipeline_depth) +
           ",\"data_sndbuf\":" + std::to_string(data_tuning_.sndbuf) +
           ",\"data_rcvbuf\":" + std::to_string(data_tuning_.rcvbuf) +
           ",\"ack_sndbuf\":" + std::to_string(ack_tuning_.sndbuf) +
           ",\"ack_rcvbuf\":" + std::to_string(ack_tuning_.rcvbuf) +
           ",\"buffer_error\":\"" + json_escape(buffer_error_) + "\"}";
  }

private:
  static std::string format_timeout(int milliseconds) {
    char buffer[32];
    std::snprintf(buffer, sizeof(buffer), "%.3f",
                  static_cast<double>(milliseconds) / 1000.0);
    return std::string(buffer);
  }

  static std::string bulk(const std::string &value) {
    return "$" + std::to_string(value.size()) + "\r\n" + value + "\r\n";
  }

  bool check_terminal(std::string &error) const {
    if (!terminal_) {
      return true;
    }
    error = terminal_error_.empty() ? "Redis connection is terminal"
                                    : terminal_error_;
    return false;
  }

  void set_terminal(const std::string &error) {
    terminal_ = true;
    if (terminal_error_.empty()) {
      terminal_error_ = error.empty() ? "Redis connection is terminal" : error;
    }
  }

  bool open_connections(std::string &error) {
    const int data_fd = connect_unix(opts_.socket_path, error);
    if (data_fd < 0) {
      return false;
    }
    data_.reset(data_fd);
    const int ack_fd = connect_unix(opts_.socket_path, error);
    if (ack_fd < 0) {
      return false;
    }
    ack_.reset(ack_fd);
    tune_socket_buffers(data_.get(), 4 << 20, 4 << 20, data_tuning_);
    tune_socket_buffers(ack_.get(), 1 << 20, 1 << 20, ack_tuning_);
    buffer_error_ = data_tuning_.error;
    if (!ack_tuning_.error.empty()) {
      if (!buffer_error_.empty()) {
        buffer_error_ += "; ";
      }
      buffer_error_ += "ack: " + ack_tuning_.error;
    }
    data_reader_.set_fd(data_.get());
    ack_reader_.set_fd(ack_.get());
    return true;
  }

  static bool expect_integer(socket_reader &reader, std::uint64_t deadline_ns,
                             std::string &error) {
    redis_detail::reply_header header;
    const int result = redis_detail::read_header(reader, deadline_ns, header,
                                                 error);
    if (result != 1) {
      if (result == 0) {
        error = "Redis integer reply timed out";
      }
      return false;
    }
    if (header.type != ':') {
      error = "expected a Redis integer reply";
      return false;
    }
    return true;
  }

  bool command_integer(fd_guard &fd, socket_reader &reader,
                       const std::string &command, std::uint64_t deadline_ns,
                       std::string &error) {
    if (!write_all(fd.get(), command.data(), command.size(), deadline_ns,
                   error)) {
      return false;
    }
    return expect_integer(reader, deadline_ns, error);
  }

  bool drain_replies(std::uint64_t deadline_ns, std::string &error) {
    while (outstanding_ > 0) {
      if (!expect_integer(data_reader_, deadline_ns, error)) {
        return false;
      }
      --outstanding_;
    }
    return true;
  }

  options opts_;
  fd_guard data_;
  fd_guard ack_;
  socket_reader data_reader_;
  socket_reader ack_reader_;
  std::vector<std::uint8_t> frame_;
  socket_tuning data_tuning_;
  socket_tuning ack_tuning_;
  std::string buffer_error_;
  std::string block_timeout_;
  std::uint64_t outstanding_ = 0;
  bool data_pending_ = false;
  bool ack_pending_ = false;
  bool terminal_ = false;
  std::string terminal_error_;
};

} // namespace large_compare

#endif /* LARGE_COMPARE_ADAPTERS_REDIS_H */
