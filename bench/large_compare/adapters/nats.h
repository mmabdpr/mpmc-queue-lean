/*
 * Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
 * SPDX-License-Identifier: CPAL-1.0
 *
 * Core NATS adapter: loopback TCP, one data subject and one reverse ack
 * subject. Frames are sent with writev from the staging buffer and received
 * into a preallocated frame; the ack subscription is confirmed before ready.
 */

#ifndef LARGE_COMPARE_ADAPTERS_NATS_H
#define LARGE_COMPARE_ADAPTERS_NATS_H

#include "adapters/socket_io.h"
#include "transport.h"

#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

namespace large_compare {

class nats_transport : public transport {
public:
  struct options {
    std::string host;
    int port = 4222;
    std::string subject;
    std::string ack_subject;
    std::uint64_t chunk = 0;
  };

  explicit nats_transport(options opts) : opts_(std::move(opts)) {
    frame_.resize(static_cast<std::size_t>(opts_.chunk + kHeaderBytes));
  }

  const char *name() const override { return "nats"; }
  bool is_shared_memory() const override { return false; }

  bool producer_open(std::string &error) override {
    if (!open_connections(error)) {
      return false;
    }
    if (!wait_pong(data_, data_reader_, now_ns() + deadline_ns(), error)) {
      return false;
    }
    const std::string subscribe = "SUB " + opts_.ack_subject + " 1\r\n";
    if (!write_all(ack_.get(), subscribe.data(), subscribe.size(),
                   now_ns() + deadline_ns(), error) ||
        !wait_pong(ack_, ack_reader_, now_ns() + deadline_ns(), error)) {
      return false;
    }
    return true;
  }

  bool consumer_open(std::string &error) override {
    if (!open_connections(error)) {
      return false;
    }
    const std::string subscribe = "SUB " + opts_.subject + " 1\r\n";
    if (!write_all(data_.get(), subscribe.data(), subscribe.size(),
                   now_ns() + deadline_ns(), error) ||
        !wait_pong(data_, data_reader_, now_ns() + deadline_ns(), error)) {
      return false;
    }
    if (!wait_pong(ack_, ack_reader_, now_ns() + deadline_ns(), error)) {
      return false;
    }
    return true;
  }

  int send(frame_header &header, std::uint64_t payload_len,
           const fill_fn &fill, std::uint64_t deadline_ns,
           std::string &error) override {
    if (!data_.valid()) {
      error = "NATS data connection is not open";
      return -1;
    }
    fill(frame_.data() + kHeaderBytes, payload_len);
    encode_header(frame_.data(), header);
    const std::uint64_t framed = kHeaderBytes + payload_len;
    const std::string prefix =
        "PUB " + opts_.subject + " " + std::to_string(framed) + "\r\n";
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
    return service_pending(data_, data_reader_, deadline_ns, error) ? 1 : -1;
  }

  int receive(chunk_view &view, std::uint64_t deadline_ns,
              std::string &error) override {
    if (!data_.valid()) {
      error = "NATS data connection is not open";
      return -1;
    }
    for (;;) {
      std::string line;
      const int result =
          data_reader_.read_line(line, 65536, deadline_ns, error);
      if (result != 1) {
        return result;
      }
      if (line == "PING") {
        if (!write_all(data_.get(), "PONG\r\n", 6, deadline_ns, error)) {
          return -1;
        }
        continue;
      }
      if (line.rfind("+OK", 0) == 0 || line.rfind("PONG", 0) == 0 ||
          line.rfind("INFO", 0) == 0) {
        continue;
      }
      if (!line.empty() && line[0] == '-') {
        error = line;
        return -1;
      }
      if (line.rfind("MSG ", 0) != 0) {
        error = "unexpected NATS line: " + line;
        return -1;
      }
      std::uint64_t length = 0;
      if (!parse_msg_line(line, opts_.subject, "1", length, error)) {
        return -1;
      }
      if (length < kHeaderBytes || length > frame_.size()) {
        error = "NATS message has an invalid length";
        return -1;
      }
      const int body = data_reader_.read_exact(frame_.data(),
                                               static_cast<std::size_t>(length),
                                               deadline_ns, error);
      if (body == 0) {
        error = "NATS message body timed out";
        return -1;
      }
      if (body < 0) {
        return -1;
      }
      if (!consume_crlf(data_reader_, deadline_ns, error)) {
        return -1;
      }
      view.data = frame_.data();
      view.size = length;
      view.token = nullptr;
      return 1;
    }
  }

  int release(chunk_view &view, std::string &error) override {
    (void)view;
    (void)error;
    return 1;
  }

