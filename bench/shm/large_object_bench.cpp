/*
 * Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
 * SPDX-License-Identifier: CPAL-1.0
 *
 * Large-object streaming benchmark for the shared-memory channel.
 *
 * A logical object is split into a fixed-size chunk stream. One producer
 * fills each chunk in place (zero-copy) or copies it into a slot, and one
 * consumer verifies the stream. The channel holds only the configured ring;
 * the object is never materialized. This is the transport layer, not an
 * application serializer.
 *
 * The wire format is examples/large_object/README.md.
 */

#include "bench_common.h"
#include <exception>
#include "mpmc/shm.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <cinttypes>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <sys/resource.h>
#include <unistd.h>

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
constexpr std::size_t kTimestampRing = 4096;
constexpr std::size_t kLatencySampleLimit = 100000;
constexpr std::uint64_t kDocumentBytes = 4096;
constexpr std::uint64_t kDocumentMagic = UINT64_C(0x31434f44434d504d);
constexpr std::uint64_t kByteHashOffset = UINT64_C(0x84222325cbf29ce4);

struct options {
  std::uint64_t bytes = UINT64_C(256) << 20U;
  std::uint64_t chunk = UINT64_C(4) << 20U;
  std::uint64_t slots = 2;
  std::uint32_t reps = 3;
  std::uint32_t warmup = 1;
  std::uint16_t kind = kKindRecords;
  std::string api = "zero";
  std::string verify = "checksum";
  std::string json;
};

struct run {
  mpmc::shm::channel *channel = nullptr;
  std::uint64_t total = 0;
  std::uint64_t chunk = 0;
  std::uint64_t chunk_count = 0;
  std::uint64_t stream_id = 0;
  std::uint16_t kind = kKindRecords;
  bool zero_copy = true;
  bool verify_checksum = true;
  bool verify_payload = true;
  std::atomic<bool> start{false};
  std::atomic<bool> ready{false};
  std::atomic<bool> failed{false};
  std::mutex error_mutex;
  std::string error;
  // NOLINTNEXTLINE(modernize-avoid-c-arrays): unique_ptr<T[]> is the array-ownership specialization, not a C array
  std::unique_ptr<std::atomic<std::uint64_t>[]> published;
  std::uint64_t ring_size = 0;
  bool latency_enabled = false;
  std::vector<std::uint8_t> copy_buffer;
  std::vector<std::uint64_t> latency_ns;
};

struct document_range {
  std::uint64_t stream_id;
  std::uint64_t offset;
  std::uint64_t length;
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

auto now_ns() -> std::uint64_t { return mpmc_bench::now_nanos(); }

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
  std::uint64_t done = 0;
  while (done < range.length) {
    const std::uint64_t global = range.offset + done;
    const std::uint64_t record = global / kDocumentBytes;
    const std::uint64_t within = global % kDocumentBytes;
    const std::uint64_t take =
        std::min(range.length - done, kDocumentBytes - within);
    document_fill(range.stream_id, record, scratch.data());
    std::memcpy(out + done, scratch.data() + within,
                static_cast<std::size_t>(take));
    done += take;
  }
}

