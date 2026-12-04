// Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
// SPDX-License-Identifier: CPAL-1.0
//
// Scenario: stream a 4 GiB or 8 GiB logical object through a dedicated
// shared-memory channel without materializing the object.
//
/*
 * Usage:
 *   bazel run -c opt //examples/cpp:06_large_object -- \
 *     --bytes 64M --chunk 4M --slots 8 --kind document
 */
//
// The default is small for CI; pass 4G or 8G for a production-sized run.
// The wire format is documented in examples/large_object/README.md.

#include "mpmc/shm.hpp"

#include <algorithm>
#include <atomic>
#include <array>
#include <chrono>
#include <cerrno>
#include <cinttypes>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <unistd.h>
#include <utility>

namespace {

constexpr std::uint64_t kHeaderBytes = 64;
// NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <stdint.h> to UINT64_C
constexpr std::uint64_t kMagic = UINT64_C(0x4d504d434c415247);
constexpr std::uint32_t kVersion = 1;
constexpr std::uint16_t kKindArray = 1;
constexpr std::uint16_t kKindRecords = 2;
constexpr std::uint16_t kKindDocument = 3;

auto kind_name(std::uint16_t kind) -> const char * {
  if (kind == kKindArray) {
    return "array";
  }
  if (kind == kKindRecords) {
    return "records";
  }
  return "document";
}

constexpr std::uint16_t kFlagLast = 1;
constexpr std::uint64_t kHashOffset = UINT64_C(0xcbf29ce484222325);
constexpr std::uint64_t kHashPrime = UINT64_C(0x100000001b3);
constexpr std::uint64_t kValuePrime = UINT64_C(0x9e3779b97f4a7c15);
constexpr std::uint64_t kWaitMs = 120000;
constexpr std::uint64_t kDocumentBytes = 4096;
constexpr std::uint64_t kDocumentMagic = UINT64_C(0x31434f44434d504d);
constexpr std::uint64_t kByteHashOffset = UINT64_C(0x84222325cbf29ce4);

struct run {
  mpmc::shm::channel *channel = nullptr;
  std::uint64_t total = 0;
  std::uint64_t chunk = 0;
  std::uint64_t chunk_count = 0;
  std::uint64_t stream_id = 0;
  std::uint16_t kind = kKindRecords;
  std::atomic<bool> failed{false};
  std::mutex error_mutex;
  std::string error;
};

struct document_range {
  std::uint64_t stream_id;
  std::uint64_t offset;
  std::size_t length;
};

struct header_fields {
  std::uint64_t offset;
  std::uint64_t payload;
  std::uint32_t index;
  bool last;
  std::uint64_t checksum;
};

void fail(run &state, std::string message) {
  const std::lock_guard<std::mutex> lock(state.error_mutex);
  if (!state.failed.exchange(true)) {
    state.error = std::move(message);
  }
}

auto monotonic_ms() -> std::uint64_t {
  return static_cast<std::uint64_t>(
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::steady_clock::now().time_since_epoch())
          .count());
}

void put_u32(std::uint8_t *buffer, std::uint32_t value) {
  buffer[0] = static_cast<std::uint8_t>(value);
  buffer[1] = static_cast<std::uint8_t>(value >> 8U);
  buffer[2] = static_cast<std::uint8_t>(value >> 16U);
  buffer[3] = static_cast<std::uint8_t>(value >> 24U);
}

void put_u64(std::uint8_t *buffer, std::uint64_t value) {
  put_u32(buffer, static_cast<std::uint32_t>(value));
  put_u32(buffer + 4, static_cast<std::uint32_t>(value >> 32U));
}

auto get_u32(const std::uint8_t *buffer) -> std::uint32_t {
  return static_cast<std::uint32_t>(buffer[0]) |
         (static_cast<std::uint32_t>(buffer[1]) << 8U) |
         (static_cast<std::uint32_t>(buffer[2]) << 16U) |
         (static_cast<std::uint32_t>(buffer[3]) << 24U);
}

