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
#include "mpmc/shm.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <format>
#include <fstream>
#include <memory>
#include <mutex>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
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

constexpr unsigned kBitsPerByte = 8;
constexpr std::size_t kWordBytes = sizeof(std::uint64_t);
constexpr std::size_t kRecordBytes = 4U * sizeof(std::uint64_t);
constexpr std::uint64_t kDocumentRecordOffset = 8;
constexpr std::uint64_t kDocumentStreamOffset = 16;
constexpr std::uint64_t kDocumentTotalOffset = 24;
constexpr std::uint64_t kDocumentFieldMaskOffset = 28;
constexpr std::uint64_t kDocumentStringLengthOffset = 32;
constexpr std::uint64_t kDocumentMapCountOffset = 36;
constexpr std::uint64_t kDocumentTreeCountOffset = 40;
constexpr std::uint64_t kDocumentGraphCountOffset = 44;
constexpr std::uint64_t kDocumentFormatVersionOffset = 48;
constexpr std::uint64_t kDocumentReservedOffset = 52;
constexpr std::uint64_t kDocumentChecksumOffset = 56;
constexpr std::uint64_t kDocumentStringBase = 64;
constexpr std::uint64_t kDocumentMapBase = 320;
constexpr std::uint64_t kDocumentMapEntryBytes = 2U * sizeof(std::uint64_t);
constexpr std::uint64_t kDocumentTreeBase = 832;
constexpr std::uint64_t kDocumentTreeEntryBytes = 3U * sizeof(std::uint64_t);
constexpr std::uint64_t kDocumentGraphBase = 1600;
constexpr std::uint64_t kDocumentGraphEntryBytes = 3U * sizeof(std::uint64_t);
constexpr std::uint64_t kDocumentPaddingBase = 3136;
constexpr std::uint64_t kDocumentPaddingBytes = 960;
constexpr std::uint32_t kDocumentFieldMask = 0x1f;
constexpr std::uint64_t kDocumentStringSeed = 37;
constexpr std::uint64_t kDocumentStringStep = 11;
constexpr std::uint32_t kDocumentPrintableBase = 0x20;
constexpr std::uint64_t kDocumentPrintableRange = 95;
constexpr std::uint64_t kDocumentMapMin = 8;
constexpr std::uint64_t kDocumentMapRange = 25;
constexpr std::uint64_t kDocumentGraphMin = 16;
constexpr std::uint64_t kDocumentGraphRange = 49;
constexpr std::uint8_t kDocumentPaddingSeed = 0x5a;
constexpr std::uint64_t kDocumentPaddingRecordStep = 31;
constexpr std::uint64_t kDocumentPaddingIndexStep = 17;
constexpr std::uint64_t kDocumentGraphKeyStep = 7;
constexpr std::uint64_t kDocumentGraphValueStep = 13;
constexpr std::uint64_t kDocumentSliceBytes = 5000;
constexpr std::uint64_t kConformanceRangeBytes = 1000;
constexpr std::uint64_t kHashSplitBytes = 13;
constexpr std::uint64_t kFrameVersionOffset = 8;
constexpr std::uint64_t kFrameHeaderBytesOffset = 12;
constexpr std::uint64_t kFrameStreamOffset = 16;
constexpr std::uint64_t kFrameTotalOffset = 24;
constexpr std::uint64_t kFrameOffsetOffset = 32;
constexpr std::uint64_t kFramePayloadOffset = 40;
constexpr std::uint64_t kFrameIndexOffset = 44;
constexpr std::uint64_t kFrameChunkCountOffset = 48;
constexpr std::uint64_t kFrameKindOffset = 52;
constexpr std::uint64_t kFrameReserved53Offset = 53;
constexpr std::uint64_t kFrameFlagsOffset = 54;
constexpr std::uint64_t kFrameReserved55Offset = 55;
constexpr std::uint64_t kFrameChecksumOffset = 56;
constexpr std::uint64_t kNsPerMs = 1000000U;
constexpr unsigned kKiBShift = 10U;
#if !defined(__APPLE__)
constexpr std::uint64_t kKiBBytes = UINT64_C(1) << kKiBShift;
#endif
constexpr unsigned kMiBShift = 20U;
constexpr unsigned kGiBShift = 30U;
constexpr std::uint64_t kMappingCapBytes = UINT64_C(64) << kGiBShift;
constexpr std::size_t kPercentileBufferBytes = 32;
constexpr double kP50 = 0.50;
constexpr double kP95 = 0.95;
constexpr double kP99 = 0.99;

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
  // NOLINTNEXTLINE(modernize-avoid-c-arrays, hicpp-avoid-c-arrays, cppcoreguidelines-avoid-c-arrays): unique_ptr<T[]> is the array-ownership specialization, not a C array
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

void put_u32(std::span<std::uint8_t> buffer, std::uint32_t value) {
  buffer[0] = static_cast<std::uint8_t>(value);
  buffer[1] = static_cast<std::uint8_t>(value >> kBitsPerByte);
  buffer[2] = static_cast<std::uint8_t>(value >> (2U * kBitsPerByte));
  buffer[3] = static_cast<std::uint8_t>(value >> (3U * kBitsPerByte));
}