  int send_ack(std::uint64_t bytes, std::uint64_t deadline_ns,
               std::string &error) override {
    if (!ack_.valid()) {
      error = "NATS ack connection is not open";
      return -1;
    }
    std::uint8_t count[8];
    put_u64(count, bytes);
    const std::string prefix = "PUB " + opts_.ack_subject + " 8\r\n";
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
    return service_pending(ack_, ack_reader_, deadline_ns, error) ? 1 : -1;
  }

  int poll_ack(std::uint64_t &bytes, std::uint64_t deadline_ns,
               std::string &error) override {
    if (!ack_.valid()) {
      error = "NATS ack connection is not open";
      return -1;
    }
    for (;;) {
      if (!ack_reader_.buffered()) {
        struct pollfd entry;
        entry.fd = ack_.get();
        entry.events = POLLIN;
        entry.revents = 0;
        if (::poll(&entry, 1, 0) <= 0) {
          return 0;
        }
      }
      std::string line;
      const std::uint64_t short_deadline =
          std::min(deadline_ns, now_ns() + 2000000);
      const int result =
          ack_reader_.read_line(line, 65536, short_deadline, error);
      if (result == 0) {
        return 0;
      }
      if (result < 0) {
        return -1;
      }
      if (line == "PING") {
        if (!write_all(ack_.get(), "PONG\r\n", 6, deadline_ns, error)) {
          return -1;
        }
        continue;
      }
      if (line.rfind("+OK", 0) == 0 || line.rfind("PONG", 0) == 0 ||
          line.rfind("INFO", 0) == 0) {
        continue;
      }
      if (!line.empty() && line[0] == '-') {
        error = line;
        return -1;
      }
      if (line.rfind("MSG ", 0) != 0) {
        error = "unexpected NATS ack line: " + line;
        return -1;
      }
      std::uint64_t length = 0;
      if (!parse_msg_line(line, opts_.ack_subject, "1", length, error)) {
        return -1;
      }
      if (length != 8) {
        error = "NATS ack has the wrong size";
        return -1;
      }
      std::uint8_t payload[8];
      const int body = ack_reader_.read_exact(payload, sizeof(payload),
                                              deadline_ns, error);
      if (body == 0) {
        error = "NATS ack body timed out";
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
  }

  void close() override {
    data_.reset();
    ack_.reset();
  }

  std::string config_json() const override {
    return "{\"host\":\"" + json_escape(opts_.host) + "\",\"port\":" +
           std::to_string(opts_.port) + ",\"subject\":\"" +
           json_escape(opts_.subject) + "\",\"ack_subject\":\"" +
           json_escape(opts_.ack_subject) + "\",\"max_payload\":" +
           std::to_string(max_payload_) + "}";
  }

  std::uint64_t max_framed_chunk() const override {
    return max_payload_ > kHeaderBytes ? max_payload_ - kHeaderBytes : 0;
  }

private:
  std::uint64_t deadline_ns() const { return 120000 * UINT64_C(1000000); }

  bool open_connections(std::string &error) {
    const int data_fd = connect_tcp(opts_.host, opts_.port, error);
    if (data_fd < 0) {
      return false;
    }
    data_.reset(data_fd);
    const int ack_fd = connect_tcp(opts_.host, opts_.port, error);
    if (ack_fd < 0) {
      return false;
    }
    ack_.reset(ack_fd);
    set_socket_buffers(data_.get(), 4 << 20);
    set_socket_buffers(ack_.get(), 1 << 20);
    data_reader_.set_fd(data_.get());
    ack_reader_.set_fd(ack_.get());

    const std::uint64_t deadline = now_ns() + 120000 * UINT64_C(1000000);
    if (!read_info(data_reader_, deadline, error)) {
      return false;
    }
    if (!read_info(ack_reader_, deadline, error)) {
      return false;
    }
    const std::string connect =
        "CONNECT {\"verbose\":false,\"pedantic\":false,\"name\":"
        "\"large_compare\",\"lang\":\"c\",\"version\":\"1\"}\r\n";
    if (!write_all(data_.get(), connect.data(), connect.size(), deadline,
                   error) ||
        !write_all(ack_.get(), connect.data(), connect.size(), deadline,
                   error)) {
      return false;
    }
    if (opts_.chunk + kHeaderBytes > max_payload_) {
      error = "chunk + 64 exceeds the NATS max_payload of " +
              std::to_string(max_payload_);
      return false;
    }
    return true;
  }

  bool read_info(socket_reader &reader, std::uint64_t deadline,
                 std::string &error) {
    std::string line;
    if (reader.read_line(line, 65536, deadline, error) != 1) {
      return false;
    }
    if (line.rfind("INFO ", 0) != 0) {
      error = "NATS did not send INFO";
      return false;
    }
    const std::string key = "\"max_payload\":";
    const std::size_t position = line.find(key);
    if (position == std::string::npos) {
      error = "NATS INFO has no max_payload";
      return false;
    }
    const char *start_digits = line.c_str() + position + key.size();
    if (*start_digits < '0' || *start_digits > '9') {
      error = "invalid NATS max_payload";
      return false;
    }
    char *end = nullptr;
    errno = 0;
    const unsigned long long value = std::strtoull(start_digits, &end, 10);
    if (errno != 0 || end == start_digits || value == 0 ||
        (*end != ',' && *end != '}' && *end != ' ' && *end != '\0')) {
      error = "invalid NATS max_payload";
      return false;
    }
    if (max_payload_ == 0) {
      max_payload_ = value;
    } else if (max_payload_ != value) {
      error = "NATS advertised different payload limits";
      return false;
    }
    return true;
  }

  bool wait_pong(fd_guard &fd, socket_reader &reader, std::uint64_t deadline,
                 std::string &error) {
    if (!write_all(fd.get(), "PING\r\n", 6, deadline, error)) {
      return false;
    }
    for (;;) {
      std::string line;
      const int result = reader.read_line(line, 65536, deadline, error);
      if (result != 1) {
        return false;
      }
      if (line == "PONG") {
        return true;
      }
      if (line == "PING") {
        if (!write_all(fd.get(), "PONG\r\n", 6, deadline, error)) {
          return false;
        }
        continue;
      }
      if (line.rfind("+OK", 0) == 0 || line.rfind("INFO", 0) == 0) {
        continue;
      }
      if (!line.empty() && line[0] == '-') {
        error = line;
        return false;
      }
      error = "unexpected NATS handshake line: " + line;
      return false;
    }
  }

  bool service_pending(fd_guard &fd, socket_reader &reader,
                       std::uint64_t deadline, std::string &error) {
    if (!reader.buffered()) {
      struct pollfd entry;
      entry.fd = fd.get();
      entry.events = POLLIN;
      entry.revents = 0;
      if (::poll(&entry, 1, 0) <= 0) {
        return true;
      }
    }
    std::string line;
    const std::uint64_t short_deadline = std::min(deadline, now_ns() + 2000000);
    const int result =
        reader.read_line(line, 65536, short_deadline, error);
    if (result == 0) {
      return true;
    }
    if (result < 0) {
      return false;
    }
    if (line == "PING") {
      return write_all(fd.get(), "PONG\r\n", 6, deadline, error);
    }
    if (!line.empty() && line[0] == '-') {
      error = line;
      return false;
    }
    if (line.rfind("MSG ", 0) == 0) {
      error = "unexpected NATS message on a publish connection";
      return false;
    }
    return true;
  }

  static bool parse_msg_line(const std::string &line,
                             const std::string &subject,
                             const std::string &sid, std::uint64_t &length,
                             std::string &error) {
    std::size_t positions[3];
    std::size_t found = 0;
    for (std::size_t i = 0; i < line.size() && found < 3; ++i) {
      if (line[i] == ' ') {
        positions[found++] = i;
      }
    }
    if (found != 3) {
      error = "malformed NATS MSG line";
      return false;
    }
    const std::string field_subject =
        line.substr(positions[0] + 1, positions[1] - positions[0] - 1);
    const std::string field_sid =
        line.substr(positions[1] + 1, positions[2] - positions[1] - 1);
    const std::string field_length = line.substr(positions[2] + 1);
    if (line.rfind("MSG ", 0) != 0 || field_subject != subject ||
        field_sid != sid || field_length.empty()) {
      error = "NATS MSG does not match the subscription";
      return false;
    }
    for (char c : field_length) {
      if (c < '0' || c > '9') {
        error = "malformed NATS MSG length";
        return false;
      }
    }
    char *end = nullptr;
    errno = 0;
    const unsigned long long value =
        std::strtoull(field_length.c_str(), &end, 10);
    if (errno != 0 || end == field_length.c_str() || *end != '\0') {
      error = "malformed NATS MSG length";
      return false;
    }
    length = value;
    return true;
  }

  static bool consume_crlf(socket_reader &reader, std::uint64_t deadline_ns,
                           std::string &error) {
    std::uint8_t crlf[2];
    const int result =
        reader.read_exact(crlf, sizeof(crlf), deadline_ns, error);
    return result == 1 && crlf[0] == '\r' && crlf[1] == '\n';
  }

  options opts_;
  fd_guard data_;
  fd_guard ack_;
  socket_reader data_reader_;
  socket_reader ack_reader_;
  std::vector<std::uint8_t> frame_;
  std::uint64_t max_payload_ = 0;
};

} // namespace large_compare

#endif /* LARGE_COMPARE_ADAPTERS_NATS_H */
