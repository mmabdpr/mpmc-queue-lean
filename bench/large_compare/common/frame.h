/*
 * Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
 * SPDX-License-Identifier: CPAL-1.0
 *
 * Shared chunk envelope for the large-object comparison harness.
 *
 * The wire format is the same 64-byte application header used by
 * examples/large_object/README.md. It is not part of the mpmc_shm ABI.
 */

#ifndef LARGE_COMPARE_COMMON_FRAME_H // NOLINT(llvm-header-guard): the preferred guard embeds the checkout path
#define LARGE_COMPARE_COMMON_FRAME_H

#include <climits>
#include <cstdint>
#include <cstring>
#include <limits>
#include <span>
#include <string>

namespace large_compare {

inline constexpr std::uint64_t kHeaderBytes = 64;
inline constexpr std::uint64_t kWordBytes = sizeof(std::uint64_t);
inline constexpr int kDefaultNatsPort = 4222;
inline constexpr std::uint64_t kDefaultDeadlineMs = 120000;
inline constexpr std::uint64_t kFrameMagic = UINT64_C(0x4d504d434c415247);
inline constexpr std::uint32_t kFrameVersion = 1;
inline constexpr std::uint16_t kKindArray = 1;
inline constexpr std::uint16_t kKindRecords = 2;
inline constexpr std::uint16_t kKindDocument = 3;
inline constexpr std::uint16_t kFlagLast = 1;
inline constexpr std::uint64_t kHashOffset = UINT64_C(0xcbf29ce484222325);
inline constexpr std::uint64_t kHashPrime = UINT64_C(0x100000001b3);
inline constexpr std::uint64_t kValuePrime = UINT64_C(0x9e3779b97f4a7c15);
inline constexpr std::uint64_t kMaxChunkBytes =
    (UINT64_C(1) << 30U) - kHeaderBytes;
inline constexpr std::uint64_t kMaxChunkCount = UINT64_C(1) << 24U;
inline constexpr std::uint64_t kMaxCreditWindow = 8;
inline constexpr std::uint64_t kFrameVersionOffset = 8;
inline constexpr std::uint64_t kFrameHeaderBytesOffset = 12;
inline constexpr std::uint64_t kFrameStreamIdOffset = 16;
inline constexpr std::uint64_t kFrameTotalBytesOffset = 24;
inline constexpr std::uint64_t kFrameOffsetOffset = 32;
inline constexpr std::uint64_t kFramePayloadBytesOffset = 40;
inline constexpr std::uint64_t kFrameChunkIndexOffset = 44;
inline constexpr std::uint64_t kFrameChunkCountOffset = 48;
inline constexpr std::uint64_t kFrameKindOffset = 52;
inline constexpr std::uint64_t kFrameFlagsOffset = 54;
inline constexpr std::uint64_t kFrameChecksumOffset = 56;

struct frame_header {
  std::uint64_t stream_id = 0;
  std::uint64_t total_bytes = 0;
  std::uint64_t offset = 0;
  std::uint64_t checksum = 0;
  std::uint32_t payload_bytes = 0;
  std::uint32_t chunk_index = 0;
  std::uint32_t chunk_count = 0;
  std::uint16_t kind = kKindDocument;
  std::uint16_t flags = 0;
};

struct geometry {
  std::uint64_t total_bytes = 0;
  std::uint64_t chunk_bytes = 0;
  std::uint64_t chunk_count = 0;
  std::uint16_t kind = kKindDocument;
};

/*
 * The wire format is little-endian. On the supported little-endian hosts the
 * compiler lowers these to single loads/stores; the byte-wise fallback keeps
 * the header portable. Payload buffers are not required to be aligned.
 */
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
inline void put_u32(std::span<std::uint8_t> buffer, std::uint32_t value) {
  std::memcpy(buffer.data(), &value, sizeof(value));
}

inline void put_u64(std::span<std::uint8_t> buffer, std::uint64_t value) {
  std::memcpy(buffer.data(), &value, sizeof(value));
}

inline auto get_u32(std::span<const std::uint8_t> buffer) -> std::uint32_t {
  std::uint32_t value = 0;
  std::memcpy(&value, buffer.data(), sizeof(value));
  return value;
}

inline auto get_u64(std::span<const std::uint8_t> buffer) -> std::uint64_t {
  std::uint64_t value = 0;
  std::memcpy(&value, buffer.data(), sizeof(value));
  return value;
}
#else
inline void put_u32(std::span<std::uint8_t> buffer, std::uint32_t value) {
  buffer[0] = static_cast<std::uint8_t>(value);
  buffer[1] = static_cast<std::uint8_t>(value >> CHAR_BIT);
  buffer[2] = static_cast<std::uint8_t>(value >> (2U * CHAR_BIT));
  buffer[3] = static_cast<std::uint8_t>(value >> (3 * CHAR_BIT));
}

inline void put_u64(std::span<std::uint8_t> buffer, std::uint64_t value) {
  put_u32(buffer, static_cast<std::uint32_t>(value));
  put_u32(
      buffer.subspan(sizeof(std::uint32_t)),
      static_cast<std::uint32_t>(value >> (sizeof(std::uint32_t) * CHAR_BIT)));
}

inline auto get_u32(std::span<const std::uint8_t> buffer) -> std::uint32_t {
  return static_cast<std::uint32_t>(buffer[0]) |
         (static_cast<std::uint32_t>(buffer[1]) << CHAR_BIT) |
         (static_cast<std::uint32_t>(buffer[2]) << (2 * CHAR_BIT)) |
         (static_cast<std::uint32_t>(buffer[3]) << (3 * CHAR_BIT));
}

inline auto get_u64(std::span<const std::uint8_t> buffer) -> std::uint64_t {
  return static_cast<std::uint64_t>(get_u32(buffer)) |
         (static_cast<std::uint64_t>(
              get_u32(buffer.subspan(sizeof(std::uint32_t))))
          << (sizeof(std::uint32_t) * CHAR_BIT));
}
#endif

inline auto hash_update(std::uint64_t hash,
                        std::span<const std::uint8_t> data) -> std::uint64_t {
  std::size_t offset = 0;
  for (; offset + sizeof(std::uint64_t) <= data.size();
       offset += sizeof(std::uint64_t)) {
    hash = (hash ^ get_u64(data.subspan(offset))) * kHashPrime;
  }
  for (; offset < data.size(); ++offset) {
    hash = (hash ^ data[offset]) * kHashPrime;
  }
  return hash;
}

inline auto next_pow2(std::uint64_t value) -> std::uint64_t {
  if (value <= 1) {
    return 1;
  }
  --value;
  value |= value >> 1U;
  value |= value >> 2U;
  value |= value >> 4U;
  value |= value >> CHAR_BIT;
  value |= value >> (2U * CHAR_BIT);
  value |= value >> (sizeof(std::uint32_t) * CHAR_BIT);
  return value + 1;
}

struct chunk_layout {
  std::uint64_t total;
  std::uint64_t chunk;
};

inline auto chunk_payload(const chunk_layout &layout,
                          std::uint64_t index) -> std::uint64_t {
  const std::uint64_t offset = index * layout.chunk;
  if (offset >= layout.total) {
    return 0;
  }
  const std::uint64_t remaining = layout.total - offset;
  return remaining < layout.chunk ? remaining : layout.chunk;
}

inline auto kind_name(std::uint16_t kind) -> const char * {
  switch (kind) {
  case kKindArray:
    return "array";
  case kKindRecords:
    return "records";
  case kKindDocument:
    return "document";
  default:
    return "unknown";
  }
}

inline auto parse_kind(const std::string &text, std::uint16_t &kind) -> bool {
  if (text == "array") {
    kind = kKindArray;
    return true;
  }
  if (text == "records") {
    kind = kKindRecords;
    return true;
  }
  if (text == "document") {
    kind = kKindDocument;
    return true;
  }
  return false;
}

inline auto kind_width(std::uint16_t kind) -> std::uint64_t {
  switch (kind) {
  case kKindArray:
    return sizeof(std::uint64_t);
  case kKindRecords:
    return sizeof(std::uint64_t) * 4;
  case kKindDocument:
    return 1;
  default:
    return 0;
  }
}

inline auto make_geometry(std::uint64_t total_bytes, std::uint64_t chunk_bytes,
                          std::uint16_t kind, geometry &out,
                          std::string &error) -> bool {
  if (kind_width(kind) == 0) {
    error = "unknown payload kind";
    return false;
  }
  if (total_bytes == 0) {
    error = "object size must be positive";
    return false;
  }
  if (chunk_bytes < kHeaderBytes + kind_width(kind) ||
      chunk_bytes > kMaxChunkBytes) {
    error = "chunk size is outside the supported range";
    return false;
  }
  const std::uint64_t width = kind_width(kind);
  if (width > 1 && (total_bytes % width != 0 || chunk_bytes % width != 0)) {
    error = "object and chunk sizes must be multiples of the payload width";
    return false;
  }
  const std::uint64_t count =
      total_bytes / chunk_bytes + (total_bytes % chunk_bytes != 0 ? 1U : 0U);
  if (count == 0 || count > kMaxChunkCount) {
    error = "object needs too many chunks";
    return false;
  }
  out.total_bytes = total_bytes;
  out.chunk_bytes = chunk_bytes;
  out.chunk_count = count;
  out.kind = kind;
  return true;
}

inline auto credit_window(std::uint64_t chunk_count) -> std::uint64_t {
  std::uint64_t window = chunk_count / 4;
  if (window < 2) {
    window = 2;
  }
  if (window > kMaxCreditWindow) {
    window = kMaxCreditWindow;
  }
  if (window > chunk_count) {
    window = chunk_count;
  }
  return window;
}

inline void encode_header(std::span<std::uint8_t> buffer,
                          const frame_header &header) {
  std::memset(buffer.data(), 0, kHeaderBytes);
  put_u64(buffer, kFrameMagic);
  put_u32(buffer.subspan(kFrameVersionOffset), kFrameVersion);
  put_u32(buffer.subspan(kFrameHeaderBytesOffset),
          static_cast<std::uint32_t>(kHeaderBytes));
  put_u64(buffer.subspan(kFrameStreamIdOffset), header.stream_id);
  put_u64(buffer.subspan(kFrameTotalBytesOffset), header.total_bytes);
  put_u64(buffer.subspan(kFrameOffsetOffset), header.offset);
  put_u32(buffer.subspan(kFramePayloadBytesOffset), header.payload_bytes);
  put_u32(buffer.subspan(kFrameChunkIndexOffset), header.chunk_index);
  put_u32(buffer.subspan(kFrameChunkCountOffset), header.chunk_count);
  buffer[kFrameKindOffset] = static_cast<std::uint8_t>(header.kind);
  buffer[kFrameKindOffset + 1] = 0;
  buffer[kFrameFlagsOffset] = static_cast<std::uint8_t>(header.flags);
  buffer[kFrameFlagsOffset + 1] = 0;
  put_u64(buffer.subspan(kFrameChecksumOffset), header.checksum);
}

inline auto decode_header(std::span<const std::uint8_t> buffer,
                          frame_header &header) -> bool {
  if (get_u64(buffer) != kFrameMagic ||
      get_u32(buffer.subspan(kFrameVersionOffset)) != kFrameVersion ||
      get_u32(buffer.subspan(kFrameHeaderBytesOffset)) != kHeaderBytes ||
      buffer[kFrameKindOffset + 1] != 0 || buffer[kFrameFlagsOffset + 1] != 0 ||
      (static_cast<unsigned>(buffer[kFrameFlagsOffset]) &
       ~static_cast<unsigned>(kFlagLast)) != 0) {
    return false;
  }
  header.stream_id = get_u64(buffer.subspan(kFrameStreamIdOffset));
  header.total_bytes = get_u64(buffer.subspan(kFrameTotalBytesOffset));
  header.offset = get_u64(buffer.subspan(kFrameOffsetOffset));
  header.payload_bytes = get_u32(buffer.subspan(kFramePayloadBytesOffset));
  header.chunk_index = get_u32(buffer.subspan(kFrameChunkIndexOffset));
  header.chunk_count = get_u32(buffer.subspan(kFrameChunkCountOffset));
  header.kind = static_cast<std::uint16_t>(buffer[kFrameKindOffset]);
  header.flags = buffer[kFrameFlagsOffset];
  header.checksum = get_u64(buffer.subspan(kFrameChecksumOffset));
  return true;
}

/*
 * Validate every geometry field against the out-of-band descriptor. The
 * header does not carry the chunk capacity, so it must be supplied.
 */
inline auto validate_header(const frame_header &header, const geometry &geo,
                            std::uint64_t stream_id) -> bool {
  if (header.stream_id != stream_id || header.total_bytes != geo.total_bytes ||
      header.chunk_count != geo.chunk_count || header.kind != geo.kind) {
    return false;
  }
  if (header.chunk_index >= geo.chunk_count) {
    return false;
  }
  const std::uint64_t offset =
      static_cast<std::uint64_t>(header.chunk_index) * geo.chunk_bytes;
  if (header.offset != offset || offset >= geo.total_bytes) {
    return false;
  }
  const std::uint64_t expected =
      chunk_payload({geo.total_bytes, geo.chunk_bytes}, header.chunk_index);
  if (header.payload_bytes != expected) {
    return false;
  }
  const bool last = header.chunk_index + 1 == geo.chunk_count;
  const bool flag = (header.flags & kFlagLast) != 0;
  return flag == last && (static_cast<unsigned>(header.flags) &
                          ~static_cast<unsigned>(kFlagLast)) == 0;
}

} // namespace large_compare

#endif // LARGE_COMPARE_COMMON_FRAME_H
