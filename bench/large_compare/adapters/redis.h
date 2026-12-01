/*
 * Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
 * SPDX-License-Identifier: CPAL-1.0
 *
 * Redis 7.4 adapter: Unix socket, one LPUSH/RPOP data connection and one
 * reverse list for cumulative credit returns. Frames are sent with writev
 * directly from the staging buffer; replies are parsed into preallocated
 * buffers, never per-message std::string payloads.
 */

#ifndef LARGE_COMPARE_ADAPTERS_REDIS_H
#define LARGE_COMPARE_ADAPTERS_REDIS_H

#include "adapters/socket_io.h"
#include "transport.h"

#include <cstdio>
#include <string>
#include <vector>

namespace large_compare {

class redis_transport : public transport {
public:
  struct options {
    std::string socket_path;
    std::string data_key;
    std::string ack_key;
    std::uint64_t chunk = 0;
  };

  explicit redis_transport(options opts) : opts_(std::move(opts)) {
    frame_.resize(static_cast<std::size_t>(opts_.chunk + kHeaderBytes));
  }

  const char *name() const override { return "redis"; }
  bool is_shared_memory() const override { return false; }

  bool producer_open(std::string &error) override {
    if (!open_connections(error)) {
      return false;
    }
    const std::uint64_t deadline = now_ns() + UINT64_C(120000) * 1000000;
    const std::string command = "*3\r\n$3\r\nDEL\r\n" +
                                bulk(opts_.data_key) + bulk(opts_.ack_key);
    return command_integer(data_, data_reader_, command, deadline, error);
  }

  bool consumer_open(std::string &error) override {
    return open_connections(error);
  }

  int send(frame_header &header, std::uint64_t payload_len,
           const fill_fn &fill, std::uint64_t deadline_ns,
           std::string &error) override {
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
      return -1;
    }
    ++outstanding_;
    if (outstanding_ >= 4 ||
        (header.flags & static_cast<std::uint16_t>(kFlagLast)) != 0) {
      if (!drain_replies(deadline_ns, error)) {
        return -1;
      }
    }
    return 1;
  }

  int receive(chunk_view &view, std::uint64_t deadline_ns,
              std::string &error) override {
    if (!data_.valid()) {
      error = "redis data connection is not open";
      return -1;
    }
    const std::string command = "*2\r\n$4\r\nRPOP\r\n" + bulk(opts_.data_key);
    if (!write_all(data_.get(), command.data(), command.size(), deadline_ns,
                   error)) {
      return -1;
    }
    char kind = 0;
    long long length = 0;
    const int header = read_reply(data_reader_, deadline_ns, kind, length,
                                  error);
    if (header != 1) {
      return header;
    }
    if (kind != '$') {
      error = kind == '-' ? error : "expected a Redis bulk reply";
      return -1;
    }
    if (length == -1) {
      return 0;
    }
    if (length < 0) {
      error = "invalid Redis bulk length";
      return -1;
    }
    if (length < static_cast<long long>(kHeaderBytes) ||
        static_cast<std::uint64_t>(length) > frame_.size()) {
      error = "Redis bulk reply has an invalid length";
      return -1;
    }
    const int body = data_reader_.read_exact(frame_.data(),
                                             static_cast<std::size_t>(length),
                                             deadline_ns, error);
    if (body == 0) {
      error = "Redis bulk body timed out";
      return -1;
    }
    if (body < 0) {
      return -1;
    }
    if (!consume_crlf(data_reader_, deadline_ns, error)) {
      return -1;
    }
    view.data = frame_.data();
    view.size = static_cast<std::uint64_t>(length);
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
      return -1;
    }
    return expect_integer(ack_reader_, deadline_ns, error) ? 1 : -1;
  }

  int poll_ack(std::uint64_t &bytes, std::uint64_t deadline_ns,
               std::string &error) override {
    if (!ack_.valid()) {
      error = "redis ack connection is not open";
      return -1;
    }
    const std::string command = "*2\r\n$4\r\nRPOP\r\n" + bulk(opts_.ack_key);
    if (!write_all(ack_.get(), command.data(), command.size(), deadline_ns,
                   error)) {
      return -1;
    }
    char kind = 0;
    long long length = 0;
    const int header = read_reply(ack_reader_, deadline_ns, kind, length,
                                  error);
    if (header != 1) {
      return header;
    }
    if (kind != '$') {
      error = kind == '-' ? error : "expected a Redis bulk reply";
      return -1;
    }
    if (length == -1) {
      return 0;
    }
    if (length < 0) {
      error = "invalid Redis ack length";
      return -1;
    }
    if (length != 8) {
      error = "Redis ack has the wrong size";
      return -1;
    }
    std::uint8_t payload[8];
    const int body = ack_reader_.read_exact(payload, sizeof(payload),
                                            deadline_ns, error);
    if (body == 0) {
      error = "Redis ack body timed out";
      return -1;
    }
    if (body < 0) {
      return -1;
    }
    if (!consume_crlf(ack_reader_, deadline_ns, error)) {
      return -1;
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
           "\",\"ack_key\":\"" + json_escape(opts_.ack_key) + "\"}";
  }

private:
  static std::string bulk(const std::string &value) {
    return "$" + std::to_string(value.size()) + "\r\n" + value + "\r\n";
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
    set_socket_buffers(data_.get(), 4 << 20);
    set_socket_buffers(ack_.get(), 1 << 20);
    data_reader_.set_fd(data_.get());
    ack_reader_.set_fd(ack_.get());
    return true;
  }

  static int read_reply(socket_reader &reader, std::uint64_t deadline_ns,
                        char &kind, long long &number, std::string &error) {
    std::string line;
    const int result = reader.read_line(line, 4096, deadline_ns, error);
    if (result != 1) {
      return result;
    }
    if (line.size() < 2) {
      error = "short Redis reply";
      return -1;
    }
    kind = line[0];
    if (kind == '-' || kind == '+') {
      error = line;
      return 1;
    }
    char *end = nullptr;
    errno = 0;
    number = std::strtoll(line.c_str() + 1, &end, 10);
    if (errno != 0 || end == line.c_str() + 1 || *end != '\0') {
      error = "invalid Redis numeric reply";
      return -1;
    }
    return 1;
  }

  static bool consume_crlf(socket_reader &reader, std::uint64_t deadline_ns,
                           std::string &error) {
    std::uint8_t crlf[2];
    const int result = reader.read_exact(crlf, sizeof(crlf), deadline_ns,
                                         error);
    return result == 1 && crlf[0] == '\r' && crlf[1] == '\n';
  }

  static bool expect_integer(socket_reader &reader, std::uint64_t deadline_ns,
                             std::string &error) {
    char kind = 0;
    long long number = 0;
    if (read_reply(reader, deadline_ns, kind, number, error) != 1) {
      return false;
    }
    if (kind != ':') {
      if (kind != '-') {
        error = "expected a Redis integer reply";
      }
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
  std::uint64_t outstanding_ = 0;
};

} // namespace large_compare

#endif /* LARGE_COMPARE_ADAPTERS_REDIS_H */