auto get_u64(const std::uint8_t *buffer) -> std::uint64_t {
  return static_cast<std::uint64_t>(get_u32(buffer)) |
         (static_cast<std::uint64_t>(get_u32(buffer + 4)) << 32U);
}

auto hash_update(std::uint64_t hash, const std::uint8_t *data,
                 std::size_t len) -> std::uint64_t {
  std::size_t index = 0;
  for (; index + 8 <= len; index += 8) {
    hash = (hash ^ get_u64(data + index)) * kHashPrime;
  }
  for (; index < len; ++index) {
    hash = (hash ^ data[index]) * kHashPrime;
  }
  return hash;
}

auto hash_byte(std::uint64_t hash, const std::uint8_t *data,
               std::size_t len) -> std::uint64_t {
  for (std::size_t i = 0; i < len; ++i) {
    hash = (hash ^ data[i]) * kHashPrime;
  }
  return hash;
}

void document_fill(std::uint64_t stream_id, std::uint64_t record,
                   std::uint8_t *out) {
  std::memset(out, 0, kDocumentBytes);
  const std::uint64_t string_len = 32 + record % 193;
  const std::uint64_t map_count = 8 + record % 25;
  const std::uint64_t tree_nodes = UINT64_C(8) << (record % 3);
  const std::uint64_t graph_edges = 16 + record % 49;
  put_u64(out + 0, kDocumentMagic);
  put_u64(out + 8, record);
  put_u64(out + 16, stream_id);
  put_u32(out + 24, static_cast<std::uint32_t>(kDocumentBytes));
  put_u32(out + 28, 0x1f);
  put_u32(out + 32, static_cast<std::uint32_t>(string_len));
  put_u32(out + 36, static_cast<std::uint32_t>(map_count));
  put_u32(out + 40, static_cast<std::uint32_t>(tree_nodes));
  put_u32(out + 44, static_cast<std::uint32_t>(graph_edges));
  put_u32(out + 48, 1);
  put_u32(out + 52, 0);
  put_u64(out + 56, 0);
  for (std::uint64_t j = 0; j < string_len; ++j) {
    const std::uint64_t byte = (stream_id >> ((j % 8) * 8)) & 0xffU;
    out[64 + j] =
        static_cast<std::uint8_t>(0x20 + (record * 37 + j * 11 + byte) % 95);
  }
  for (std::uint64_t k = 0; k < map_count; ++k) {
    const std::uint64_t key = (record * kValuePrime) ^ (k * kHashPrime);
    put_u64(out + 320 + k * 16, key);
    put_u64(out + 320 + k * 16 + 8, key ^ (stream_id + k));
  }
  for (std::uint64_t node_index = 0; node_index < tree_nodes; ++node_index) {
    const std::uint64_t parent =
        node_index == 0 ? UINT64_MAX : (node_index - 1) / 2;
    const std::uint64_t value = record * kValuePrime + node_index;
    std::uint64_t child_mask = 0;
    if (2 * node_index + 1 < tree_nodes) {
      child_mask |= 1U;
    }
    if (2 * node_index + 2 < tree_nodes) {
      child_mask |= 2U;
    }
    put_u64(out + 832 + node_index * 24, parent);
    put_u64(out + 832 + node_index * 24 + 8, value);
    put_u64(out + 832 + node_index * 24 + 16, child_mask);
  }
  const std::uint64_t mask = tree_nodes - 1;
  for (std::uint64_t edge_index = 0; edge_index < graph_edges; ++edge_index) {
    put_u64(out + 1600 + edge_index * 24, (record + edge_index * 7) & mask);
    put_u64(out + 1600 + edge_index * 24 + 8,
            (record + edge_index * 13 + 1) & mask);
    put_u64(out + 1600 + edge_index * 24 + 16,
            stream_id ^ (record * kValuePrime) ^ edge_index);
  }
  for (std::uint64_t i = 0; i < 960; ++i) {
    out[3136 + i] = static_cast<std::uint8_t>(0x5a + record * 31 + i * 17);
  }
}

