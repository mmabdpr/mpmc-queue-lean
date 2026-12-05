/*
 * Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
 * SPDX-License-Identifier: CPAL-1.0
 *
 * Payload generation and validation for the comparison harness.
 */

#ifndef LARGE_COMPARE_COMMON_PAYLOAD_H // NOLINT(llvm-header-guard): the preferred guard embeds the checkout path
#define LARGE_COMPARE_COMMON_PAYLOAD_H

#include "common/document.h"
#include "common/frame.h"

#include <climits>
#include <cstddef>
#include <cstdint>
#include <span>

namespace large_compare {

inline auto array_value(std::uint64_t stream_id,
                        std::uint64_t index) -> std::uint64_t {
  return stream_id ^ (index * kValuePrime);
}

struct payload_position {
  std::uint64_t stream_id;
  std::uint64_t offset;
};

struct record_position {
  std::uint64_t stream_id;
  std::uint64_t index;
};

struct record_fields {
  std::uint64_t key;
  std::uint64_t value;
  std::uint64_t tag;
  std::uint64_t check;
};

inline auto record_value(const record_position &position) -> record_fields {
  record_fields fields{};
  fields.key = position.index;
  fields.value = position.index * kValuePrime;
  fields.tag = position.stream_id;
  fields.check = fields.key ^ fields.value;
  return fields;
}

inline auto fill_payload(std::uint16_t kind, const payload_position &position,
                         std::span<std::uint8_t> data) -> bool {
  const std::uint64_t len = data.size();
  if (kind == kKindArray) {
    if (len % sizeof(std::uint64_t) != 0) {
      return false;
    }
    for (std::uint64_t i = 0; i < len; i += sizeof(std::uint64_t)) {
      put_u64(data.subspan(i),
              array_value(position.stream_id,
                          (position.offset + i) / sizeof(std::uint64_t)));
    }
    return true;
  }
  if (kind == kKindRecords) {
    if (len % sizeof(record_fields) != 0) {
      return false;
    }
    for (std::uint64_t i = 0; i < len; i += sizeof(record_fields)) {
      const record_fields fields = record_value(
          {position.stream_id, (position.offset + i) / sizeof(record_fields)});
      put_u64(data.subspan(i + offsetof(record_fields, key)), fields.key);
      put_u64(data.subspan(i + offsetof(record_fields, value)), fields.value);
      put_u64(data.subspan(i + offsetof(record_fields, tag)), fields.tag);
      put_u64(data.subspan(i + offsetof(record_fields, check)), fields.check);
    }
    return true;
  }
  if (kind == kKindDocument) {
    document_fill_range({position.stream_id, position.offset, len}, data);
    return true;
  }
  return false;
}

inline auto check_payload(std::uint16_t kind, const payload_position &position,
                          std::span<const std::uint8_t> data) -> bool {
  const std::uint64_t len = data.size();
  if (kind == kKindArray) {
    if (len % sizeof(std::uint64_t) != 0) {
      return false;
    }
    const std::uint64_t base = position.offset / sizeof(std::uint64_t);
    std::uint64_t offset = 0;
    std::uint64_t diff = 0;
    for (; offset + sizeof(record_fields) <= len;
         offset += sizeof(record_fields)) {
      const std::uint64_t index = base + offset / sizeof(std::uint64_t);
      diff |= get_u64(data.subspan(offset)) ^
              (position.stream_id ^ (index * kValuePrime));
      diff |= get_u64(data.subspan(offset + sizeof(std::uint64_t))) ^
              (position.stream_id ^ ((index + 1) * kValuePrime));
      diff |= get_u64(data.subspan(offset + 2 * sizeof(std::uint64_t))) ^
              (position.stream_id ^ ((index + 2) * kValuePrime));
      diff |= get_u64(data.subspan(offset + 3 * sizeof(std::uint64_t))) ^
              (position.stream_id ^ ((index + 3) * kValuePrime));
    }
    for (; offset < len; offset += sizeof(std::uint64_t)) {
      const std::uint64_t index = base + offset / sizeof(std::uint64_t);
      diff |= get_u64(data.subspan(offset)) ^
              (position.stream_id ^ (index * kValuePrime));
    }
    return diff == 0;
  }
  if (kind == kKindRecords) {
    if (len % sizeof(record_fields) != 0) {
      return false;
    }
    for (std::uint64_t i = 0; i < len; i += sizeof(record_fields)) {
      const record_fields fields = record_value(
          {position.stream_id, (position.offset + i) / sizeof(record_fields)});
      if (get_u64(data.subspan(i + offsetof(record_fields, key))) !=
              fields.key ||
          get_u64(data.subspan(i + offsetof(record_fields, value))) !=
              fields.value ||
          get_u64(data.subspan(i + offsetof(record_fields, tag))) !=
              fields.tag ||
          get_u64(data.subspan(i + offsetof(record_fields, check))) !=
              fields.check) {
        return false;
      }
    }
    return true;
  }
  if (kind == kKindDocument) {
    return document_check_range({position.stream_id, position.offset, len},
                                data);
  }
  return false;
}

/*
 * Read every payload byte and return a reduction. The caller stores the
 * result, so the compiler cannot delete the touch loop. This is the
 * Transport-track read path; it is not a cryptographic checksum.
 */
inline auto touch_payload(std::span<const std::uint8_t> data) -> std::uint64_t {
  std::uint64_t sink = 0;
  std::uint64_t index = 0;
  for (; index + sizeof(std::uint64_t) <= data.size();
       index += sizeof(std::uint64_t)) {
    sink ^= get_u64(data.subspan(index));
  }
  for (; index < data.size(); ++index) {
    sink ^= static_cast<std::uint64_t>(data[index])
            << ((index % sizeof(std::uint64_t)) * CHAR_BIT);
  }
  return sink;
}

inline auto hash_byte(std::uint64_t hash,
                      std::span<const std::uint8_t> data) -> std::uint64_t {
  for (const std::uint8_t byte : data) {
    hash = (hash ^ byte) * kHashPrime;
  }
  return hash;
}

inline auto hash_whole(std::span<const std::uint8_t> data) -> std::uint64_t {
  return hash_update(kHashOffset, data);
}

} // namespace large_compare

#endif // LARGE_COMPARE_COMMON_PAYLOAD_H