auto document_check_range(const document_range &range,
                          const std::uint8_t *data) -> bool {
  std::array<std::uint8_t, kDocumentBytes> scratch{};
  std::uint64_t done = 0;
  while (done < range.length) {
    const std::uint64_t global = range.offset + done;
    const std::uint64_t record = global / kDocumentBytes;
    const std::uint64_t within = global % kDocumentBytes;
    const std::uint64_t take =
        std::min(range.length - done, kDocumentBytes - within);
    document_fill(range.stream_id, record, scratch.data());
    if (std::memcmp(scratch.data() + within, data + done,
                    static_cast<std::size_t>(take)) != 0) {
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
  if (chunked != UINT64_C(0x327cc9a6152af18d)) {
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
  if (get_u64(buffer) != kMagic || get_u32(buffer + 8) != kVersion ||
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
  state.ready.store(true, std::memory_order_release);
  try {
    while (!state.start.load(std::memory_order_acquire)) {
      mpmc_bench::spin_pause();
    }
    std::uint64_t received = 0;
    std::uint64_t hash = kHashOffset;
    std::uint64_t deadline = now_ns() + kWaitMs * 1000000U;
    while (received < state.chunk_count) {
      if (state.failed.load()) {
        return;
      }
      mpmc::shm::message message;
      const mpmc::shm::status status = state.channel->try_recv(message);
      if (status == mpmc::shm::status::empty) {
        if (now_ns() > deadline) {
          fail(state, "consumer timed out");
          return;
        }
        mpmc_bench::spin_pause();
        continue;
      }
      if (status != mpmc::shm::status::ok) {
        fail(state, "receive failed");
        return;
      }
      if (message.size() < kHeaderBytes) {
        fail(state, "short message");
        return;
      }
      std::uint64_t offset = 0;
      std::uint64_t payload = 0;
      std::uint32_t index = 0;
      bool last = false;
      std::uint64_t checksum = 0;
      if (!read_header(message.data(), state, offset, payload, index, last,
                       checksum) ||
          message.size() != kHeaderBytes + payload || index != received) {
        fail(state, "bad header");
        return;
      }
      if (state.verify_checksum) {
        hash = hash_update(hash, message.data() + kHeaderBytes, payload);
        if (hash != checksum) {
          fail(state, "checksum mismatch");
          return;
        }
      }
      if (state.verify_payload &&
          !check_payload(state, message.data() + kHeaderBytes, offset,
                         payload)) {
        fail(state, "payload mismatch");
        return;
      }
      const std::uint64_t slot = index % state.ring_size;
      const std::uint64_t published =
          state.published[slot].load(std::memory_order_relaxed);
      if (state.latency_enabled && published != 0 && now_ns() >= published &&
          state.latency_ns.size() < kLatencySampleLimit) {
        state.latency_ns.push_back(now_ns() - published);
      }
      const mpmc::shm::status released = message.release();
      if (released != mpmc::shm::status::ok) {
        fail(state, "release failed");
        return;
      }
      ++received;
      deadline = now_ns() + kWaitMs * 1000000U;
    }
  } catch (const std::exception &error) {
    fail(state, error.what());
  }
}

void produce(run &state) {
  try {
    while (!state.start.load(std::memory_order_acquire)) {
      mpmc_bench::spin_pause();
    }
    std::uint64_t hash = kHashOffset;
    std::uint64_t deadline = now_ns() + kWaitMs * 1000000U;
    for (std::uint64_t index = 0; index < state.chunk_count; ++index) {
      if (state.failed.load()) {
        return;
      }
      const std::uint64_t offset = index * state.chunk;
      const std::uint64_t payload = state.total - offset < state.chunk
                                        ? state.total - offset
                                        : state.chunk;
      const std::uint64_t started = now_ns();
      state.published[index % state.ring_size].store(started,
                                                     std::memory_order_relaxed);
      std::uint64_t checksum = 0;
      if (!state.zero_copy) {
        fill_payload(state, state.copy_buffer.data() + kHeaderBytes, offset,
                     payload);
        if (state.verify_checksum) {
          checksum = hash_update(hash, state.copy_buffer.data() + kHeaderBytes,
                                 payload);
        }
        write_header(state.copy_buffer.data(), state,
                     {offset, payload, static_cast<std::uint32_t>(index),
                      index + 1 == state.chunk_count, checksum});
      }
      for (;;) {
        if (state.failed.load()) {
          return;
        }
        mpmc::shm::status status;
        if (state.zero_copy) {
          status = state.channel->send_with([&](std::uint8_t *buffer,
                                                std::uint64_t capacity) {
            if (capacity < kHeaderBytes + payload) {
              throw std::runtime_error("slot is too small");
            }
            fill_payload(state, buffer + kHeaderBytes, offset, payload);
            if (state.verify_checksum) {
              checksum = hash_update(hash, buffer + kHeaderBytes, payload);
            }
            write_header(buffer, state,
                         {offset, payload, static_cast<std::uint32_t>(index),
                          index + 1 == state.chunk_count, checksum});
            return kHeaderBytes + payload;
          });
        } else {
          status = state.channel->try_send(state.copy_buffer.data(),
                                           kHeaderBytes + payload);
        }
        if (status == mpmc::shm::status::no_buffer) {
          if (now_ns() > deadline) {
            fail(state, "producer timed out");
            return;
          }
          mpmc_bench::spin_pause();
          continue;
        }
        if (status != mpmc::shm::status::ok) {
          fail(state, "send failed");
          return;
        }
        if (state.verify_checksum) {
          hash = checksum;
        }
        deadline = now_ns() + kWaitMs * 1000000U;
        break;
      }
    }
  } catch (const std::exception &error) {
    fail(state, error.what());
  }
}

struct channel_guard {
  std::string name;
  bool armed = true;
  ~channel_guard() {
    if (armed) {
      const auto status = mpmc::shm::channel::remove(name);
      if (status != mpmc::shm::status::ok &&
          status != mpmc::shm::status::not_found) {
        (void)std::fprintf(stderr,
                           "large_object_bench: remove failed for channel %s\n",
                           name.c_str());
      }
    }
  }
};

struct result {
  double seconds = 0;
  std::vector<std::uint64_t> latency_ns;
};

auto run_once(const options &opts, std::uint64_t sequence) -> result {
  const std::uint64_t slot_size = opts.chunk + kHeaderBytes;
  const std::uint64_t quotient = opts.bytes / opts.chunk;
  if (quotient > UINT32_MAX) {
    throw std::runtime_error("object needs too many chunks");
  }
  const std::uint64_t chunk_count =
      quotient + (opts.bytes % opts.chunk != 0 ? 1U : 0U);
  if (chunk_count == 0 || chunk_count > UINT32_MAX) {
    throw std::runtime_error("object needs too many chunks");
  }
  const std::uint64_t stream_id =
      (static_cast<std::uint64_t>(static_cast<std::uint32_t>(::getpid()))
       << 32U) ^
      static_cast<std::uint64_t>(sequence + 1) * UINT64_C(0x9e3779b97f4a7c15);
  std::array<char, MPMC_SHM_NAME_MAX + 1> name{};
  (void)std::snprintf(name.data(), name.size(), "mpmc-large-bench-%ld-%" PRIx64,
                      static_cast<long>(::getpid()), stream_id);
  (void)std::fprintf(stderr, "large_object_bench: channel=%s\n", name.data());
  mpmc::shm::channel channel = mpmc::shm::channel::connect(
      name.data(), {opts.slots, slot_size, mpmc::shm::peers::same_uid});
  channel_guard guard{name.data()};
  run state;
  state.channel = &channel;
  state.total = opts.bytes;
  state.chunk = opts.chunk;
  state.chunk_count = chunk_count;
  state.stream_id = stream_id;
  state.kind = opts.kind;
  state.zero_copy = opts.api == "zero";
  state.verify_checksum = opts.verify != "none";
  state.verify_payload = opts.verify == "full";
  state.ring_size = std::min<std::uint64_t>(chunk_count, kTimestampRing);
  state.latency_enabled =
      chunk_count <= state.ring_size || opts.slots < state.ring_size;
  state.published =
      // NOLINTNEXTLINE(modernize-avoid-c-arrays): make_unique<T[]> is the array-ownership specialization, not a C array
      std::make_unique<std::atomic<std::uint64_t>[]>(state.ring_size);
  for (std::uint64_t i = 0; i < state.ring_size; ++i) {
    state.published[i].store(0);
  }
  state.latency_ns.reserve(static_cast<std::size_t>(
      std::min<std::uint64_t>(chunk_count, kLatencySampleLimit)));
  if (!state.zero_copy) {
    state.copy_buffer.resize(state.chunk + kHeaderBytes);
  }

  std::thread consumer;
  double started = 0;
  try {
    consumer = std::thread([&] { consume(state); });
    while (!state.ready.load(std::memory_order_acquire)) {
      mpmc_bench::spin_pause();
    }
    started = mpmc_bench::now_seconds();
    state.start.store(true, std::memory_order_release);
    produce(state);
  } catch (...) {
    state.failed.store(true);
    state.start.store(true);
    if (consumer.joinable()) {
      consumer.join();
    }
    (void)mpmc::shm::channel::remove(name.data());
    throw;
  }
  if (consumer.joinable()) {
    consumer.join();
  }
  const double elapsed = mpmc_bench::now_seconds() - started;

  if (state.failed.load()) {
    const std::lock_guard<std::mutex> lock(state.error_mutex);
    throw std::runtime_error(state.error.empty() ? "worker failed"
                                                 : state.error);
  }
  const mpmc::shm::status removed = mpmc::shm::channel::remove(name.data());
  if (removed != mpmc::shm::status::ok &&
      removed != mpmc::shm::status::not_found) {
    throw std::runtime_error("could not remove channel");
  }
  guard.armed = false;
  result out;
  out.seconds = elapsed;
  out.latency_ns = std::move(state.latency_ns);
  return out;
}

auto parse_count(const char *text) -> std::uint64_t {
  if (text == nullptr || text[0] < '0' || text[0] > '9') {
    throw std::runtime_error("invalid count");
  }
  char *end = nullptr;
  errno = 0;
  const std::uint64_t value = std::strtoull(text, &end, 10);
  if (errno != 0 || end == text || *end != '\0') {
    throw std::runtime_error("invalid count");
  }
  return value;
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

void usage() {
  (void)std::fprintf(
      stderr, "usage: large_object_bench [--bytes N] [--chunk N] [--slots N] "
              "[--reps N] [--warmup N]\n"
              "         [--api zero|copy] [--verify checksum|full|none] "
              "[--kind array|records|document] [--json FILE]\n"
              "  defaults: 256M 4M 2 3 1 zero checksum records\n");
}

auto peak_rss_bytes() -> std::uint64_t {
  struct rusage usage;
  if (getrusage(RUSAGE_SELF, &usage) != 0) {
    return 0;
  }
#if defined(__APPLE__)
  return static_cast<std::uint64_t>(usage.ru_maxrss);
#else
  return static_cast<std::uint64_t>(usage.ru_maxrss) * 1024u;
#endif
}

auto percentile(const std::vector<std::uint64_t> &values,
                double buffer) -> double {
  if (values.empty()) {
    return 0;
  }
  const auto index =
      static_cast<std::size_t>(buffer * static_cast<double>(values.size() - 1));
  return static_cast<double>(values[index]);
}

} // namespace

auto main(int argc, char **argv) -> int try {
  if (!document_conformance()) {
    (void)std::fprintf(stderr,
                       "large_object_bench: document conformance failed\n");
    return 1;
  }
  options opts;
  try {
    for (int i = 1; i < argc; ++i) {
      if (std::strcmp(argv[i], "--bytes") == 0 && i + 1 < argc) {
        opts.bytes = parse_size(argv[++i]);
      } else if (std::strcmp(argv[i], "--chunk") == 0 && i + 1 < argc) {
        opts.chunk = parse_size(argv[++i]);
      } else if (std::strcmp(argv[i], "--slots") == 0 && i + 1 < argc) {
        opts.slots = parse_count(argv[++i]);
      } else if (std::strcmp(argv[i], "--reps") == 0 && i + 1 < argc) {
        const std::uint64_t value = parse_count(argv[++i]);
        if (value > UINT32_MAX) {
          throw std::runtime_error("invalid --reps");
        }
        opts.reps = static_cast<std::uint32_t>(value);
      } else if (std::strcmp(argv[i], "--warmup") == 0 && i + 1 < argc) {
        const std::uint64_t value = parse_count(argv[++i]);
        if (value > UINT32_MAX) {
          throw std::runtime_error("invalid --warmup");
        }
        opts.warmup = static_cast<std::uint32_t>(value);
      } else if (std::strcmp(argv[i], "--api") == 0 && i + 1 < argc) {
        opts.api = argv[++i];
      } else if (std::strcmp(argv[i], "--verify") == 0 && i + 1 < argc) {
        opts.verify = argv[++i];
      } else if (std::strcmp(argv[i], "--kind") == 0 && i + 1 < argc) {
        const std::string kind = argv[++i];
        if (kind == "array") {
          opts.kind = kKindArray;
        } else if (kind == "records") {
          opts.kind = kKindRecords;
        } else if (kind == "document") {
          opts.kind = kKindDocument;
        } else {
          throw std::runtime_error("invalid --kind");
        }
      } else if (std::strcmp(argv[i], "--json") == 0 && i + 1 < argc) {
        opts.json = argv[++i];
      } else if (std::strcmp(argv[i], "--help") == 0) {
        usage();
        return 0;
      } else {
        usage();
        return 2;
      }
    }
    if (opts.api != "zero" && opts.api != "copy") {
      throw std::runtime_error("invalid --api");
    }
    if (opts.verify != "checksum" && opts.verify != "full" &&
        opts.verify != "none") {
      throw std::runtime_error("invalid --verify");
    }
    std::uint64_t width = 1;
    if (opts.kind == kKindArray) {
      width = 8;
    } else if (opts.kind == kKindRecords) {
      width = 32;
    }
    if ((width > 1 && (opts.bytes % width != 0 || opts.chunk % width != 0)) ||
        opts.chunk == 0 || opts.chunk > (UINT64_C(1) << 30U) - kHeaderBytes ||
        opts.slots < 2 || opts.slots > (UINT64_C(1) << 24U) ||
        (opts.slots & (opts.slots - 1)) != 0 || opts.reps == 0) {
      throw std::runtime_error("invalid geometry or repetition count");
    }
    if (opts.slots > (UINT64_C(64) << 30U) / (opts.chunk + kHeaderBytes)) {
      throw std::runtime_error("mapping exceeds the default cap");
    }
    const std::uint64_t quotient = opts.bytes / opts.chunk;
    if (quotient > UINT32_MAX) {
      throw std::runtime_error("object needs too many chunks");
    }
    const std::uint64_t chunk_count =
        quotient + (opts.bytes % opts.chunk != 0 ? 1U : 0U);
    if (chunk_count == 0 || chunk_count > UINT32_MAX) {
      throw std::runtime_error("object needs too many chunks");
    }

    for (std::uint32_t i = 0; i < opts.warmup; ++i) {
      (void)run_once(opts, i);
    }
    std::vector<result> results;
    results.reserve(opts.reps);
    for (std::uint32_t i = 0; i < opts.reps; ++i) {
      results.push_back(run_once(opts, opts.warmup + i));
    }

    std::vector<double> gib_per_s;
    std::vector<std::uint64_t> all_latency;
    for (const result &result_entry : results) {
      gib_per_s.push_back(
          static_cast<double>(opts.bytes) /
          (static_cast<double>(1ULL << 30U) * result_entry.seconds));
      all_latency.insert(all_latency.end(), result_entry.latency_ns.begin(),
                         result_entry.latency_ns.end());
    }
    std::vector<double> sorted = gib_per_s;
    std::sort(sorted.begin(), sorted.end());
    std::sort(all_latency.begin(), all_latency.end());
    const double median =
        sorted.size() % 2 == 1
            ? sorted[sorted.size() / 2]
            : (sorted[sorted.size() / 2 - 1] + sorted[sorted.size() / 2]) / 2.0;
    const std::uint64_t peak = peak_rss_bytes();

    std::array<char, 32> p50{};
    std::array<char, 32> p95{};
    std::array<char, 32> p99{};
    if (all_latency.empty()) {
      (void)std::snprintf(p50.data(), p50.size(), "N/A");
      (void)std::snprintf(p95.data(), p95.size(), "N/A");
      (void)std::snprintf(p99.data(), p99.size(), "N/A");
    } else {
      (void)std::snprintf(p50.data(), p50.size(), "%.0f",
                          percentile(all_latency, 0.50));
      (void)std::snprintf(p95.data(), p95.size(), "%.0f",
                          percentile(all_latency, 0.95));
      (void)std::snprintf(p99.data(), p99.size(), "%.0f",
                          percentile(all_latency, 0.99));
    }
    std::printf("large_object_bench: bytes=%" PRIu64 " chunk=%" PRIu64
                " slots=%" PRIu64 " api=%s verify=%s kind=%s median=%.3f GiB/s "
                "min=%.3f max=%.3f chunks=%" PRIu64 " peak_rss=%" PRIu64
                " p50=%s p95=%s p99=%s ns\n",
                opts.bytes, opts.chunk, opts.slots, opts.api.c_str(),
                opts.verify.c_str(), kind_name(opts.kind), median,
                sorted.front(), sorted.back(), chunk_count, peak, p50.data(),
                p95.data(), p99.data());

    if (!opts.json.empty()) {
      std::ofstream out(opts.json);
      if (!out) {
        throw std::runtime_error("could not open --json");
      }
      out << "{\n"
          << "  \"bytes\": " << opts.bytes << ",\n"
          << "  \"chunk\": " << opts.chunk << ",\n"
          << "  \"slots\": " << opts.slots << ",\n"
          << R"(  "api": ")" << opts.api << "\",\n"
          << R"(  "verify": ")" << opts.verify << "\",\n"
          << R"(  "kind": ")" << kind_name(opts.kind) << "\",\n"
          << "  \"reps\": " << opts.reps << ",\n"
          << "  \"warmup\": " << opts.warmup << ",\n"
          << "  \"chunks\": " << chunk_count << ",\n"
          << "  \"median_gib_s\": " << median << ",\n"
          << "  \"min_gib_s\": " << sorted.front() << ",\n"
          << "  \"max_gib_s\": " << sorted.back() << ",\n"
          << "  \"latency_p50_ns\": ";
      if (all_latency.empty()) {
        out << "null";
      } else {
        out << percentile(all_latency, 0.50);
      }
      out << ",\n  \"latency_p95_ns\": ";
      if (all_latency.empty()) {
        out << "null";
      } else {
        out << percentile(all_latency, 0.95);
      }
      out << ",\n  \"latency_p99_ns\": ";
      if (all_latency.empty()) {
        out << "null";
      } else {
        out << percentile(all_latency, 0.99);
      }
      out << ",\n"
          << "  \"latency_samples\": " << all_latency.size() << ",\n"
          << "  \"peak_rss_bytes\": " << peak << ",\n"
          << "  \"runs\": [";
      for (std::size_t i = 0; i < results.size(); ++i) {
        out << (i == 0 ? "" : ",") << results[i].seconds;
      }
      out << "]\n}\n";
    }
    return 0;
  } catch (const std::exception &error) {
    (void)std::fprintf(stderr, "large_object_bench: %s\n", error.what());
    return 1;
  }
} catch (const std::exception &e) {
  (void)std::fprintf(stderr, "large_object_bench: uncaught exception: %s\n",
                     e.what());
  return 1;
} catch (...) {
  (void)std::fprintf(stderr,
                     "large_object_bench: uncaught unknown exception\n");
  return 1;
}