void document_fill_range(const document_range &range, std::uint8_t *out) {
  std::array<std::uint8_t, kDocumentBytes> scratch{};
  std::size_t done = 0;
  while (done < range.length) {
    const std::uint64_t global = range.offset + done;
    const std::uint64_t record = global / kDocumentBytes;
    const auto within = static_cast<std::size_t>(global % kDocumentBytes);
    const std::size_t take = std::min(
        range.length - done, static_cast<std::size_t>(kDocumentBytes - within));
    document_fill(range.stream_id, record, scratch.data());
    std::memcpy(out + done, scratch.data() + within, take);
    done += take;
  }
}

auto document_check_range(const document_range &range,
                          const std::uint8_t *data) -> bool {
  std::array<std::uint8_t, kDocumentBytes> scratch{};
  std::size_t done = 0;
  while (done < range.length) {
    const std::uint64_t global = range.offset + done;
    const std::uint64_t record = global / kDocumentBytes;
    const auto within = static_cast<std::size_t>(global % kDocumentBytes);
    const std::size_t take = std::min(
        range.length - done, static_cast<std::size_t>(kDocumentBytes - within));
    document_fill(range.stream_id, record, scratch.data());
    if (std::memcmp(scratch.data() + within, data + done, take) != 0) {
      return false;
    }
    done += take;
  }
  return true;
}

auto document_conformance() -> bool {
  struct test_case {
    std::uint64_t stream;
    std::uint64_t record;
    std::size_t begin;
    std::size_t len;
    std::uint64_t offset;
    bool global;
  };
  const std::array<test_case, 11> cases = {{
      {UINT64_C(0x0123456789abcdef), 0, 0, kDocumentBytes, 0, false},
      {UINT64_C(0x0123456789abcdef), 1, 0, kDocumentBytes, 0, false},
      {UINT64_C(0x0123456789abcdef), 2, 0, kDocumentBytes, 0, false},
      {UINT64_C(0x0123456789abcdef), (UINT64_C(1) << 32U) + 3, 0,
       kDocumentBytes, 0, false},
      {UINT64_C(0xfedcba9876543210), UINT64_MAX, 0, kDocumentBytes, 0, false},
      {UINT64_C(0x0123456789abcdef), 709274, 0, kDocumentBytes, 0, false},
      {UINT64_C(0xfffffffffffffffd), 0, 0, kDocumentBytes, 0, false},
      {UINT64_C(0x0123456789abcdef), 1, 1000, 1000, 0, false},
      {UINT64_C(0x0123456789abcdef), 2, 0, 32, 0, false},
      {UINT64_C(0xfedcba9876543210), 3, 0, 13, 0, false},
      {UINT64_C(0x0123456789abcdef), 0, 0, 5000, UINT64_C(4294996091), true},
  }};
  std::array<std::uint8_t, kDocumentBytes> record{};
  std::array<std::uint8_t, 5000> slice{};
  std::uint64_t wire = kHashOffset;
  std::uint64_t byte = kByteHashOffset;
  for (const test_case &test : cases) {
    const std::uint8_t *data = nullptr;
    if (test.global) {
      document_fill_range({test.stream, test.offset, test.len}, slice.data());
      data = slice.data();
    } else {
      document_fill(test.stream, test.record, record.data());
      data = record.data() + test.begin;
    }
    wire = hash_update(wire, data, test.len);
    byte = hash_byte(byte, data, test.len);
  }
  std::array<std::uint8_t, kDocumentBytes> first{};
  document_fill(UINT64_C(0x0123456789abcdef), 0, first.data());
  std::uint64_t chunked = hash_update(kHashOffset, first.data(), 13);
  chunked = hash_update(chunked, first.data() + 13, kDocumentBytes - 13);
  std::array<std::uint8_t, 1000> range{};
  document_fill_range(
      {UINT64_C(0x0123456789abcdef), 4096 + 1000, sizeof(range)}, range.data());
  if (chunked != UINT64_C(0x327cc9a6152af18d) ||
      !document_check_range(
          {UINT64_C(0x0123456789abcdef), 4096 + 1000, sizeof(range)},
          range.data())) {
    return false;
  }
  range[0] ^= 1U;
  if (document_check_range(
          {UINT64_C(0x0123456789abcdef), 4096 + 1000, sizeof(range)},
          range.data())) {
    return false;
  }
  return wire == UINT64_C(0x34f3b4e52e57f20b) &&
         byte == UINT64_C(0x238fb2d77ea8c547);
}

