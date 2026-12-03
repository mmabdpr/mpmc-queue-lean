/*
 * Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
 * SPDX-License-Identifier: CPAL-1.0
 *
 * Payload generation and validation for the comparison harness.
 */

#ifndef LARGE_COMPARE_COMMON_PAYLOAD_H
#define LARGE_COMPARE_COMMON_PAYLOAD_H

#include "common/document.h"
#include "common/frame.h"

#include <cstdint>

namespace large_compare {

inline std::uint64_t array_value(std::uint64_t stream_id, std::uint64_t index) {
  return stream_id ^ (index * kValuePrime);
}

// NOLINTBEGIN(bugprone-easily-swappable-parameters): benchmark helper parameters are role-specific; call sites pass named values
inline void record_value(std::uint64_t stream_id, std::uint64_t index,
                         std::uint64_t *key, std::uint64_t *value,
                         std::uint64_t *tag, std::uint64_t *check) {
  *key = index;
  *value = index * kValuePrime;
  *tag = stream_id;
  *check = *key ^ *value;
}
// NOLINTEND(bugprone-easily-swappable-parameters)

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): benchmark helper parameters are role-specific; call sites pass named values
inline bool fill_payload(std::uint16_t kind, std::uint64_t stream_id,
                         std::uint64_t offset, std::uint8_t *data,
                         std::uint64_t len) {
  if (kind == kKindArray) {
    if (len % 8 != 0) {
      return false;
    }
    for (std::uint64_t i = 0; i < len; i += 8) {
      put_u64(data + i, array_value(stream_id, (offset + i) / 8));
    }
    return true;
  }
  if (kind == kKindRecords) {
    if (len % 32 != 0) {
      return false;
    }
    for (std::uint64_t i = 0; i < len; i += 32) {
      std::uint64_t key = 0;
      std::uint64_t value = 0;
      std::uint64_t tag = 0;
      std::uint64_t check = 0;
      record_value(stream_id, (offset + i) / 32, &key, &value, &tag, &check);
      put_u64(data + i + 0, key);
      put_u64(data + i + 8, value);
      put_u64(data + i + 16, tag);
      put_u64(data + i + 24, check);
    }
    return true;
  }
  if (kind == kKindDocument) {
    document_fill_range(stream_id, offset, data, len);
    return true;
  }
  return false;
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): benchmark helper parameters are role-specific; call sites pass named values
inline bool check_payload(std::uint16_t kind, std::uint64_t stream_id,
                          std::uint64_t offset, const std::uint8_t *data,
                          std::uint64_t len) {
  if (kind == kKindArray) {
    if (len % 8 != 0) {
      return false;
    }
    const std::uint64_t base = offset / 8;
    std::uint64_t i = 0;
    std::uint64_t diff = 0;
    for (; i + 32 <= len; i += 32) {
      const std::uint64_t index = base + i / 8;
      diff |= get_u64(data + i + 0) ^ (stream_id ^ (index * kValuePrime));
      diff |= get_u64(data + i + 8) ^ (stream_id ^ ((index + 1) * kValuePrime));
      diff |=
          get_u64(data + i + 16) ^ (stream_id ^ ((index + 2) * kValuePrime));
      diff |=
          get_u64(data + i + 24) ^ (stream_id ^ ((index + 3) * kValuePrime));
    }
    for (; i < len; i += 8) {
      const std::uint64_t index = base + i / 8;
      diff |= get_u64(data + i) ^ (stream_id ^ (index * kValuePrime));
    }
    return diff == 0;
  }
  if (kind == kKindRecords) {
    if (len % 32 != 0) {
      return false;
    }
    for (std::uint64_t i = 0; i < len; i += 32) {
      std::uint64_t key = 0;
      std::uint64_t value = 0;
      std::uint64_t tag = 0;
      std::uint64_t check = 0;
      record_value(stream_id, (offset + i) / 32, &key, &value, &tag, &check);
      if (get_u64(data + i + 0) != key || get_u64(data + i + 8) != value ||
          get_u64(data + i + 16) != tag || get_u64(data + i + 24) != check) {
        return false;
      }
    }
    return true;
  }
  if (kind == kKindDocument) {
    return document_check_range(stream_id, offset, data, len);
  }
  return false;
}

/*
 * Read every payload byte and return a reduction. The caller stores the
 * result, so the compiler cannot delete the touch loop. This is the
 * Transport-track read path; it is not a cryptographic checksum.
 */
inline std::uint64_t touch_payload(const std::uint8_t *data,
                                   std::uint64_t len) {
  std::uint64_t sink = 0;
  std::uint64_t i = 0;
  for (; i + 8 <= len; i += 8) {
    sink ^= get_u64(data + i);
  }
  for (; i < len; ++i) {
    sink ^= static_cast<std::uint64_t>(data[i]) << ((i % 8) * 8);
  }
  return sink;
}

inline std::uint64_t hash_byte(std::uint64_t hash, const std::uint8_t *data,
                               std::uint64_t len) {
  for (std::uint64_t i = 0; i < len; ++i) {
    hash = (hash ^ data[i]) * kHashPrime;
  }
  return hash;
}

inline std::uint64_t hash_whole(const std::uint8_t *data, std::uint64_t len) {
  return hash_update(kHashOffset, data, len);
}

} // namespace large_compare

#endif /* LARGE_COMPARE_COMMON_PAYLOAD_H */
