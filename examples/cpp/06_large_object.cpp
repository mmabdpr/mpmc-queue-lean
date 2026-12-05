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

#include "example_format.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <mutex>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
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
constexpr unsigned kKiBShift = 10U;
constexpr unsigned kMiBShift = 20U;
constexpr unsigned kGiBShift = 30U;
constexpr unsigned kSlotsShift = 24U;
constexpr std::uint64_t kMappingCapBytes = UINT64_C(64) << kGiBShift;
constexpr std::uint64_t kDefaultTotalBytes = UINT64_C(64) << kMiBShift;
constexpr std::uint64_t kDefaultChunkBytes = UINT64_C(4) << kMiBShift;
constexpr std::uint64_t kDecimalBase = 10;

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
  std::size_t done = 0;
  while (done < range.length) {
    const std::uint64_t global = range.offset + done;
    const std::uint64_t record = global / kDocumentBytes;
    const auto within = static_cast<std::size_t>(global % kDocumentBytes);
    const std::size_t take = std::min(
        range.length - done, static_cast<std::size_t>(kDocumentBytes - within));
    document_fill(range.stream_id, record, scratch);
    std::memcpy(out.subspan(done).data(),
                std::span<const std::uint8_t>(scratch).subspan(within).data(),
                take);
    done += take;
  }
}