void write_header(std::uint8_t *buffer, const run &state,
                  const header_fields &fields) {
  std::memset(buffer, 0, kHeaderBytes);
  put_u64(buffer + 0, kMagic);
  put_u32(buffer + 8, kVersion);
  put_u32(buffer + 12, static_cast<std::uint32_t>(kHeaderBytes));
  put_u64(buffer + 16, state.stream_id);
  put_u64(buffer + 24, state.total);
  put_u64(buffer + 32, fields.offset);
  put_u32(buffer + 40, static_cast<std::uint32_t>(fields.payload));
  put_u32(buffer + 44, fields.index);
  put_u32(buffer + 48, static_cast<std::uint32_t>(state.chunk_count));
  buffer[52] = static_cast<std::uint8_t>(state.kind);
  buffer[54] = static_cast<std::uint8_t>(fields.last ? kFlagLast : 0);
  put_u64(buffer + 56, fields.checksum);
}

auto read_header(const std::uint8_t *buffer, const run &state,
                 std::uint64_t &offset, std::uint64_t &payload,
                 std::uint32_t &index, bool &last,
                 std::uint64_t &checksum) -> bool {
  if (get_u64(buffer + 0) != kMagic || get_u32(buffer + 8) != kVersion ||
      get_u32(buffer + 12) != kHeaderBytes ||
      get_u64(buffer + 16) != state.stream_id ||
      get_u64(buffer + 24) != state.total ||
      get_u32(buffer + 48) != state.chunk_count || buffer[52] != state.kind ||
      buffer[53] != 0 || buffer[55] != 0 ||
      (static_cast<unsigned>(buffer[54]) & ~static_cast<unsigned>(kFlagLast)) !=
          0) {
    return false;
  }
  offset = get_u64(buffer + 32);
  payload = get_u32(buffer + 40);
  index = get_u32(buffer + 44);
  last = (buffer[54] & kFlagLast) != 0;
  checksum = get_u64(buffer + 56);
  const std::uint64_t expected =
      state.total - offset < state.chunk ? state.total - offset : state.chunk;
  return index < state.chunk_count &&
         offset == static_cast<std::uint64_t>(index) * state.chunk &&
         offset < state.total && payload == expected &&
         last == (index + 1 == state.chunk_count);
}

auto array_value(std::uint64_t stream_id,
                 std::uint64_t index) -> std::uint64_t {
  return stream_id ^ (index * kValuePrime);
}

void fill_payload(const run &state, std::uint8_t *data, std::uint64_t offset,
                  std::size_t len) {
  if (state.kind == kKindDocument) {
    document_fill_range({state.stream_id, offset, len}, data);
    return;
  }
  if (state.kind == kKindArray) {
    for (std::size_t i = 0; i + 8 <= len; i += 8) {
      put_u64(data + i, array_value(state.stream_id, (offset + i) / 8));
    }
  } else {
    for (std::size_t i = 0; i + 32 <= len; i += 32) {
      const std::uint64_t index = (offset + i) / 32;
      const std::uint64_t value = index * kValuePrime;
      put_u64(data + i + 0, index);
      put_u64(data + i + 8, value);
      put_u64(data + i + 16, state.stream_id);
      put_u64(data + i + 24, index ^ value);
    }
  }
}

