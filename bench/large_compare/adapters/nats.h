/*
 * Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
 * SPDX-License-Identifier: CPAL-1.0
 *
 * Core NATS adapter: loopback TCP, one data subject and one reverse ack
 * subject. Frames are sent with writev from the staging buffer and received
 * into a preallocated frame; the ack subscription is confirmed before ready.
 *
 * The control path is nonblocking: poll_ack never waits for a partial ACK
 * line or body. TCP_NODELAY is enabled and verified on both connections.
 * Advertised INFO limits (max_payload, max_pending, max_control_line) are
 * parsed before sending; a row that cannot fit fails instead of relying on a
 * server-side disconnect.
 */

#ifndef LARGE_COMPARE_ADAPTERS_NATS_H
#define LARGE_COMPARE_ADAPTERS_NATS_H

#include "adapters/socket_io.h"
#include "transport.h"

#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

namespace large_compare {
namespace nats_detail {

struct info_fields {
  bool has_max_payload = false;
  bool has_max_pending = false;
  bool has_max_control_line = false;
  bool has_version = false;
  bool has_server_id = false;
  bool has_server_name = false;
  bool has_auth_required = false;
  bool auth_required = false;
  bool has_tls_required = false;
  bool tls_required = false;
  std::uint64_t max_payload = 0;
  std::uint64_t max_pending = 0;
  std::uint64_t max_control_line = 0;
  std::string version;
  std::string server_id;
  std::string server_name;
};

inline bool find_key(const std::string &json, const char *key,
                     std::size_t &after) {
  const std::string needle = std::string("\"") + key + "\"";
  std::size_t search = 0;
  for (;;) {
    const std::size_t position = json.find(needle, search);
    if (position == std::string::npos) {
      return false;
    }
    std::size_t before = position;
    while (before > 0 &&
           (json[before - 1] == ' ' || json[before - 1] == '\t')) {
      --before;
    }
    if (before == 0 || json[before - 1] == '{' || json[before - 1] == ',') {
      after = position + needle.size();
      return true;
    }
    search = position + needle.size();
  }
}

// NOLINTBEGIN(bugprone-easily-swappable-parameters): benchmark helper parameters are role-specific; call sites pass named values
inline bool find_json_u64(const std::string &json, const char *key,
                          std::uint64_t &value, bool &found) {
  found = false;
  std::size_t position = 0;
  if (!find_key(json, key, position)) {
    return true;
  }
  while (position < json.size() &&
         (json[position] == ' ' || json[position] == '\t')) {
    ++position;
  }
  if (position >= json.size() || json[position] != ':') {
    return false;
  }
  ++position;
  while (position < json.size() &&
         (json[position] == ' ' || json[position] == '\t')) {
    ++position;
  }
  if (position >= json.size() || json[position] < '0' || json[position] > '9') {
    return false;
  }
  char *end = nullptr;
  errno = 0;
  const unsigned long long parsed =
      std::strtoull(json.c_str() + position, &end, 10);
  if (errno != 0 || end == json.c_str() + position) {
    return false;
  }
  if (*end != ',' && *end != '}' && *end != ' ' && *end != '\t' &&
      *end != '\r') {
    return false;
  }
  value = parsed;
  found = true;
  return true;
}
// NOLINTEND(bugprone-easily-swappable-parameters)

inline bool find_json_string(const std::string &json, const char *key,
                             std::string &value, bool &found) {
  found = false;
  std::size_t position = 0;
  if (!find_key(json, key, position)) {
    return true;
  }
  while (position < json.size() &&
         (json[position] == ' ' || json[position] == '\t')) {
    ++position;
  }
  if (position >= json.size() || json[position] != ':') {
    return false;
  }
  ++position;
  while (position < json.size() &&
         (json[position] == ' ' || json[position] == '\t')) {
    ++position;
  }
  if (position >= json.size() || json[position] != '"') {
    return false;
  }
  ++position;
  std::string parsed;
  while (position < json.size()) {
    const char c = json[position++];
    if (c == '"') {
      value = parsed;
      found = true;
      return true;
    }
    if (c == '\\') {
      if (position >= json.size()) {
        return false;
      }
      const char escape = json[position++];
      switch (escape) {
      case '"':
      case '\\':
      case '/':
        parsed += escape;
        break;
      case 'n':
        parsed += '\n';
        break;
      case 't':
        parsed += '\t';
        break;
      default:
        return false;
      }
      continue;
    }
    parsed += c;
  }
  return false;
}

// NOLINTBEGIN(bugprone-easily-swappable-parameters): benchmark helper parameters are role-specific; call sites pass named values
inline bool find_json_bool(const std::string &json, const char *key,
                           bool &value, bool &found) {
  found = false;
  std::size_t position = 0;
  if (!find_key(json, key, position)) {
    return true;
  }
  while (position < json.size() &&
         (json[position] == ' ' || json[position] == '\t')) {
    ++position;
  }
  if (position >= json.size() || json[position] != ':') {
    return false;
  }
  ++position;
  while (position < json.size() &&
         (json[position] == ' ' || json[position] == '\t')) {
    ++position;
  }
  if (json.compare(position, 4, "true") == 0) {
    value = true;
    found = true;
    return true;
  }
  if (json.compare(position, 5, "false") == 0) {
    value = false;
    found = true;
    return true;
  }
  return false;
}
// NOLINTEND(bugprone-easily-swappable-parameters)

/* Parse an INFO line into optional fields. Missing fields stay unset. */
inline bool parse_info_line(const std::string &line, info_fields &out,
                            std::string &error) {
  if (line.rfind("INFO ", 0) != 0) {
    error = "NATS did not send INFO";
    return false;
  }
  const std::string json = line.substr(5);
  if (!find_json_u64(json, "max_payload", out.max_payload,
                     out.has_max_payload) ||
      !find_json_u64(json, "max_pending", out.max_pending,
                     out.has_max_pending) ||
      !find_json_u64(json, "max_control_line", out.max_control_line,
                     out.has_max_control_line) ||
      !find_json_string(json, "version", out.version, out.has_version) ||
      !find_json_string(json, "server_id", out.server_id, out.has_server_id) ||
      !find_json_string(json, "server_name", out.server_name,
                        out.has_server_name) ||
      !find_json_bool(json, "auth_required", out.auth_required,
                      out.has_auth_required) ||
      !find_json_bool(json, "tls_required", out.tls_required,
                      out.has_tls_required)) {
    error = "malformed NATS INFO";
    return false;
  }
  return true;
}

inline bool parse_msg_line(const std::string &line, const std::string &subject,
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
  for (const char c : field_length) {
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

/*
 * Ack-body state that survives a nonblocking poll returning 0. The MSG line
 * has already been consumed, so a partial 8-byte body and its trailing CRLF
 * must be resumed, never reparsed.
 */
struct ack_state {
  bool body_pending = false;
  std::uint8_t payload[8] = {0, 0, 0, 0, 0, 0, 0, 0};
  std::size_t payload_filled = 0;
  std::uint8_t crlf[2] = {0, 0};
  std::size_t crlf_filled = 0;
};

/*
 * Nonblocking ACK poll.
 * 1 = one ack, 0 = no complete ack available right now, -1 = fatal.
 * Partial lines/bodies stay in the reader and in `state`.
 */
inline int poll_ack(fd_guard &fd, socket_reader &reader,
                    const std::string &subject, const std::string &sid,
                    ack_state &state, std::uint64_t &bytes,
                    std::uint64_t deadline_ns, std::string &error) {
  for (;;) {
    if (!state.body_pending) {
      std::string line;
      const int result = reader.read_line_available(line, 65536, error);
      if (result != 1) {
        return result;
      }
      if (line == "PING") {
        if (!write_all(fd.get(), "PONG\r\n", 6, deadline_ns, error)) {
          return -1;
        }
        continue;
      }
      if (line.rfind("+OK", 0) == 0 || line == "PONG" ||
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
      if (!parse_msg_line(line, subject, sid, length, error)) {
        return -1;
      }
      if (length != 8) {
        error = "NATS ack has the wrong size";
        return -1;
      }
      state.body_pending = true;
      state.payload_filled = 0;
      state.crlf_filled = 0;
    }
    if (state.payload_filled < sizeof(state.payload)) {
      const int body = reader.read_exact_available(
          state.payload, sizeof(state.payload), state.payload_filled, error);
      if (body != 1) {
        return body;
      }
    }
    if (state.crlf_filled < sizeof(state.crlf)) {
      const int tail = reader.read_exact_available(
          state.crlf, sizeof(state.crlf), state.crlf_filled, error);
      if (tail != 1) {
        return tail;
      }
      if (state.crlf[0] != '\r' || state.crlf[1] != '\n') {
        error = "NATS ack is missing CRLF";
        return -1;
      }
    }
    bytes = get_u64(state.payload);
    state = ack_state{};
    return 1;
  }
}

} // namespace nats_detail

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
    return check_control_line(subscribe, error) &&
           write_all(ack_.get(), subscribe.data(), subscribe.size(),
                     now_ns() + deadline_ns(), error) &&
           wait_pong(ack_, ack_reader_, now_ns() + deadline_ns(), error);
  }

  bool consumer_open(std::string &error) override {
    if (!open_connections(error)) {
      return false;
    }
    const std::string subscribe = "SUB " + opts_.subject + " 1\r\n";
    if (!check_control_line(subscribe, error) ||
        !write_all(data_.get(), subscribe.data(), subscribe.size(),
                   now_ns() + deadline_ns(), error) ||
        !wait_pong(data_, data_reader_, now_ns() + deadline_ns(), error)) {
      return false;
    }
    if (!wait_pong(ack_, ack_reader_, now_ns() + deadline_ns(), error)) {
      return false;
    }
    return true;
  }

  int send(frame_header &header, std::uint64_t payload_len, const fill_fn &fill,
           std::uint64_t deadline_ns, std::string &error) override {
    if (!check_terminal(error)) {
      return -1;
    }
    if (!data_.valid()) {
      error = "NATS data connection is not open";
      return -1;
    }
    fill(frame_.data() + kHeaderBytes, payload_len);
    encode_header(frame_.data(), header);
    const std::uint64_t framed = kHeaderBytes + payload_len;
    if (framed > limits_.max_payload) {
      error = "NATS frame exceeds max_payload";
      set_terminal(error);
      return -1;
    }
    const std::string prefix =
        "PUB " + opts_.subject + " " + std::to_string(framed) + "\r\n";
    if (!check_control_line(prefix, error) ||
        !check_pending_limit(framed, prefix.size(), error)) {
      set_terminal(error);
      return -1;
    }
    struct iovec vectors[3];
    vectors[0].iov_base = const_cast<char *>(prefix.data());
    vectors[0].iov_len = prefix.size();
    vectors[1].iov_base = frame_.data();
    vectors[1].iov_len = static_cast<std::size_t>(framed);
    vectors[2].iov_base = const_cast<char *>("\r\n");
    vectors[2].iov_len = 2;
    if (!writev_all(data_.get(), vectors, 3, deadline_ns, error)) {
      set_terminal("NATS PUB write failed");
      return -1;
    }
    if (!service_pending(data_, data_reader_, deadline_ns, error)) {
      set_terminal(error);
      return -1;
    }
    return 1;
  }

  int receive(chunk_view &view, std::uint64_t deadline_ns,
              std::string &error) override {
    if (!check_terminal(error)) {
      return -1;
    }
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
          set_terminal(error);
          return -1;
        }
        continue;
      }
      if (line.rfind("+OK", 0) == 0 || line == "PONG") {
        continue;
      }
      if (line.rfind("INFO ", 0) == 0) {
        if (!apply_info(line, error) || !check_open_limits(error)) {
          set_terminal(error);
          return -1;
        }
        continue;
      }
      if (!line.empty() && line[0] == '-') {
        error = line;
        set_terminal(error);
        return -1;
      }
      if (line.rfind("MSG ", 0) != 0) {
        error = "unexpected NATS line: " + line;
        set_terminal(error);
        return -1;
      }
      std::uint64_t length = 0;
      if (!nats_detail::parse_msg_line(line, opts_.subject, "1", length,
                                       error)) {
        set_terminal(error);
        return -1;
      }
      if (length < kHeaderBytes || length > frame_.size()) {
        error = "NATS message has an invalid length";
        set_terminal(error);
        return -1;
      }
      const int body = data_reader_.read_exact(
          frame_.data(), static_cast<std::size_t>(length), deadline_ns, error);
      if (body == 0) {
        error = "NATS message body timed out";
        set_terminal(error);
        return -1;
      }
      if (body < 0) {
        set_terminal(error);
        return -1;
      }
      if (!consume_crlf(data_reader_, deadline_ns, error)) {
        set_terminal(error);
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

  // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): benchmark helper parameters are role-specific; call sites pass named values
  int send_ack(std::uint64_t bytes, std::uint64_t deadline_ns,
               std::string &error) override {
    if (!check_terminal(error)) {
      return -1;
    }
    if (!ack_.valid()) {
      error = "NATS ack connection is not open";
      return -1;
    }
    std::uint8_t count[8];
    put_u64(count, bytes);
    const std::string prefix = "PUB " + opts_.ack_subject + " 8\r\n";
    if (!check_control_line(prefix, error) ||
        !check_pending_limit(8, prefix.size(), error)) {
      set_terminal(error);
      return -1;
    }
    struct iovec vectors[3];
    vectors[0].iov_base = const_cast<char *>(prefix.data());
    vectors[0].iov_len = prefix.size();
    vectors[1].iov_base = count;
    vectors[1].iov_len = sizeof(count);
    vectors[2].iov_base = const_cast<char *>("\r\n");
    vectors[2].iov_len = 2;
    if (!writev_all(ack_.get(), vectors, 3, deadline_ns, error)) {
      set_terminal("NATS ack PUB write failed");
      return -1;
    }
    if (!service_pending(ack_, ack_reader_, deadline_ns, error)) {
      set_terminal(error);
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
      error = "NATS ack connection is not open";
      return -1;
    }
    const int result =
        nats_detail::poll_ack(ack_, ack_reader_, opts_.ack_subject, "1",
                              ack_state_, bytes, deadline_ns, error);
    if (result < 0) {
      set_terminal(error);
    }
    return result;
  }

  void close() override {
    data_.reset();
    ack_.reset();
    ack_state_ = nats_detail::ack_state{};
  }

  std::string config_json() const override {
    return "{\"host\":\"" + json_escape(opts_.host) +
           "\",\"port\":" + std::to_string(opts_.port) + ",\"subject\":\"" +
           json_escape(opts_.subject) + "\",\"ack_subject\":\"" +
           json_escape(opts_.ack_subject) +
           "\",\"max_payload\":" + std::to_string(limits_.max_payload) +
           ",\"max_pending\":" + std::to_string(limits_.max_pending) +
           ",\"max_pending_advertised\":" +
           (limits_.has_max_pending ? "true" : "false") +
           ",\"max_control_line\":" + std::to_string(max_control_line()) +
           ",\"max_control_line_advertised\":" +
           (limits_.has_max_control_line ? "true" : "false") +
           ",\"server_version\":\"" + json_escape(limits_.version) +
           "\",\"server_id\":\"" + json_escape(limits_.server_id) +
           "\",\"auth_required\":" +
           (limits_.auth_required ? "true" : "false") +
           ",\"tls_required\":" + (limits_.tls_required ? "true" : "false") +
           ",\"tcp_nodelay\":" +
           (data_tuning_.tcp_nodelay && ack_tuning_.tcp_nodelay ? "true"
                                                                : "false") +
           ",\"data_sndbuf\":" + std::to_string(data_tuning_.sndbuf) +
           ",\"data_rcvbuf\":" + std::to_string(data_tuning_.rcvbuf) +
           ",\"ack_sndbuf\":" + std::to_string(ack_tuning_.sndbuf) +
           ",\"ack_rcvbuf\":" + std::to_string(ack_tuning_.rcvbuf) +
           ",\"ack_mode\":\"nonblocking-line\",\"buffer_error\":\"" +
           json_escape(buffer_error_) + "\"}";
  }

  std::uint64_t max_framed_chunk() const override {
    return limits_.max_payload > kHeaderBytes
               ? limits_.max_payload - kHeaderBytes
               : 0;
  }

private:
  struct limits {
    std::uint64_t max_payload = 0;
    std::uint64_t max_pending = 0;
    bool has_max_pending = false;
    std::uint64_t max_control_line = 0;
    bool has_max_control_line = false;
    std::string version;
    std::string server_id;
    std::string server_name;
    bool auth_required = false;
    bool tls_required = false;
  };

  std::uint64_t deadline_ns() const { return 120000 * UINT64_C(1000000); }

  std::uint64_t max_control_line() const {
    /* 4096 is the long-standing Core NATS default when INFO omits it. */
    return limits_.has_max_control_line ? limits_.max_control_line : 4096;
  }

  bool check_terminal(std::string &error) const {
    if (!terminal_) {
      return true;
    }
    error = terminal_error_.empty() ? "NATS connection is terminal"
                                    : terminal_error_;
    return false;
  }

  void set_terminal(const std::string &error) {
    terminal_ = true;
    if (terminal_error_.empty()) {
      terminal_error_ = error.empty() ? "NATS connection is terminal" : error;
    }
  }

  bool apply_info(const std::string &line, std::string &error) {
    nats_detail::info_fields fields;
    if (!nats_detail::parse_info_line(line, fields, error)) {
      return false;
    }
    if (fields.has_max_payload) {
      if (fields.max_payload == 0) {
        error = "invalid NATS max_payload";
        return false;
      }
      limits_.max_payload = fields.max_payload;
    }
    if (fields.has_max_pending) {
      limits_.max_pending = fields.max_pending;
      limits_.has_max_pending = true;
    }
    if (fields.has_max_control_line) {
      limits_.max_control_line = fields.max_control_line;
      limits_.has_max_control_line = true;
    }
    if (fields.has_version) {
      limits_.version = fields.version;
    }
    if (fields.has_server_id) {
      limits_.server_id = fields.server_id;
    }
    if (fields.has_server_name) {
      limits_.server_name = fields.server_name;
    }
    if (fields.has_auth_required) {
      limits_.auth_required = fields.auth_required;
    }
    if (fields.has_tls_required) {
      limits_.tls_required = fields.tls_required;
    }
    return true;
  }

  bool read_info(socket_reader &reader, std::uint64_t deadline,
                 bool require_payload, std::string &error) {
    std::string line;
    if (reader.read_line(line, 65536, deadline, error) != 1) {
      return false;
    }
    nats_detail::info_fields fields;
    if (!nats_detail::parse_info_line(line, fields, error)) {
      return false;
    }
    if (require_payload && !fields.has_max_payload) {
      error = "NATS INFO has no max_payload";
      return false;
    }
    if (fields.has_max_payload && fields.max_payload == 0) {
      error = "invalid NATS max_payload";
      return false;
    }
    if (!limits_set_) {
      if (!apply_info(line, error)) {
        return false;
      }
      limits_set_ = true;
      return true;
    }
    /* The two connections are independent sessions, but they must describe
     * the same broker. A changed limit is a failed configuration, not a
     * value to silently adopt mid-handshake. */
    const std::uint64_t previous_payload = limits_.max_payload;
    const bool previous_pending = limits_.has_max_pending;
    const std::uint64_t previous_pending_value = limits_.max_pending;
    const bool previous_control = limits_.has_max_control_line;
    const std::uint64_t previous_control_value = limits_.max_control_line;
    if (!apply_info(line, error)) {
      return false;
    }
    if ((fields.has_max_payload && fields.max_payload != previous_payload) ||
        (fields.has_max_pending &&
         (!previous_pending || fields.max_pending != previous_pending_value)) ||
        (fields.has_max_control_line &&
         (!previous_control ||
          fields.max_control_line != previous_control_value))) {
      error = "NATS advertised different limits on its two connections";
      return false;
    }
    return true;
  }

  bool check_control_line(const std::string &line, std::string &error) const {
    const std::uint64_t limit = max_control_line();
    if (static_cast<std::uint64_t>(line.size()) > limit) {
      error = "NATS control line exceeds max_control_line";
      return false;
    }
    return true;
  }

  bool check_pending_limit(std::uint64_t framed, std::size_t prefix,
                           std::string &error) const {
    if (!limits_.has_max_pending) {
      return true;
    }
    if (framed > limits_.max_pending ||
        static_cast<std::uint64_t>(prefix) + 2 > limits_.max_pending - framed) {
      error = "NATS message exceeds the advertised max_pending";
      return false;
    }
    return true;
  }

  bool check_open_limits(std::string &error) const {
    const std::uint64_t framed = opts_.chunk + kHeaderBytes;
    if (limits_.max_payload == 0 || framed > limits_.max_payload) {
      error = "chunk + 64 exceeds the NATS max_payload of " +
              std::to_string(limits_.max_payload);
      return false;
    }
    const std::string prefix =
        "PUB " + opts_.subject + " " + std::to_string(framed) + "\r\n";
    if (!check_control_line(prefix, error)) {
      return false;
    }
    if (!check_pending_limit(framed, prefix.size(), error)) {
      return false;
    }
    if (limits_.auth_required) {
      error = "NATS requires authentication; no credentials are configured";
      return false;
    }
    if (limits_.tls_required) {
      error = "NATS requires TLS; the comparison adapter does not use TLS";
      return false;
    }
    return true;
  }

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

    tune_socket_buffers(data_.get(), 4U << 20U, 4U << 20U, data_tuning_);
    tune_socket_buffers(ack_.get(), 1U << 20U, 1U << 20U, ack_tuning_);
    buffer_error_ = data_tuning_.error;
    if (!ack_tuning_.error.empty()) {
      if (!buffer_error_.empty()) {
        buffer_error_ += "; ";
      }
      buffer_error_ += "ack: " + ack_tuning_.error;
    }
    if (!enable_tcp_nodelay(data_.get(), data_tuning_, error) ||
        !enable_tcp_nodelay(ack_.get(), ack_tuning_, error)) {
      return false;
    }
    data_reader_.set_fd(data_.get());
    ack_reader_.set_fd(ack_.get());

    const std::uint64_t deadline = now_ns() + deadline_ns();
    if (!read_info(data_reader_, deadline, true, error) ||
        !read_info(ack_reader_, deadline, false, error)) {
      return false;
    }
    if (!check_open_limits(error)) {
      return false;
    }
    const std::string connect =
        "CONNECT {\"verbose\":false,\"pedantic\":false,\"name\":"
        "\"large_compare\",\"lang\":\"c\",\"version\":\"1\"}\r\n";
    return check_control_line(connect, error) &&
           write_all(data_.get(), connect.data(), connect.size(), deadline,
                     error) &&
           write_all(ack_.get(), connect.data(), connect.size(), deadline,
                     error);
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
      if (line.rfind("+OK", 0) == 0) {
        continue;
      }
      if (line.rfind("INFO ", 0) == 0) {
        if (!apply_info(line, error)) {
          return false;
        }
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
    for (;;) {
      std::string line;
      const int result = reader.read_line_available(line, 65536, error);
      if (result == 0) {
        return true;
      }
      if (result < 0) {
        return false;
      }
      if (line == "PING") {
        if (!write_all(fd.get(), "PONG\r\n", 6, deadline, error)) {
          return false;
        }
        continue;
      }
      if (line.rfind("+OK", 0) == 0 || line == "PONG") {
        continue;
      }
      if (line.rfind("INFO ", 0) == 0) {
        if (!apply_info(line, error)) {
          return false;
        }
        continue;
      }
      if (!line.empty() && line[0] == '-') {
        error = line;
        return false;
      }
      error = "unexpected NATS line on a publish connection: " + line;
      return false;
    }
  }

  static bool consume_crlf(socket_reader &reader, std::uint64_t deadline_ns,
                           std::string &error) {
    std::uint8_t crlf[2];
    const int result =
        reader.read_exact(crlf, sizeof(crlf), deadline_ns, error);
    if (result != 1) {
      return false;
    }
    if (crlf[0] != '\r' || crlf[1] != '\n') {
      error = "NATS protocol: expected CRLF";
      return false;
    }
    return true;
  }

  options opts_;
  fd_guard data_;
  fd_guard ack_;
  socket_reader data_reader_;
  socket_reader ack_reader_;
  std::vector<std::uint8_t> frame_;
  limits limits_;
  nats_detail::ack_state ack_state_;
  socket_tuning data_tuning_;
  socket_tuning ack_tuning_;
  std::string buffer_error_;
  bool limits_set_ = false;
  bool terminal_ = false;
  std::string terminal_error_;
};

} // namespace large_compare

#endif /* LARGE_COMPARE_ADAPTERS_NATS_H */
