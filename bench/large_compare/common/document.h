/*
 * Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
 * SPDX-License-Identifier: CPAL-1.0
 *
 * `document` payload kind: a fixed-layout synthetic structured document.
 *
 * The object is the first total_bytes bytes of an infinite stream of 4096-byte
 * little-endian documents. Every byte is a pure function of the stream id and
 * the document index. The format is specified in
 * examples/large_object/README.md and checked against a cross-language golden
 * digest by the harness and every example.
 */

#ifndef LARGE_COMPARE_COMMON_DOCUMENT_H
#define LARGE_COMPARE_COMMON_DOCUMENT_H

#include "common/frame.h"

#include <algorithm>
#include <cstdint>
#include <cstring>

namespace large_compare {

inline constexpr std::uint64_t kDocumentBytes = 4096;
inline constexpr std::uint64_t kDocumentMagic = UINT64_C(0x31434f44434d504d);
inline constexpr std::uint32_t kDocumentFieldMask = 0x1f;
inline constexpr std::uint64_t kDocumentStringOffset = 64;
inline constexpr std::uint64_t kDocumentStringBytes = 256;
inline constexpr std::uint64_t kDocumentMapOffset = 320;
inline constexpr std::uint64_t kDocumentMapEntries = 32;
inline constexpr std::uint64_t kDocumentTreeOffset = 832;
inline constexpr std::uint64_t kDocumentTreeNodes = 32;
inline constexpr std::uint64_t kDocumentGraphOffset = 1600;
inline constexpr std::uint64_t kDocumentGraphEdges = 64;
inline constexpr std::uint64_t kDocumentBlobOffset = 3136;
inline constexpr std::uint64_t kDocumentBlobBytes = 960;

/*
 * Generate one full document. All arithmetic is unsigned 64-bit and wraps
 * modulo 2^64; every remainder is taken after the wrap. Unused entries and
 * padding are zero.
 */
#if defined(__GNUC__) || defined(__clang__)
__attribute__((always_inline))
#endif
inline void
document_fill(std::uint64_t stream_id, std::uint64_t record_index,
              std::uint8_t *out) {
  const std::uint64_t string_len = 32 + record_index % 193;
  const std::uint64_t map_count = 8 + record_index % 25;
  const std::uint64_t tree_nodes = UINT64_C(8) << (record_index % 3);
  const std::uint64_t graph_edges = 16 + record_index % 49;

  /* Zero only the unused tails. Every other byte is written by a field below,
   * so a full-record memset would write the whole record twice. */
  std::memset(out + kDocumentStringOffset + string_len, 0,
              kDocumentStringBytes - string_len);
  std::memset(out + kDocumentMapOffset + map_count * 16, 0,
              (kDocumentTreeOffset - kDocumentMapOffset) - map_count * 16);
  std::memset(out + kDocumentTreeOffset + tree_nodes * 24, 0,
              (kDocumentGraphOffset - kDocumentTreeOffset) - tree_nodes * 24);
  std::memset(out + kDocumentGraphOffset + graph_edges * 24, 0,
              (kDocumentBlobOffset - kDocumentGraphOffset) - graph_edges * 24);

  put_u64(out + 0, kDocumentMagic);
  put_u64(out + 8, record_index);
  put_u64(out + 16, stream_id);
  put_u32(out + 24, static_cast<std::uint32_t>(kDocumentBytes));
  put_u32(out + 28, kDocumentFieldMask);
  put_u32(out + 32, static_cast<std::uint32_t>(string_len));
  put_u32(out + 36, static_cast<std::uint32_t>(map_count));
  put_u32(out + 40, static_cast<std::uint32_t>(tree_nodes));
  put_u32(out + 44, static_cast<std::uint32_t>(graph_edges));
  put_u32(out + 48, 1);
  put_u32(out + 52, 0);
  put_u64(out + 56, 0);

  for (std::uint64_t j = 0; j < string_len; ++j) {
    const std::uint64_t byte = (stream_id >> ((j % 8) * 8)) & 0xffU;
    const std::uint64_t value = (record_index * 37 + j * 11 + byte) % 95;
    out[kDocumentStringOffset + j] = static_cast<std::uint8_t>(0x20 + value);
  }

  for (std::uint64_t k = 0; k < map_count; ++k) {
    const std::uint64_t key = (record_index * kValuePrime) ^ (k * kHashPrime);
    const std::uint64_t value = key ^ (stream_id + k);
    put_u64(out + kDocumentMapOffset + k * 16, key);
    put_u64(out + kDocumentMapOffset + k * 16 + 8, value);
  }

  for (std::uint64_t n = 0; n < tree_nodes; ++n) {
    const std::uint64_t parent = n == 0 ? UINT64_MAX : (n - 1) / 2;
    const std::uint64_t value = record_index * kValuePrime + n;
    std::uint64_t child_mask = 0;
    if (2 * n + 1 < tree_nodes) {
      child_mask |= 1U;
    }
    if (2 * n + 2 < tree_nodes) {
      child_mask |= 2U;
    }
    put_u64(out + kDocumentTreeOffset + n * 24, parent);
    put_u64(out + kDocumentTreeOffset + n * 24 + 8, value);
    put_u64(out + kDocumentTreeOffset + n * 24 + 16, child_mask);
  }

  const std::uint64_t mask = tree_nodes - 1;
  for (std::uint64_t e = 0; e < graph_edges; ++e) {
    const std::uint64_t source = (record_index + e * 7) & mask;
    const std::uint64_t target = (record_index + e * 13 + 1) & mask;
    const std::uint64_t weight = stream_id ^ (record_index * kValuePrime) ^ e;
    put_u64(out + kDocumentGraphOffset + e * 24, source);
    put_u64(out + kDocumentGraphOffset + e * 24 + 8, target);
    put_u64(out + kDocumentGraphOffset + e * 24 + 16, weight);
  }

  for (std::uint64_t i = 0; i < kDocumentBlobBytes; ++i) {
    out[kDocumentBlobOffset + i] =
        static_cast<std::uint8_t>(0x5a + record_index * 31 + i * 17);
  }
}

/*
 * Fill `len` bytes at a global object offset. A chunk may start or end in the
 * middle of a document; one document of scratch covers the boundary.
 */
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): benchmark helper parameters are role-specific; call sites pass named values
inline void document_fill_range(std::uint64_t stream_id, std::uint64_t offset,
                                std::uint8_t *out, std::uint64_t len) {
  std::uint8_t scratch[kDocumentBytes];
  std::uint64_t done = 0;
  while (done < len) {
    const std::uint64_t global = offset + done;
    const std::uint64_t record_index = global / kDocumentBytes;
    const std::uint64_t within = global % kDocumentBytes;
    const std::uint64_t take = std::min(len - done, kDocumentBytes - within);
    if (within == 0 && take == kDocumentBytes) {
      document_fill(stream_id, record_index, out + done);
    } else {
      document_fill(stream_id, record_index, scratch);
      std::memcpy(out + done, scratch + within, static_cast<std::size_t>(take));
    }
    done += take;
  }
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): benchmark helper parameters are role-specific; call sites pass named values
inline bool document_check_range(std::uint64_t stream_id, std::uint64_t offset,
                                 const std::uint8_t *data, std::uint64_t len) {
  std::uint8_t scratch[kDocumentBytes];
  std::uint64_t done = 0;
  while (done < len) {
    const std::uint64_t global = offset + done;
    const std::uint64_t record_index = global / kDocumentBytes;
    const std::uint64_t within = global % kDocumentBytes;
    const std::uint64_t take = std::min(len - done, kDocumentBytes - within);
    document_fill(stream_id, record_index, scratch);
    if (within == 0 && take == kDocumentBytes) {
      if (std::memcmp(scratch, data + done, kDocumentBytes) != 0) {
        return false;
      }
    } else if (std::memcmp(scratch + within, data + done,
                           static_cast<std::size_t>(take)) != 0) {
      return false;
    }
    done += take;
  }
  return true;
}

} // namespace large_compare

#endif /* LARGE_COMPARE_COMMON_DOCUMENT_H */