void put_u64(std::span<std::uint8_t> buffer, std::uint64_t value) {
  put_u32(buffer, static_cast<std::uint32_t>(value));
  put_u32(buffer.subspan(4),
          static_cast<std::uint32_t>(value >> (4U * kBitsPerByte)));
}

auto get_u32(std::span<const std::uint8_t> buffer) -> std::uint32_t {
  return static_cast<std::uint32_t>(buffer[0]) |
         (static_cast<std::uint32_t>(buffer[1]) << kBitsPerByte) |
         (static_cast<std::uint32_t>(buffer[2]) << (2U * kBitsPerByte)) |
         (static_cast<std::uint32_t>(buffer[3]) << (3U * kBitsPerByte));
}

auto get_u64(std::span<const std::uint8_t> buffer) -> std::uint64_t {
  return static_cast<std::uint64_t>(get_u32(buffer)) |
         (static_cast<std::uint64_t>(get_u32(buffer.subspan(4)))
          << (4U * kBitsPerByte));
}

auto hash_update(std::uint64_t hash,
                 std::span<const std::uint8_t> data) -> std::uint64_t {
  std::size_t index = 0;
  for (; index + kWordBytes <= data.size(); index += kWordBytes) {
    hash = (hash ^ get_u64(data.subspan(index))) * kHashPrime;
  }
  for (; index < data.size(); ++index) {
    hash = (hash ^ data[index]) * kHashPrime;
  }
  return hash;
}

auto hash_byte(std::uint64_t hash,
               std::span<const std::uint8_t> data) -> std::uint64_t {
  for (const std::uint8_t byte : data) {
    hash = (hash ^ byte) * kHashPrime;
  }
  return hash;
}

void document_fill(std::uint64_t stream_id, std::uint64_t record,
                   std::span<std::uint8_t> out) {
  std::memset(out.data(), 0, kDocumentBytes);
  const std::uint64_t string_len = 32 + record % 193;
  const std::uint64_t map_count = kDocumentMapMin + record % kDocumentMapRange;
  const std::uint64_t tree_nodes = UINT64_C(8) << (record % 3);
  const std::uint64_t graph_edges =
      kDocumentGraphMin + record % kDocumentGraphRange;
  put_u64(out, kDocumentMagic);
  put_u64(out.subspan(kDocumentRecordOffset), record);
  put_u64(out.subspan(kDocumentStreamOffset), stream_id);
  put_u32(out.subspan(kDocumentTotalOffset),
          static_cast<std::uint32_t>(kDocumentBytes));
  put_u32(out.subspan(kDocumentFieldMaskOffset), kDocumentFieldMask);
  put_u32(out.subspan(kDocumentStringLengthOffset),
          static_cast<std::uint32_t>(string_len));
  put_u32(out.subspan(kDocumentMapCountOffset),
          static_cast<std::uint32_t>(map_count));
  put_u32(out.subspan(kDocumentTreeCountOffset),
          static_cast<std::uint32_t>(tree_nodes));
  put_u32(out.subspan(kDocumentGraphCountOffset),
          static_cast<std::uint32_t>(graph_edges));
  put_u32(out.subspan(kDocumentFormatVersionOffset), 1);
  put_u32(out.subspan(kDocumentReservedOffset), 0);
  put_u64(out.subspan(kDocumentChecksumOffset), 0);
  for (std::uint64_t j = 0; j < string_len; ++j) {
    const std::uint64_t byte =
        (stream_id >> ((j % kWordBytes) * kBitsPerByte)) & 0xffU;
    out[kDocumentStringBase + j] = static_cast<std::uint8_t>(
        kDocumentPrintableBase +
        (record * kDocumentStringSeed + j * kDocumentStringStep + byte) %
            kDocumentPrintableRange);
  }
  for (std::uint64_t k = 0; k < map_count; ++k) {
    const std::uint64_t key = (record * kValuePrime) ^ (k * kHashPrime);
    const auto entry =
        out.subspan(kDocumentMapBase + k * kDocumentMapEntryBytes);
    put_u64(entry, key);
    put_u64(entry.subspan(kWordBytes), key ^ (stream_id + k));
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
    const auto entry =
        out.subspan(kDocumentTreeBase + node_index * kDocumentTreeEntryBytes);
    put_u64(entry, parent);
    put_u64(entry.subspan(kWordBytes), value);
    put_u64(entry.subspan(2U * kWordBytes), child_mask);
  }
  const std::uint64_t mask = tree_nodes - 1;
  for (std::uint64_t edge_index = 0; edge_index < graph_edges; ++edge_index) {
    const auto entry =
        out.subspan(kDocumentGraphBase + edge_index * kDocumentGraphEntryBytes);
    put_u64(entry, (record + edge_index * kDocumentGraphKeyStep) & mask);
    put_u64(entry.subspan(kWordBytes),
            (record + edge_index * kDocumentGraphValueStep + 1) & mask);
    put_u64(entry.subspan(2U * kWordBytes),
            stream_id ^ (record * kValuePrime) ^ edge_index);
  }
  for (std::uint64_t i = 0; i < kDocumentPaddingBytes; ++i) {
    out[kDocumentPaddingBase + i] = static_cast<std::uint8_t>(
        kDocumentPaddingSeed + record * kDocumentPaddingRecordStep +
        i * kDocumentPaddingIndexStep);
  }
}