auto check_payload(const run &state, const std::uint8_t *data,
                   std::uint64_t offset, std::size_t len) -> bool {
  if (state.kind == kKindDocument) {
    return document_check_range({state.stream_id, offset, len}, data);
  }
  if (state.kind == kKindArray) {
    for (std::size_t i = 0; i + 8 <= len; i += 8) {
      if (get_u64(data + i) != array_value(state.stream_id, (offset + i) / 8)) {
        return false;
      }
    }
  } else {
    for (std::size_t i = 0; i + 32 <= len; i += 32) {
      const std::uint64_t index = (offset + i) / 32;
      const std::uint64_t value = index * kValuePrime;
      if (get_u64(data + i + 0) != index || get_u64(data + i + 8) != value ||
          get_u64(data + i + 16) != state.stream_id ||
          get_u64(data + i + 24) != (index ^ value)) {
        return false;
      }
    }
  }
  return true;
}

void consume(run &state) {
  try {
    std::uint64_t received = 0;
    std::uint64_t hash = kHashOffset;
    std::uint64_t deadline = monotonic_ms() + kWaitMs;
    while (received < state.chunk_count) {
      if (state.failed.load()) {
        return;
      }
      mpmc::shm::message message;
      const mpmc::shm::status status = state.channel->try_recv(message);
      if (status == mpmc::shm::status::empty) {
        if (monotonic_ms() > deadline) {
          fail(state, "consumer timed out");
          return;
        }
        std::this_thread::yield();
        continue;
      }
      if (status != mpmc::shm::status::ok) {
        fail(state, "receive failed");
        return;
      }
      bool valid = false;
      if (message.size() >= kHeaderBytes) {
        std::uint64_t offset = 0;
        std::uint64_t payload = 0;
        std::uint32_t index = 0;
        bool last = false;
        std::uint64_t checksum = 0;
        if (read_header(message.data(), state, offset, payload, index, last,
                        checksum) &&
            message.size() == kHeaderBytes + payload && index == received) {
          hash = hash_update(hash, message.data() + kHeaderBytes, payload);
          valid = hash == checksum &&
                  check_payload(state, message.data() + kHeaderBytes, offset,
                                payload) &&
                  last == (index + 1 == state.chunk_count);
        }
      }
      if (!valid) {
        fail(state, "invalid chunk " + std::to_string(received));
        return;
      }
      const mpmc::shm::status released = message.release();
      if (released != mpmc::shm::status::ok) {
        fail(state, "release failed");
        return;
      }
      ++received;
      deadline = monotonic_ms() + kWaitMs;
    }
  } catch (const std::exception &error) {
    fail(state, error.what());
  }
}

void produce(run &state) {
  std::uint64_t hash = kHashOffset;
  std::uint64_t deadline = monotonic_ms() + kWaitMs;
  for (std::uint64_t index = 0; index < state.chunk_count; ++index) {
    if (state.failed.load()) {
      throw std::runtime_error("consumer failed");
    }
    const std::uint64_t offset = index * state.chunk;
    const std::uint64_t payload =
        state.total - offset < state.chunk ? state.total - offset : state.chunk;
    for (;;) {
      if (state.failed.load()) {
        throw std::runtime_error("consumer failed");
      }
      std::uint64_t checksum = 0;
      const mpmc::shm::status status = state.channel->send_with(
          [&](std::uint8_t *buffer, std::uint64_t capacity) {
            if (capacity < kHeaderBytes + payload) {
              throw std::runtime_error("reserved slot is too small");
            }
            fill_payload(state, buffer + kHeaderBytes, offset, payload);
            checksum = hash_update(hash, buffer + kHeaderBytes, payload);
            write_header(buffer, state,
                         {offset, payload, static_cast<std::uint32_t>(index),
                          index + 1 == state.chunk_count, checksum});
            return kHeaderBytes + payload;
          });
      if (status == mpmc::shm::status::no_buffer) {
        if (monotonic_ms() > deadline) {
          throw std::runtime_error("producer timed out");
        }
        std::this_thread::yield();
        continue;
      }
      if (status != mpmc::shm::status::ok) {
        throw std::runtime_error("send failed");
      }
      hash = checksum;
      deadline = monotonic_ms() + kWaitMs;
      break;
    }
  }
}