auto document_check_range(const document_range &range,
                          std::span<const std::uint8_t> data) -> bool {
  std::array<std::uint8_t, kDocumentBytes> scratch{};
  std::size_t done = 0;
  while (done < range.length) {
    const std::uint64_t global = range.offset + done;
    const std::uint64_t record = global / kDocumentBytes;
    const auto within = static_cast<std::size_t>(global % kDocumentBytes);
    const std::size_t take = std::min(
        range.length - done, static_cast<std::size_t>(kDocumentBytes - within));
    document_fill(range.stream_id, record, scratch);
    if (std::memcmp(
            std::span<const std::uint8_t>(scratch).subspan(within).data(),
            data.subspan(done).data(), take) != 0) {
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
  std::array<std::uint8_t, kConformanceRangeBytes> range{};
  document_fill_range({UINT64_C(0x0123456789abcdef),
                       kDocumentBytes + kConformanceRangeBytes, sizeof(range)},
                      range);
  if (chunked != UINT64_C(0x327cc9a6152af18d) ||
      !document_check_range({UINT64_C(0x0123456789abcdef),
                             kDocumentBytes + kConformanceRangeBytes,
                             sizeof(range)},
                            range)) {
    return false;
  }
  range[0] ^= 1U;
  if (document_check_range({UINT64_C(0x0123456789abcdef),
                            kDocumentBytes + kConformanceRangeBytes,
                            sizeof(range)},
                           range)) {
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
      const std::span<const std::uint8_t> bytes(message.data(), message.size());
      if (bytes.size() >= kHeaderBytes) {
        std::uint64_t offset = 0;
        std::uint64_t payload = 0;
        std::uint32_t index = 0;
        bool last = false;
        std::uint64_t checksum = 0;
        if (read_header(bytes, state, offset, payload, index, last, checksum) &&
            bytes.size() == kHeaderBytes + payload && index == received) {
          const std::span<const std::uint8_t> payload_bytes =
              bytes.subspan(kHeaderBytes, payload);
          hash = hash_update(hash, payload_bytes);
          valid = hash == checksum &&
                  check_payload(state, payload_bytes, offset, payload) &&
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
            const std::span<std::uint8_t> slot(
                buffer, static_cast<std::size_t>(capacity));
            const auto payload_bytes = slot.subspan(kHeaderBytes, payload);
            fill_payload(state, payload_bytes, offset, payload);
            checksum = hash_update(hash, payload_bytes);
            write_header(slot, state,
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

void usage(std::FILE *out) {
  example::print(out, "usage: 06_large_object [--bytes N] [--chunk N] "
                      "[--slots N] [--kind array|records|document]\n"
                      "  defaults: --bytes 64M --chunk 4M --slots 2 --kind "
                      "document\n"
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
    if (*value < '0' || *value > '9') {
      throw std::runtime_error("invalid --slots");
    }
    slots = std::strtoull(value, &end, kDecimalBase);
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
  const std::span<char *> arguments(argv, static_cast<std::size_t>(argc));
  for (std::size_t i = 1; i < arguments.size(); ++i) {
    if (std::strcmp(arguments[i], "--help") == 0) {
      usage(stdout);
      return 1;
    }
    const option_token token{
        arguments[i], i + 1 < arguments.size() ? arguments[i + 1] : nullptr};
    const int effect = apply_option(state, slots, token);
    if (effect == -2) {
      usage(stderr);
      return 2;
    }
    i += static_cast<std::size_t>(effect);
  }
  return 0;
}

void validate_geometry(run &state, std::uint64_t slots) {
  std::uint64_t width = 1;
  if (state.kind == kKindArray) {
    width = kWordBytes;
  } else if (state.kind == kKindRecords) {
    width = kRecordBytes;
  }
  if ((width > 1 && (state.total % width != 0 || state.chunk % width != 0)) ||
      state.chunk == 0 ||
      state.chunk > (UINT64_C(1) << kGiBShift) - kHeaderBytes || slots < 2 ||
      slots > (UINT64_C(1) << kSlotsShift) || (slots & (slots - 1)) != 0) {
    throw std::runtime_error("invalid geometry or object width");
  }
  state.chunk_count =
      state.total / state.chunk + (state.total % state.chunk != 0 ? 1U : 0U);
  if (state.chunk_count == 0 || state.chunk_count > UINT32_MAX) {
    throw std::runtime_error("object needs too many chunks");
  }
  const std::uint64_t slot_size = state.chunk + kHeaderBytes;
  if (slot_size > (UINT64_C(1) << kGiBShift) ||
      slots > kMappingCapBytes / slot_size) {
    throw std::runtime_error("channel geometry exceeds the mapping limit");
  }
}

void make_channel_name(run &state,
                       std::array<char, MPMC_SHM_NAME_MAX + 1> &name) {
  const auto now = std::chrono::system_clock::now().time_since_epoch();
  state.stream_id =
      (static_cast<std::uint64_t>(static_cast<std::uint32_t>(::getpid()))
       << (4U * kBitsPerByte)) ^
      static_cast<std::uint64_t>(
          std::chrono::duration_cast<std::chrono::nanoseconds>(now).count());
  example::copy_text(example::format("mpmc-large-{}-{}",
                                     static_cast<std::int64_t>(::getpid()),
                                     example::hex(state.stream_id)),
                     name);
}

void run_channel(run &state,
                 const std::array<char, MPMC_SHM_NAME_MAX + 1> &name,
                 std::uint64_t slots) {
  example::print(stderr,
                 example::format("06_large_object: channel={}\n", name.data()));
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

    example::print(
        stdout,
        example::format(
            "06_large_object: kind={} bytes={} chunks={} chunk={} slots={} "
            "stream={}\n",
            kind_name(state.kind), state.total, state.chunk_count, state.chunk,
            slots, example::hex(state.stream_id)));
    const mpmc::shm::status removed = mpmc::shm::channel::remove(name.data());
    if (removed != mpmc::shm::status::ok &&
        removed != mpmc::shm::status::not_found) {
      example::print(
          stderr, example::format("warning: remove {} failed\n", name.data()));
    }
  } catch (...) {
    (void)mpmc::shm::channel::remove(name.data());
    throw;
  }
}

} // namespace

auto main(int argc, char **argv) -> int {
  if (!document_conformance()) {
    example::print(stderr, "06_large_object: document conformance failed\n");
    return 1;
  }
  run state;
  state.total = kDefaultTotalBytes;
  state.chunk = kDefaultChunkBytes;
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
    example::print(
        stderr, example::format("06_large_object failed: {}\n", error.what()));
    return 1;
  }
}