void document_fill_range(const document_range &range,
                         std::span<std::uint8_t> out) {
  std::array<std::uint8_t, kDocumentBytes> scratch{};
  std::uint64_t done = 0;
  while (done < range.length) {
    const std::uint64_t global = range.offset + done;
    const std::uint64_t record = global / kDocumentBytes;
    const std::uint64_t within = global % kDocumentBytes;
    const std::uint64_t take =
        std::min(range.length - done, kDocumentBytes - within);
    document_fill(range.stream_id, record, scratch);
    std::memcpy(out.subspan(static_cast<std::size_t>(done)).data(),
                std::span<const std::uint8_t>(scratch)
                    .subspan(static_cast<std::size_t>(within))
                    .data(),
                static_cast<std::size_t>(take));
    done += take;
  }
}

auto document_check_range(const document_range &range,
                          std::span<const std::uint8_t> data) -> bool {
  std::array<std::uint8_t, kDocumentBytes> scratch{};
  std::uint64_t done = 0;
  while (done < range.length) {
    const std::uint64_t global = range.offset + done;
    const std::uint64_t record = global / kDocumentBytes;
    const std::uint64_t within = global % kDocumentBytes;
    const std::uint64_t take =
        std::min(range.length - done, kDocumentBytes - within);
    document_fill(range.stream_id, record, scratch);
    if (std::memcmp(std::span<const std::uint8_t>(scratch)
                        .subspan(static_cast<std::size_t>(within))
                        .data(),
                    data.subspan(static_cast<std::size_t>(done)).data(),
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
      {UINT64_C(0x0123456789abcdef), (UINT64_C(1) << (4U * kBitsPerByte)) + 3,
       0, kDocumentBytes, 0, false},
      {UINT64_C(0xfedcba9876543210), UINT64_MAX, 0, kDocumentBytes, 0, false},
      {UINT64_C(0x0123456789abcdef), 709274, 0, kDocumentBytes, 0, false},
      {UINT64_C(0xfffffffffffffffd), 0, 0, kDocumentBytes, 0, false},
      {UINT64_C(0x0123456789abcdef), 1, kConformanceRangeBytes,
       kConformanceRangeBytes, 0, false},
      {UINT64_C(0x0123456789abcdef), 2, 0, 32, 0, false},
      {UINT64_C(0xfedcba9876543210), 3, 0, kHashSplitBytes, 0, false},
      {UINT64_C(0x0123456789abcdef), 0, 0, kDocumentSliceBytes,
       UINT64_C(4294996091), true},
  }};
  std::array<std::uint8_t, kDocumentBytes> record{};
  std::array<std::uint8_t, kDocumentSliceBytes> slice{};
  std::uint64_t wire = kHashOffset;
  std::uint64_t byte = kByteHashOffset;
  for (const test_case &test : cases) {
    std::span<const std::uint8_t> data;
    if (test.global) {
      document_fill_range({test.stream, test.offset, test.len}, slice);
      data = slice;
    } else {
      document_fill(test.stream, test.record, record);
      data =
          std::span<const std::uint8_t>(record).subspan(test.begin, test.len);
    }
    wire = hash_update(wire, data);
    byte = hash_byte(byte, data);
  }
  std::array<std::uint8_t, kDocumentBytes> first{};
  document_fill(UINT64_C(0x0123456789abcdef), 0, first);
  std::uint64_t chunked = hash_update(
      kHashOffset,
      std::span<const std::uint8_t>(first).subspan(0, kHashSplitBytes));
  chunked = hash_update(
      chunked, std::span<const std::uint8_t>(first).subspan(kHashSplitBytes));
  if (chunked != UINT64_C(0x327cc9a6152af18d)) {
    return false;
  }
  return wire == UINT64_C(0x34f3b4e52e57f20b) &&
         byte == UINT64_C(0x238fb2d77ea8c547);
}

void write_header(std::span<std::uint8_t> buffer, const run &state,
                  const header_fields &fields) {
  std::memset(buffer.data(), 0, kHeaderBytes);
  put_u64(buffer, kMagic);
  put_u32(buffer.subspan(kFrameVersionOffset), kVersion);
  put_u32(buffer.subspan(kFrameHeaderBytesOffset),
          static_cast<std::uint32_t>(kHeaderBytes));
  put_u64(buffer.subspan(kFrameStreamOffset), state.stream_id);
  put_u64(buffer.subspan(kFrameTotalOffset), state.total);
  put_u64(buffer.subspan(kFrameOffsetOffset), fields.offset);
  put_u32(buffer.subspan(kFramePayloadOffset),
          static_cast<std::uint32_t>(fields.payload));
  put_u32(buffer.subspan(kFrameIndexOffset), fields.index);
  put_u32(buffer.subspan(kFrameChunkCountOffset),
          static_cast<std::uint32_t>(state.chunk_count));
  buffer[kFrameKindOffset] = static_cast<std::uint8_t>(state.kind);
  buffer[kFrameFlagsOffset] =
      static_cast<std::uint8_t>(fields.last ? kFlagLast : 0);
  put_u64(buffer.subspan(kFrameChecksumOffset), fields.checksum);
}

auto read_header(std::span<const std::uint8_t> buffer, const run &state,
                 std::uint64_t &offset, std::uint64_t &payload,
                 std::uint32_t &index, bool &last,
                 std::uint64_t &checksum) -> bool {
  if (get_u64(buffer) != kMagic ||
      get_u32(buffer.subspan(kFrameVersionOffset)) != kVersion ||
      get_u32(buffer.subspan(kFrameHeaderBytesOffset)) != kHeaderBytes ||
      get_u64(buffer.subspan(kFrameStreamOffset)) != state.stream_id ||
      get_u64(buffer.subspan(kFrameTotalOffset)) != state.total ||
      get_u32(buffer.subspan(kFrameChunkCountOffset)) != state.chunk_count ||
      buffer[kFrameKindOffset] != state.kind ||
      buffer[kFrameReserved53Offset] != 0 ||
      buffer[kFrameReserved55Offset] != 0 ||
      (static_cast<unsigned>(buffer[kFrameFlagsOffset]) &
       ~static_cast<unsigned>(kFlagLast)) != 0) {
    return false;
  }
  offset = get_u64(buffer.subspan(kFrameOffsetOffset));
  payload = get_u32(buffer.subspan(kFramePayloadOffset));
  index = get_u32(buffer.subspan(kFrameIndexOffset));
  last = (buffer[kFrameFlagsOffset] & kFlagLast) != 0;
  checksum = get_u64(buffer.subspan(kFrameChecksumOffset));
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

void fill_payload(const run &state, std::span<std::uint8_t> data,
                  std::uint64_t offset, std::size_t len) {
  if (state.kind == kKindDocument) {
    document_fill_range({state.stream_id, offset, len}, data);
    return;
  }
  if (state.kind == kKindArray) {
    for (std::size_t i = 0; i + kWordBytes <= len; i += kWordBytes) {
      put_u64(data.subspan(i),
              array_value(state.stream_id, (offset + i) / kWordBytes));
    }
  } else {
    for (std::size_t i = 0; i + kRecordBytes <= len; i += kRecordBytes) {
      const std::uint64_t index = (offset + i) / kRecordBytes;
      const std::uint64_t value = index * kValuePrime;
      const auto record = data.subspan(i);
      put_u64(record, index);
      put_u64(record.subspan(kWordBytes), value);
      put_u64(record.subspan(2U * kWordBytes), state.stream_id);
      put_u64(record.subspan(3U * kWordBytes), index ^ value);
    }
  }
}

auto check_payload(const run &state, std::span<const std::uint8_t> data,
                   std::uint64_t offset, std::size_t len) -> bool {
  if (state.kind == kKindDocument) {
    return document_check_range({state.stream_id, offset, len}, data);
  }
  if (state.kind == kKindArray) {
    for (std::size_t i = 0; i + kWordBytes <= len; i += kWordBytes) {
      if (get_u64(data.subspan(i)) !=
          array_value(state.stream_id, (offset + i) / kWordBytes)) {
        return false;
      }
    }
  } else {
    for (std::size_t i = 0; i + kRecordBytes <= len; i += kRecordBytes) {
      const std::uint64_t index = (offset + i) / kRecordBytes;
      const std::uint64_t value = index * kValuePrime;
      const auto record = data.subspan(i);
      if (get_u64(record) != index ||
          get_u64(record.subspan(kWordBytes)) != value ||
          get_u64(record.subspan(2U * kWordBytes)) != state.stream_id ||
          get_u64(record.subspan(3U * kWordBytes)) != (index ^ value)) {
        return false;
      }
    }
  }
  return true;
}

enum class receive_step : std::uint8_t { ok, retry, fatal };

auto consume_message(run &state, mpmc::shm::message &message,
                     std::uint64_t received, std::uint64_t &hash) -> bool {
  if (message.size() < kHeaderBytes) {
    fail(state, "short message");
    return false;
  }
  std::uint64_t offset = 0;
  std::uint64_t payload = 0;
  std::uint32_t index = 0;
  bool last = false;
  std::uint64_t checksum = 0;
  const std::span<const std::uint8_t> bytes(message.data(), message.size());
  if (!read_header(bytes, state, offset, payload, index, last, checksum) ||
      bytes.size() != kHeaderBytes + payload || index != received) {
    fail(state, "bad header");
    return false;
  }
  const std::span<const std::uint8_t> payload_bytes =
      bytes.subspan(kHeaderBytes, payload);
  if (state.verify_checksum) {
    hash = hash_update(hash, payload_bytes);
    if (hash != checksum) {
      fail(state, "checksum mismatch");
      return false;
    }
  }
  if (state.verify_payload &&
      !check_payload(state, payload_bytes, offset, payload)) {
    fail(state, "payload mismatch");
    return false;
  }
  const std::uint64_t slot = index % state.ring_size;
  const std::uint64_t published =
      state.published[slot].load(std::memory_order_relaxed);
  if (state.latency_enabled && published != 0 && now_ns() >= published &&
      state.latency_ns.size() < kLatencySampleLimit) {
    state.latency_ns.push_back(now_ns() - published);
  }
  if (message.release() != mpmc::shm::status::ok) {
    fail(state, "release failed");
    return false;
  }
  return true;
}

auto receive_message(run &state, std::uint64_t received,
                     std::uint64_t &hash) -> receive_step {
  mpmc::shm::message message;
  const mpmc::shm::status status = state.channel->try_recv(message);
  if (status == mpmc::shm::status::empty) {
    return receive_step::retry;
  }
  if (status != mpmc::shm::status::ok) {
    fail(state, "receive failed");
    return receive_step::fatal;
  }
  return consume_message(state, message, received, hash) ? receive_step::ok
                                                         : receive_step::fatal;
}

void consume(run &state) {
  state.ready.store(true, std::memory_order_release);
  try {
    while (!state.start.load(std::memory_order_acquire)) {
      mpmc_bench::spin_pause();
    }
    std::uint64_t received = 0;
    std::uint64_t hash = kHashOffset;
    std::uint64_t deadline = now_ns() + kWaitMs * kNsPerMs;
    while (received < state.chunk_count) {
      if (state.failed.load()) {
        return;
      }
      const receive_step step = receive_message(state, received, hash);
      if (step == receive_step::fatal) {
        return;
      }
      if (step == receive_step::retry) {
        if (now_ns() > deadline) {
          fail(state, "consumer timed out");
          return;
        }
        mpmc_bench::spin_pause();
        continue;
      }
      ++received;
      deadline = now_ns() + kWaitMs * kNsPerMs;
    }
  } catch (const std::exception &error) {
    fail(state, error.what());
  }
}

auto chunk_payload(const run &state, std::uint64_t index) -> std::uint64_t {
  const std::uint64_t offset = index * state.chunk;
  return state.total - offset < state.chunk ? state.total - offset
                                            : state.chunk;
}

auto prepare_copy(run &state, const header_fields &fields,
                  std::uint64_t hash) -> std::uint64_t {
  const std::span<std::uint8_t> slot(state.copy_buffer);
  const auto payload_bytes = slot.subspan(kHeaderBytes, fields.payload);
  fill_payload(state, payload_bytes, fields.offset, fields.payload);
  header_fields updated = fields;
  if (state.verify_checksum) {
    updated.checksum = hash_update(hash, payload_bytes);
  }
  write_header(slot, state, updated);
  return updated.checksum;
}

auto send_zero_copy(run &state, const header_fields &fields, std::uint64_t hash,
                    std::uint64_t &checksum) -> mpmc::shm::status {
  return state.channel->send_with(
      [&](std::uint8_t *buffer, std::uint64_t capacity) {
        if (capacity < kHeaderBytes + fields.payload) {
          throw std::runtime_error("slot is too small");
        }
        const std::span<std::uint8_t> slot(buffer,
                                           static_cast<std::size_t>(capacity));
        const auto payload_bytes = slot.subspan(kHeaderBytes, fields.payload);
        fill_payload(state, payload_bytes, fields.offset, fields.payload);
        header_fields updated = fields;
        if (state.verify_checksum) {
          updated.checksum = hash_update(hash, payload_bytes);
        }
        checksum = updated.checksum;
        write_header(slot, state, updated);
        return kHeaderBytes + fields.payload;
      });
}

auto send_chunk(run &state, std::uint64_t index, std::uint64_t &hash,
                std::uint64_t deadline) -> bool {
  const std::uint64_t offset = index * state.chunk;
  const std::uint64_t payload = chunk_payload(state, index);
  const std::uint64_t started = now_ns();
  state.published[index % state.ring_size].store(started,
                                                 std::memory_order_relaxed);
  const header_fields fields{offset, payload, static_cast<std::uint32_t>(index),
                             index + 1 == state.chunk_count, 0};
  std::uint64_t checksum = 0;
  if (!state.zero_copy) {
    checksum = prepare_copy(state, fields, hash);
  }
  for (;;) {
    if (state.failed.load()) {
      return false;
    }
    const mpmc::shm::status status =
        state.zero_copy ? send_zero_copy(state, fields, hash, checksum)
                        : state.channel->try_send(state.copy_buffer.data(),
                                                  kHeaderBytes + payload);
    if (status == mpmc::shm::status::no_buffer) {
      if (now_ns() > deadline) {
        fail(state, "producer timed out");
        return false;
      }
      mpmc_bench::spin_pause();
      continue;
    }
    if (status != mpmc::shm::status::ok) {
      fail(state, "send failed");
      return false;
    }
    if (state.verify_checksum) {
      hash = checksum;
    }
    return true;
  }
}

void produce(run &state) {
  try {
    while (!state.start.load(std::memory_order_acquire)) {
      mpmc_bench::spin_pause();
    }
    std::uint64_t hash = kHashOffset;
    std::uint64_t deadline = now_ns() + kWaitMs * kNsPerMs;
    for (std::uint64_t index = 0; index < state.chunk_count; ++index) {
      if (state.failed.load()) {
        return;
      }
      if (!send_chunk(state, index, hash, deadline)) {
        return;
      }
      deadline = now_ns() + kWaitMs * kNsPerMs;
    }
  } catch (const std::exception &error) {
    fail(state, error.what());
  }
}

struct channel_guard {
  std::string name;
  bool armed = true;
  channel_guard() = default;
  explicit channel_guard(const char *guard_name) : name(guard_name) {}
  channel_guard(const channel_guard &) = delete;
  auto operator=(const channel_guard &) -> channel_guard & = delete;
  channel_guard(channel_guard &&) = delete;
  auto operator=(channel_guard &&) -> channel_guard & = delete;
  ~channel_guard() {
    if (armed) {
      const auto status = mpmc::shm::channel::remove(name);
      if (status != mpmc::shm::status::ok &&
          status != mpmc::shm::status::not_found) {
        mpmc_bench::print(
            stderr, "large_object_bench: remove failed for channel {}\n", name);
      }
    }
  }
};

struct result {
  double seconds = 0;
  std::vector<std::uint64_t> latency_ns;
};

auto chunks_for(const options &opts) -> std::uint64_t {
  const std::uint64_t quotient = opts.bytes / opts.chunk;
  if (quotient > UINT32_MAX) {
    throw std::runtime_error("object needs too many chunks");
  }
  const std::uint64_t chunk_count =
      quotient + (opts.bytes % opts.chunk != 0 ? 1U : 0U);
  if (chunk_count == 0 || chunk_count > UINT32_MAX) {
    throw std::runtime_error("object needs too many chunks");
  }
  return chunk_count;
}

auto run_once(const options &opts, std::uint64_t sequence) -> result {
  const std::uint64_t slot_size = opts.chunk + kHeaderBytes;
  const std::uint64_t chunk_count = chunks_for(opts);
  const std::uint64_t stream_id =
      (static_cast<std::uint64_t>(static_cast<std::uint32_t>(::getpid()))
       << (4U * kBitsPerByte)) ^
      static_cast<std::uint64_t>(sequence + 1) * UINT64_C(0x9e3779b97f4a7c15);
  std::array<char, MPMC_SHM_NAME_MAX + 1> name{};
  mpmc_bench::copy_text(std::format("mpmc-large-bench-{}-{:x}",
                                    static_cast<std::int64_t>(::getpid()),
                                    stream_id),
                        name.data(), name.size());
  mpmc_bench::print(stderr, "large_object_bench: channel={}\n", name.data());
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
      // NOLINTNEXTLINE(modernize-avoid-c-arrays, hicpp-avoid-c-arrays, cppcoreguidelines-avoid-c-arrays): make_unique<T[]> is the array-ownership specialization, not a C array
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
  if (text == nullptr || *text < '0' || *text > '9') {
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
  if (text == nullptr || *text < '0' || *text > '9') {
    throw std::runtime_error("invalid size");
  }
  char *end = nullptr;
  errno = 0;
  const std::uint64_t value = std::strtoull(text, &end, 10);
  if (errno != 0 || end == text || value == 0) {
    throw std::runtime_error("invalid size");
  }
  std::uint64_t multiplier = 1;
  const std::string_view suffix(end);
  std::size_t position = 0;
  if (position < suffix.size() &&
      (suffix[position] == 'k' || suffix[position] == 'K' ||
       suffix[position] == 'm' || suffix[position] == 'M' ||
       suffix[position] == 'g' || suffix[position] == 'G')) {
    if (suffix[position] == 'g' || suffix[position] == 'G') {
      multiplier = UINT64_C(1) << kGiBShift;
    } else if (suffix[position] == 'm' || suffix[position] == 'M') {
      multiplier = UINT64_C(1) << kMiBShift;
    } else {
      multiplier = UINT64_C(1) << kKiBShift;
    }
    ++position;
  }
  if (position < suffix.size() &&
      (suffix[position] == 'i' || suffix[position] == 'I')) {
    ++position;
  }
  if (position < suffix.size() &&
      (suffix[position] == 'b' || suffix[position] == 'B')) {
    ++position;
  }
  if (position != suffix.size() || value > UINT64_MAX / multiplier) {
    throw std::runtime_error("invalid size");
  }
  return value * multiplier;
}

void usage() {
  mpmc_bench::print(
      stderr, "usage: large_object_bench [--bytes N] [--chunk N] [--slots N] "
              "[--reps N] [--warmup N]\n"
              "         [--api zero|copy] [--verify checksum|full|none] "
              "[--kind array|records|document] [--json FILE]\n"
              "  defaults: 256M 4M 2 3 1 zero checksum records\n");
}

auto peak_rss_bytes() -> std::uint64_t {
  // NOLINTNEXTLINE(misc-include-cleaner): glibc header model does not map <sys/resource.h> to rusage
  struct rusage usage {};
  if (getrusage(RUSAGE_SELF, &usage) != 0) {
    return 0;
  }
#if defined(__APPLE__)
  return static_cast<std::uint64_t>(usage.ru_maxrss);
#else
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-union-access): glibc exposes ru_maxrss through an anonymous union
  return static_cast<std::uint64_t>(usage.ru_maxrss) * kKiBBytes;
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

enum class option_effect : std::uint8_t { unknown, flag, takes_value };

struct option_token {
  const char *name;
  const char *value;
};

auto parse_kind(const std::string &text) -> std::uint16_t {
  if (text == "array") {
    return kKindArray;
  }
  if (text == "records") {
    return kKindRecords;
  }
  if (text == "document") {
    return kKindDocument;
  }
  throw std::runtime_error("invalid --kind");
}

auto parse_repetitions(const char *text, bool warmup) -> std::uint32_t {
  const std::uint64_t value = parse_count(text);
  if (value > UINT32_MAX) {
    throw std::runtime_error(warmup ? "invalid --warmup" : "invalid --reps");
  }
  return static_cast<std::uint32_t>(value);
}

auto apply_option(options &opts, option_token token) -> option_effect {
  const char *const name = token.name;
  const char *const value = token.value;
  if (std::strcmp(name, "--help") == 0) {
    return option_effect::flag;
  }
  if (value == nullptr) {
    return option_effect::unknown;
  }
  if (std::strcmp(name, "--bytes") == 0) {
    opts.bytes = parse_size(value);
    return option_effect::takes_value;
  }
  if (std::strcmp(name, "--chunk") == 0) {
    opts.chunk = parse_size(value);
    return option_effect::takes_value;
  }
  if (std::strcmp(name, "--slots") == 0) {
    opts.slots = parse_count(value);
    return option_effect::takes_value;
  }
  if (std::strcmp(name, "--reps") == 0) {
    opts.reps = parse_repetitions(value, false);
    return option_effect::takes_value;
  }
  if (std::strcmp(name, "--warmup") == 0) {
    opts.warmup = parse_repetitions(value, true);
    return option_effect::takes_value;
  }
  if (std::strcmp(name, "--api") == 0) {
    opts.api = value;
    return option_effect::takes_value;
  }
  if (std::strcmp(name, "--verify") == 0) {
    opts.verify = value;
    return option_effect::takes_value;
  }
  if (std::strcmp(name, "--kind") == 0) {
    opts.kind = parse_kind(value);
    return option_effect::takes_value;
  }
  if (std::strcmp(name, "--json") == 0) {
    opts.json = value;
    return option_effect::takes_value;
  }
  return option_effect::unknown;
}

struct invocation {
  options opts;
  int exit_code = 0;
  bool should_exit = false;
};

auto parse_invocation(int argc, char **argv) -> invocation {
  options opts;
  const std::span<char *> arguments(argv, static_cast<std::size_t>(argc));
  std::size_t arg_index = 1;
  while (arg_index < arguments.size()) {
    const option_token token{
        arguments[arg_index],
        arg_index + 1 < arguments.size() ? arguments[arg_index + 1] : nullptr};
    const option_effect effect = apply_option(opts, token);
    if (effect == option_effect::flag) {
      usage();
      return invocation{opts, 0, true};
    }
    if (effect == option_effect::unknown) {
      usage();
      return invocation{opts, 2, true};
    }
    arg_index += 2;
  }
  return invocation{opts, 0, false};
}

auto kind_width(std::uint16_t kind) -> std::uint64_t {
  if (kind == kKindArray) {
    return kWordBytes;
  }
  if (kind == kKindRecords) {
    return kRecordBytes;
  }
  return 1;
}

void validate_options(const options &opts) {
  if (opts.api != "zero" && opts.api != "copy") {
    throw std::runtime_error("invalid --api");
  }
  if (opts.verify != "checksum" && opts.verify != "full" &&
      opts.verify != "none") {
    throw std::runtime_error("invalid --verify");
  }
  const std::uint64_t width = kind_width(opts.kind);
  if ((width > 1 && (opts.bytes % width != 0 || opts.chunk % width != 0)) ||
      opts.chunk == 0 ||
      opts.chunk > (UINT64_C(1) << kGiBShift) - kHeaderBytes ||
      opts.slots < 2 || opts.slots > (UINT64_C(1) << (3U * kBitsPerByte)) ||
      (opts.slots & (opts.slots - 1)) != 0 || opts.reps == 0) {
    throw std::runtime_error("invalid geometry or repetition count");
  }
  if (opts.slots > kMappingCapBytes / (opts.chunk + kHeaderBytes)) {
    throw std::runtime_error("mapping exceeds the default cap");
  }
  (void)chunks_for(opts);
}

struct benchmark_summary {
  std::vector<double> sorted;
  std::vector<std::uint64_t> latency;
  std::uint64_t chunk_count = 0;
  double median = 0;
};

auto summarize(const options &opts,
               const std::vector<result> &results) -> benchmark_summary {
  std::vector<double> rates;
  std::vector<std::uint64_t> latency;
  for (const result &entry : results) {
    rates.push_back(
        static_cast<double>(opts.bytes) /
        (static_cast<double>(UINT64_C(1) << kGiBShift) * entry.seconds));
    latency.insert(latency.end(), entry.latency_ns.begin(),
                   entry.latency_ns.end());
  }
  std::sort(rates.begin(), rates.end());
  std::sort(latency.begin(), latency.end());
  const double median =
      rates.size() % 2 == 1
          ? rates[rates.size() / 2]
          : (rates[rates.size() / 2 - 1] + rates[rates.size() / 2]) / 2.0;
  return benchmark_summary{rates, latency, chunks_for(opts), median};
}

void format_percentile(const std::vector<std::uint64_t> &latency, double buffer,
                       std::array<char, kPercentileBufferBytes> &out) {
  if (latency.empty()) {
    mpmc_bench::copy_text("N/A", out.data(), out.size());
    return;
  }
  mpmc_bench::copy_text(std::format("{:.0f}", percentile(latency, buffer)),
                        out.data(), out.size());
}

void print_summary(const options &opts, const benchmark_summary &summary,
                   std::uint64_t peak) {
  std::array<char, kPercentileBufferBytes> p50{};
  std::array<char, kPercentileBufferBytes> p95{};
  std::array<char, kPercentileBufferBytes> p99{};
  format_percentile(summary.latency, kP50, p50);
  format_percentile(summary.latency, kP95, p95);
  format_percentile(summary.latency, kP99, p99);
  mpmc_bench::print(
      stdout,
      "large_object_bench: bytes={} chunk={} slots={} api={} verify={} kind={} "
      "median={:.3f} GiB/s min={:.3f} max={:.3f} chunks={} peak_rss={} p50={} "
      "p95={} p99={} ns\n",
      opts.bytes, opts.chunk, opts.slots, opts.api, opts.verify,
      kind_name(opts.kind), summary.median, summary.sorted.front(),
      summary.sorted.back(), summary.chunk_count, peak, p50.data(), p95.data(),
      p99.data());
}

void write_json_latency(std::ofstream &out,
                        const std::vector<std::uint64_t> &latency,
                        double buffer) {
  if (latency.empty()) {
    out << "null";
    return;
  }
  out << percentile(latency, buffer);
}

void write_json(const options &opts, const benchmark_summary &summary,
                const std::vector<result> &results, std::uint64_t peak) {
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
      << "  \"chunks\": " << summary.chunk_count << ",\n"
      << "  \"median_gib_s\": " << summary.median << ",\n"
      << "  \"min_gib_s\": " << summary.sorted.front() << ",\n"
      << "  \"max_gib_s\": " << summary.sorted.back() << ",\n"
      << "  \"latency_p50_ns\": ";
  write_json_latency(out, summary.latency, kP50);
  out << ",\n  \"latency_p95_ns\": ";
  write_json_latency(out, summary.latency, kP95);
  out << ",\n  \"latency_p99_ns\": ";
  write_json_latency(out, summary.latency, kP99);
  out << ",\n"
      << "  \"latency_samples\": " << summary.latency.size() << ",\n"
      << "  \"peak_rss_bytes\": " << peak << ",\n"
      << "  \"runs\": [";
  for (std::size_t i = 0; i < results.size(); ++i) {
    out << (i == 0 ? "" : ",") << results[i].seconds;
  }
  out << "]\n}\n";
}

auto run_benchmark(const options &opts) -> int {
  for (std::uint32_t i = 0; i < opts.warmup; ++i) {
    (void)run_once(opts, i);
  }
  std::vector<result> results;
  results.reserve(opts.reps);
  for (std::uint32_t i = 0; i < opts.reps; ++i) {
    results.push_back(run_once(opts, opts.warmup + i));
  }
  const benchmark_summary summary = summarize(opts, results);
  const std::uint64_t peak = peak_rss_bytes();
  print_summary(opts, summary, peak);
  if (!opts.json.empty()) {
    write_json(opts, summary, results, peak);
  }
  return 0;
}

} // namespace

auto main(int argc, char **argv) -> int try {
  if (!document_conformance()) {
    mpmc_bench::print(stderr,
                      "large_object_bench: document conformance failed\n");
    return 1;
  }
  try {
    const invocation parsed = parse_invocation(argc, argv);
    if (parsed.should_exit) {
      return parsed.exit_code;
    }
    validate_options(parsed.opts);
    return run_benchmark(parsed.opts);
  } catch (const std::exception &error) {
    mpmc_bench::print(stderr, "large_object_bench: {}\n", error.what());
    return 1;
  }
} catch (const std::exception &e) {
  mpmc_bench::print(stderr, "large_object_bench: uncaught exception: {}\n",
                    e.what());
  return 1;
} catch (...) {
  mpmc_bench::print(stderr, "large_object_bench: uncaught unknown exception\n");
  return 1;
}