auto parse_size(const char *text) -> std::uint64_t {
  if (text == nullptr || text[0] < '0' || text[0] > '9') {
    throw std::runtime_error("invalid size");
  }
  char *end = nullptr;
  errno = 0;
  const std::uint64_t value = std::strtoull(text, &end, 10);
  if (errno != 0 || end == text || value == 0) {
    throw std::runtime_error("invalid size");
  }
  std::uint64_t multiplier = 1;
  if (*end == 'k' || *end == 'K' || *end == 'm' || *end == 'M' || *end == 'g' ||
      *end == 'G') {
    if (*end == 'g' || *end == 'G') {
      multiplier = UINT64_C(1) << 30U;
    } else if (*end == 'm' || *end == 'M') {
      multiplier = UINT64_C(1) << 20U;
    } else {
      multiplier = UINT64_C(1) << 10U;
    }
    ++end;
  }
  if (*end == 'i' || *end == 'I') {
    ++end;
  }
  if (*end == 'b' || *end == 'B') {
    ++end;
  }
  if (*end != '\0' || value > UINT64_MAX / multiplier) {
    throw std::runtime_error("invalid size");
  }
  return value * multiplier;
}

void usage(std::FILE *out) {
  (void)std::fprintf(
      out, "usage: 06_large_object [--bytes N] [--chunk N] [--slots N] "
           "[--kind array|records|document]\n"
           "  defaults: --bytes 64M --chunk 4M --slots 2 --kind document\n"
           "  suffixes: K, M, G (powers of 1024)\n");
}

struct option_token {
  const char *name;
  const char *value;
};

/* Returns -2 for an unknown or incomplete option, 0 for a flag, and 1 when
 * the option consumed the next argument.  Invalid values throw. */
auto apply_option(run &state, std::uint64_t &slots, option_token token) -> int {
  const char *const name = token.name;
  const char *const value = token.value;
  if (std::strcmp(name, "--bytes") == 0) {
    if (value == nullptr) {
      return -2;
    }
    state.total = parse_size(value);
    return 1;
  }
  if (std::strcmp(name, "--chunk") == 0) {
    if (value == nullptr) {
      return -2;
    }
    state.chunk = parse_size(value);
    return 1;
  }
  if (std::strcmp(name, "--slots") == 0) {
    if (value == nullptr) {
      return -2;
    }
    char *end = nullptr;
    if (value[0] < '0' || value[0] > '9') {
      throw std::runtime_error("invalid --slots");
    }
    slots = std::strtoull(value, &end, 10);
    if (end == value || *end != '\0') {
      throw std::runtime_error("invalid --slots");
    }
    return 1;
  }
  if (std::strcmp(name, "--kind") == 0) {
    if (value == nullptr) {
      return -2;
    }
    const std::string kind = value;
    if (kind == "array") {
      state.kind = kKindArray;
    } else if (kind == "records") {
      state.kind = kKindRecords;
    } else if (kind == "document") {
      state.kind = kKindDocument;
    } else {
      throw std::runtime_error("invalid --kind");
    }
    return 1;
  }
  return -2;
}

/* Returns 0 for success, 1 after printing help, and 2 for an unknown option. */
auto parse_arguments(int argc, char **argv, run &state,
                     std::uint64_t &slots) -> int {
  for (int i = 1; i < argc; ++i) {
    if (std::strcmp(argv[i], "--help") == 0) {
      usage(stdout);
      return 1;
    }
    const option_token token{argv[i], i + 1 < argc ? argv[i + 1] : nullptr};
    const int effect = apply_option(state, slots, token);
    if (effect == -2) {
      usage(stderr);
      return 2;
    }
    i += effect;
  }
  return 0;
}

void validate_geometry(run &state, std::uint64_t slots) {
  std::uint64_t width = 1;
  if (state.kind == kKindArray) {
    width = 8;
  } else if (state.kind == kKindRecords) {
    width = 32;
  }
  if ((width > 1 && (state.total % width != 0 || state.chunk % width != 0)) ||
      state.chunk == 0 || state.chunk > (UINT64_C(1) << 30U) - kHeaderBytes ||
      slots < 2 || slots > (UINT64_C(1) << 24U) || (slots & (slots - 1)) != 0) {
    throw std::runtime_error("invalid geometry or object width");
  }
  state.chunk_count =
      state.total / state.chunk + (state.total % state.chunk != 0 ? 1U : 0U);
  if (state.chunk_count == 0 || state.chunk_count > UINT32_MAX) {
    throw std::runtime_error("object needs too many chunks");
  }
  const std::uint64_t slot_size = state.chunk + kHeaderBytes;
  if (slot_size > (UINT64_C(1) << 30U) ||
      slots > (UINT64_C(64) << 30U) / slot_size) {
    throw std::runtime_error("channel geometry exceeds the mapping limit");
  }
}

void make_channel_name(run &state,
                       std::array<char, MPMC_SHM_NAME_MAX + 1> &name) {
  const auto now = std::chrono::system_clock::now().time_since_epoch();
  state.stream_id =
      (static_cast<std::uint64_t>(static_cast<std::uint32_t>(::getpid()))
       << 32U) ^
      static_cast<std::uint64_t>(
          std::chrono::duration_cast<std::chrono::nanoseconds>(now).count());
  (void)std::snprintf(name.data(), name.size(), "mpmc-large-%ld-%" PRIx64,
                      static_cast<long>(::getpid()), state.stream_id);
}

void run_channel(run &state,
                 const std::array<char, MPMC_SHM_NAME_MAX + 1> &name,
                 std::uint64_t slots) {
  (void)std::fprintf(stderr, "06_large_object: channel=%s\n", name.data());
  mpmc::shm::channel channel = mpmc::shm::channel::connect(
      name.data(),
      {slots, state.chunk + kHeaderBytes, mpmc::shm::peers::same_uid});
  state.channel = &channel;
  try {
    std::thread consumer([&] { consume(state); });
    try {
      produce(state);
    } catch (const std::exception &error) {
      fail(state, error.what());
      state.failed.store(true);
      consumer.join();
      std::string message;
      {
        const std::lock_guard<std::mutex> lock(state.error_mutex);
        message = state.error.empty() ? error.what() : state.error;
      }
      throw std::runtime_error(message);
    }
    consumer.join();
    if (state.failed.load()) {
      const std::lock_guard<std::mutex> lock(state.error_mutex);
      throw std::runtime_error(state.error.empty() ? "consumer failed"
                                                   : state.error);
    }

    std::printf("06_large_object: kind=%s bytes=%" PRIu64 " chunks=%" PRIu64
                " chunk=%" PRIu64 " slots=%" PRIu64 " stream=%" PRIx64 "\n",
                kind_name(state.kind), state.total, state.chunk_count,
                state.chunk, slots, state.stream_id);
    const mpmc::shm::status removed = mpmc::shm::channel::remove(name.data());
    if (removed != mpmc::shm::status::ok &&
        removed != mpmc::shm::status::not_found) {
      (void)std::fprintf(stderr, "warning: remove %s failed\n", name.data());
    }
  } catch (...) {
    (void)mpmc::shm::channel::remove(name.data());
    throw;
  }
}

} // namespace

auto main(int argc, char **argv) -> int {
  if (!document_conformance()) {
    (void)std::fprintf(stderr,
                       "06_large_object: document conformance failed\n");
    return 1;
  }
  run state;
  state.total = UINT64_C(64) << 20U;
  state.chunk = UINT64_C(4) << 20U;
  std::uint64_t slots = 2;
  state.kind = kKindDocument;

  try {
    const int parsed = parse_arguments(argc, argv, state, slots);
    if (parsed == 1) {
      return 0;
    }
    if (parsed == 2) {
      return 2;
    }
    validate_geometry(state, slots);
    std::array<char, MPMC_SHM_NAME_MAX + 1> name{};
    make_channel_name(state, name);
    run_channel(state, name, slots);
    return 0;
  } catch (const std::exception &error) {
    (void)std::fprintf(stderr, "06_large_object failed: %s\n", error.what());
    return 1;
  }
}
