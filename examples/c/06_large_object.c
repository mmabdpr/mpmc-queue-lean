// Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
// SPDX-License-Identifier: CPAL-1.0
//
// Scenario: stream a 4 GiB or 8 GiB logical object through a shared-memory
// channel without holding the object in memory.
//
// A dedicated one-producer/one-consumer channel carries a sequence of
// 64-byte headers plus payload chunks. The producer generates each chunk in
// place and the consumer verifies it and discards it, so the working set is
// bounded by the channel mapping.
//
// Usage:
//   bazel run -c opt //examples/c:06_large_object -- \
//     --bytes 64M --chunk 4M --slots 8 --kind records
//
// The default is deliberately small for CI. Pass 4G or 8G explicitly for a
// production-sized transfer. The wire format is documented in
// examples/large_object/README.md.
//

#include "mpmc/shm.h"

#include <errno.h>
#include <inttypes.h>
#include <pthread.h>
#include <sched.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

enum { HEADER_BYTES = 64U };
#define MAGIC UINT64_C(0x4d504d434c415247)
enum { VERSION = 1U, KIND_ARRAY = 1U, KIND_RECORDS = 2U, KIND_DOCUMENT = 3U };
// NOLINTNEXTLINE(modernize-macro-to-enum, cppcoreguidelines-macro-to-enum): the flag is used in bitwise expressions and keeps its unsigned type; a C enum constant is int
#define FLAG_LAST 1U
#define HASH_OFFSET UINT64_C(0xcbf29ce484222325)
#define HASH_PRIME UINT64_C(0x100000001b3)
#define VALUE_PRIME UINT64_C(0x9e3779b97f4a7c15)
enum { WAIT_MS = 120000U, DOC_BYTES = 4096U };
#define DOC_MAGIC UINT64_C(0x31434f44434d504d)
#define DOC_HASH_OFFSET UINT64_C(0x84222325cbf29ce4)

enum {
  BYTES_PER_U32 = 4,
  BYTES_PER_U64 = 8,
  BITS_PER_BYTE = 8,
  BITS_PER_U32 = 32,
  MS_PER_SECOND = 1000,
  NS_PER_MS = 1000000,
  ERROR_BYTES = 256,
  DECIMAL_BASE = 10,
  KIB_SHIFT = 10,
  MIB_SHIFT = 20,
  GIB_SHIFT = 30,
  DEFAULT_SLOTS = 2,
  MIN_SLOTS = 2,
  ARRAY_WIDTH_BYTES = 8,
  RECORD_WIDTH_BYTES = 32,
  DOC_FIELD_MASK = 0x1f,
  DOC_BYTE_MASK = 0xff,
  DOC_PRINTABLE_BASE = 0x20,
  DOC_PRINTABLE_RANGE = 95,
  DOC_STRING_MIN_BYTES = 32,
  DOC_STRING_RANGE = 193,
  DOC_MAP_MIN = 8,
  DOC_MAP_RANGE = 25,
  DOC_GRAPH_MIN = 16,
  DOC_GRAPH_RANGE = 49,
  DOC_RECORD_OFFSET = 8,
  DOC_STREAM_OFFSET = 16,
  DOC_TOTAL_BYTES_OFFSET = 24,
  DOC_FIELD_MASK_OFFSET = 28,
  DOC_STRING_LENGTH_OFFSET = 32,
  DOC_MAP_COUNT_OFFSET = 36,
  DOC_TREE_COUNT_OFFSET = 40,
  DOC_GRAPH_COUNT_OFFSET = 44,
  DOC_FORMAT_VERSION_OFFSET = 48,
  DOC_RESERVED_OFFSET = 52,
  DOC_RESERVED64_OFFSET = 56,
  HDR_VERSION_OFFSET = 8,
  HDR_HEADER_BYTES_OFFSET = 12,
  HDR_STREAM_OFFSET = 16,
  HDR_TOTAL_OFFSET = 24,
  HDR_OFFSET_OFFSET = 32,
  HDR_PAYLOAD_OFFSET = 40,
  HDR_INDEX_OFFSET = 44,
  HDR_CHUNK_COUNT_OFFSET = 48,
  HDR_KIND_OFFSET = 52,
  HDR_RESERVED_KIND_OFFSET = 53,
  HDR_LAST_OFFSET = 54,
  HDR_RESERVED_LAST_OFFSET = 55,
  HDR_CHECKSUM_OFFSET = 56,
  DOC_STRING_BASE = 64,
  DOC_MAP_BASE = 320,
  DOC_MAP_ENTRY_BYTES = 16,
  DOC_TREE_BASE = 832,
  DOC_TREE_ENTRY_BYTES = 24,
  DOC_GRAPH_BASE = 1600,
  DOC_GRAPH_ENTRY_BYTES = 24,
  DOC_PADDING_BASE = 3136,
  DOC_PADDING_BYTES = 960,
  DOC_STRING_SEED = 37,
  DOC_STRING_STEP = 11,
  DOC_PADDING_SEED = 0x5a,
  DOC_PADDING_RECORD_STEP = 31,
  DOC_PADDING_INDEX_STEP = 17,
  DOC_GRAPH_KEY_STEP = 7,
  DOC_GRAPH_VALUE_STEP = 13,
  DOC_EDGE_VALUE_OFFSET = 1,
  HASH_CHUNK_BYTES = 8,
  HASH_SPLIT_BYTES = 13,
  CONFORMANCE_RANGE_BYTES = 1000,
  CONFORMANCE_SLICE_BYTES = 5000,
  CONFORMANCE_SHORT_BYTES = 32,
  STREAM_ID_SHIFT = 32,
  NS_SHIFT = 17,
};

typedef struct run {
  mpmc_shm *channel;
  uint64_t total;
  uint64_t chunk;
  uint64_t chunk_count;
  uint64_t stream_id;
  unsigned kind;
  atomic_int failed;
  char error[ERROR_BYTES];
} run_state;

typedef struct document_range {
  uint64_t stream_id;
  uint64_t offset;
  size_t length;
} document_range;

typedef struct header_fields {
  uint64_t offset;
  uint64_t payload;
  uint32_t index;
  int last;
  uint64_t checksum;
} header_fields;

static uint64_t monotonic_ms(void) {
  struct timespec wait_time;
  // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <time.h> to CLOCK_MONOTONIC
  if (clock_gettime(CLOCK_MONOTONIC, &wait_time) != 0) {
    return 0;
  }
  return (uint64_t)wait_time.tv_sec * MS_PER_SECOND +
         (uint64_t)wait_time.tv_nsec / NS_PER_MS;
}

__attribute__((format(printf, 2, 3))) static void
set_error(run_state *state, const char *format, ...) {
  if (atomic_exchange(&state->failed, 1) != 0) {
    return;
  }
  // NOLINTNEXTLINE(cppcoreguidelines-init-variables): va_start initializes the list; C has no portable initializer for va_list
  va_list args;
  va_start(args, format);
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
  int written = vsnprintf(state->error, sizeof(state->error), format, args);
  va_end(args);
  if (written < 0 || (size_t)written >= sizeof(state->error)) {
    static const char truncated[] = "error text truncated";
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
    memcpy(state->error, truncated, sizeof(truncated));
  }
}

static void put_u32(uint8_t *buffer, uint32_t value) {
  buffer[0] = (uint8_t)value;
  buffer[1] = (uint8_t)(value >> (unsigned)BITS_PER_BYTE);
  buffer[2] = (uint8_t)(value >> (2U * (unsigned)BITS_PER_BYTE));
  buffer[3] = (uint8_t)(value >> (3U * (unsigned)BITS_PER_BYTE));
}

static void put_u64(uint8_t *buffer, uint64_t value) {
  put_u32(buffer, (uint32_t)value);
  put_u32(buffer + BYTES_PER_U32, (uint32_t)(value >> (unsigned)BITS_PER_U32));
}

static uint32_t get_u32(const uint8_t *buffer) {
  return (uint32_t)buffer[0] |
         ((uint32_t)buffer[1] << (unsigned)BITS_PER_BYTE) |
         ((uint32_t)buffer[2] << (2U * (unsigned)BITS_PER_BYTE)) |
         ((uint32_t)buffer[3] << (3U * (unsigned)BITS_PER_BYTE));
}

static uint64_t get_u64(const uint8_t *buffer) {
  return (uint64_t)get_u32(buffer) |
         ((uint64_t)get_u32(buffer + BYTES_PER_U32) << (unsigned)BITS_PER_U32);
}

static uint64_t hash_update(uint64_t hash, const uint8_t *data, size_t len) {
  size_t index = 0;
  for (; index + HASH_CHUNK_BYTES <= len; index += HASH_CHUNK_BYTES) {
    hash = (hash ^ get_u64(data + index)) * HASH_PRIME;
  }
  for (; index < len; ++index) {
    hash = (hash ^ data[index]) * HASH_PRIME;
  }
  return hash;
}

static uint64_t hash_byte(uint64_t hash, const uint8_t *data, size_t len) {
  for (size_t i = 0; i < len; ++i) {
    hash = (hash ^ data[i]) * HASH_PRIME;
  }
  return hash;
}

/*
 * The `document` kind is a stream of fixed 4096-byte little-endian synthetic
 * documents. See examples/large_object/README.md for the byte layout.
 */
static void document_fill(uint64_t stream_id, uint64_t record, uint8_t *out) {
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
  memset(out, 0, DOC_BYTES);
  const uint64_t string_len = DOC_STRING_MIN_BYTES + record % DOC_STRING_RANGE;
  const uint64_t map_count = DOC_MAP_MIN + record % DOC_MAP_RANGE;
  const uint64_t tree_nodes = UINT64_C(8) << (record % 3);
  const uint64_t graph_edges = DOC_GRAPH_MIN + record % DOC_GRAPH_RANGE;
  put_u64(out + 0, DOC_MAGIC);
  put_u64(out + DOC_RECORD_OFFSET, record);
  put_u64(out + DOC_STREAM_OFFSET, stream_id);
  put_u32(out + DOC_TOTAL_BYTES_OFFSET, DOC_BYTES);
  put_u32(out + DOC_FIELD_MASK_OFFSET, DOC_FIELD_MASK);
  put_u32(out + DOC_STRING_LENGTH_OFFSET, (uint32_t)string_len);
  put_u32(out + DOC_MAP_COUNT_OFFSET, (uint32_t)map_count);
  put_u32(out + DOC_TREE_COUNT_OFFSET, (uint32_t)tree_nodes);
  put_u32(out + DOC_GRAPH_COUNT_OFFSET, (uint32_t)graph_edges);
  put_u32(out + DOC_FORMAT_VERSION_OFFSET, VERSION);
  put_u32(out + DOC_RESERVED_OFFSET, 0);
  put_u64(out + DOC_RESERVED64_OFFSET, 0);
  for (uint64_t j = 0; j < string_len; ++j) {
    uint64_t byte =
        (stream_id >> ((j % BYTES_PER_U64) * (unsigned)BITS_PER_BYTE)) &
        (uint64_t)DOC_BYTE_MASK;
    out[DOC_STRING_BASE + j] =
        (uint8_t)(DOC_PRINTABLE_BASE +
                  (record * DOC_STRING_SEED + j * DOC_STRING_STEP + byte) %
                      DOC_PRINTABLE_RANGE);
  }
  for (uint64_t k = 0; k < map_count; ++k) {
    uint64_t key = (record * VALUE_PRIME) ^ (k * HASH_PRIME);
    put_u64(out + DOC_MAP_BASE + k * DOC_MAP_ENTRY_BYTES, key);
    put_u64(out + DOC_MAP_BASE + k * DOC_MAP_ENTRY_BYTES + BYTES_PER_U64,
            key ^ (stream_id + k));
  }
  for (uint64_t node_index = 0; node_index < tree_nodes; ++node_index) {
    uint64_t parent = node_index == 0 ? UINT64_MAX : (node_index - 1) / 2;
    uint64_t value = record * VALUE_PRIME + node_index;
    uint64_t child_mask = 0;
    if (2 * node_index + 1 < tree_nodes) {
      child_mask |= 1U;
    }
    if (2 * node_index + 2 < tree_nodes) {
      child_mask |= 2U;
    }
    put_u64(out + DOC_TREE_BASE + node_index * DOC_TREE_ENTRY_BYTES, parent);
    put_u64(out + DOC_TREE_BASE + node_index * DOC_TREE_ENTRY_BYTES +
                BYTES_PER_U64,
            value);
    put_u64(out + DOC_TREE_BASE + node_index * DOC_TREE_ENTRY_BYTES +
                2U * (uint64_t)BYTES_PER_U64,
            child_mask);
  }
  const uint64_t mask = tree_nodes - 1;
  for (uint64_t edge_index = 0; edge_index < graph_edges; ++edge_index) {
    put_u64(out + DOC_GRAPH_BASE + edge_index * DOC_GRAPH_ENTRY_BYTES,
            (record + edge_index * DOC_GRAPH_KEY_STEP) & mask);
    put_u64(
        out + DOC_GRAPH_BASE + edge_index * DOC_GRAPH_ENTRY_BYTES +
            BYTES_PER_U64,
        (record + edge_index * DOC_GRAPH_VALUE_STEP + DOC_EDGE_VALUE_OFFSET) &
            mask);
    put_u64(out + DOC_GRAPH_BASE + edge_index * DOC_GRAPH_ENTRY_BYTES +
                2U * (uint64_t)BYTES_PER_U64,
            stream_id ^ (record * VALUE_PRIME) ^ edge_index);
  }
  for (uint64_t i = 0; i < DOC_PADDING_BYTES; ++i) {
    out[DOC_PADDING_BASE + i] =
        (uint8_t)(DOC_PADDING_SEED + record * DOC_PADDING_RECORD_STEP +
                  i * DOC_PADDING_INDEX_STEP);
  }
}

static void document_fill_range(document_range range, uint8_t *out) {
  uint8_t scratch[DOC_BYTES];
  size_t done = 0;
  while (done < range.length) {
    uint64_t global = range.offset + done;
    uint64_t record = global / DOC_BYTES;
    size_t within = (size_t)(global % DOC_BYTES);
    size_t take = range.length - done < DOC_BYTES - within ? range.length - done
                                                           : DOC_BYTES - within;
    document_fill(range.stream_id, record, scratch);
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
    memcpy(out + done, scratch + within, take);
    done += take;
  }
}

static int document_check_range(document_range range, const uint8_t *data) {
  uint8_t scratch[DOC_BYTES];
  size_t done = 0;
  while (done < range.length) {
    uint64_t global = range.offset + done;
    uint64_t record = global / DOC_BYTES;
    size_t within = (size_t)(global % DOC_BYTES);
    size_t take = range.length - done < DOC_BYTES - within ? range.length - done
                                                           : DOC_BYTES - within;
    document_fill(range.stream_id, record, scratch);
    if (memcmp(scratch + within, data + done, take) != 0) {
      return 0;
    }
    done += take;
  }
  return 1;
}

static int document_conformance(void) {
  static const struct {
    uint64_t stream;
    uint64_t record;
    uint64_t begin;
    size_t len;
    uint64_t offset;
    int global;
  } cases[] = {
      {UINT64_C(0x0123456789abcdef), 0, 0, DOC_BYTES, 0, 0},
      {UINT64_C(0x0123456789abcdef), 1, 0, DOC_BYTES, 0, 0},
      {UINT64_C(0x0123456789abcdef), 2, 0, DOC_BYTES, 0, 0},
      {UINT64_C(0x0123456789abcdef), (UINT64_C(1) << 32U) + 3, 0, DOC_BYTES, 0,
       0},
      {UINT64_C(0xfedcba9876543210), UINT64_MAX, 0, DOC_BYTES, 0, 0},
      {UINT64_C(0x0123456789abcdef), 709274, 0, DOC_BYTES, 0, 0},
      {UINT64_C(0xfffffffffffffffd), 0, 0, DOC_BYTES, 0, 0},
      {UINT64_C(0x0123456789abcdef), 1, CONFORMANCE_RANGE_BYTES,
       CONFORMANCE_RANGE_BYTES, 0, 0},
      {UINT64_C(0x0123456789abcdef), 2, 0, CONFORMANCE_SHORT_BYTES, 0, 0},
      {UINT64_C(0xfedcba9876543210), 3, 0, HASH_SPLIT_BYTES, 0, 0},
      {UINT64_C(0x0123456789abcdef), 0, 0, CONFORMANCE_SLICE_BYTES,
       UINT64_C(4294996091), 1},
  };
  uint8_t record[DOC_BYTES];
  uint8_t slice[CONFORMANCE_SLICE_BYTES];
  uint64_t wire = HASH_OFFSET;
  uint64_t byte = DOC_HASH_OFFSET;
  for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
    const uint8_t *data = NULL;
    if (cases[i].global) {
      document_fill_range((document_range){.stream_id = cases[i].stream,
                                           .offset = cases[i].offset,
                                           .length = cases[i].len},
                          slice);
      data = slice;
    } else {
      document_fill(cases[i].stream, cases[i].record, record);
      data = record + cases[i].begin;
    }
    wire = hash_update(wire, data, cases[i].len);
    byte = hash_byte(byte, data, cases[i].len);
  }
  uint8_t first[DOC_BYTES];
  document_fill(UINT64_C(0x0123456789abcdef), 0, first);
  uint64_t chunked = hash_update(HASH_OFFSET, first, HASH_SPLIT_BYTES);
  chunked = hash_update(chunked, first + HASH_SPLIT_BYTES,
                        DOC_BYTES - HASH_SPLIT_BYTES);
  uint8_t range[CONFORMANCE_RANGE_BYTES];
  document_fill_range(
      (document_range){.stream_id = UINT64_C(0x0123456789abcdef),
                       .offset = DOC_BYTES + CONFORMANCE_RANGE_BYTES,
                       .length = sizeof(range)},
      range);
  if (chunked != UINT64_C(0x327cc9a6152af18d) ||
      !document_check_range(
          (document_range){.stream_id = UINT64_C(0x0123456789abcdef),
                           .offset = DOC_BYTES + CONFORMANCE_RANGE_BYTES,
                           .length = sizeof(range)},
          range)) {
    (void)fputs("document range or chunked-hash conformance failed\n", stderr);
    return 0;
  }
  range[0] ^= 1U;
  if (document_check_range(
          (document_range){.stream_id = UINT64_C(0x0123456789abcdef),
                           .offset = DOC_BYTES + CONFORMANCE_RANGE_BYTES,
                           .length = sizeof(range)},
          range)) {
    (void)fputs("document corruption was accepted\n", stderr);
    return 0;
  }
  if (wire != UINT64_C(0x34f3b4e52e57f20b) ||
      byte != UINT64_C(0x238fb2d77ea8c547)) {
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): writes one fixed-format diagnostic to a stdio stream, not a caller buffer; Annex-K fprintf_s is unavailable on Linux and macOS
    (void)fprintf(stderr,
                  "document conformance failed: wire=%016" PRIx64
                  " byte=%016" PRIx64 "\n",
                  wire, byte);
    return 0;
  }
  return 1;
}

static void write_header(uint8_t *buffer, const run_state *state,
                         header_fields fields) {
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
  memset(buffer, 0, HEADER_BYTES);
  put_u64(buffer + 0, MAGIC);
  put_u32(buffer + HDR_VERSION_OFFSET, VERSION);
  put_u32(buffer + HDR_HEADER_BYTES_OFFSET, HEADER_BYTES);
  put_u64(buffer + HDR_STREAM_OFFSET, state->stream_id);
  put_u64(buffer + HDR_TOTAL_OFFSET, state->total);
  put_u64(buffer + HDR_OFFSET_OFFSET, fields.offset);
  put_u32(buffer + HDR_PAYLOAD_OFFSET, (uint32_t)fields.payload);
  put_u32(buffer + HDR_INDEX_OFFSET, fields.index);
  put_u32(buffer + HDR_CHUNK_COUNT_OFFSET, (uint32_t)state->chunk_count);
  buffer[HDR_KIND_OFFSET] = (uint8_t)state->kind;
  buffer[HDR_RESERVED_KIND_OFFSET] = 0;
  buffer[HDR_LAST_OFFSET] = (uint8_t)(fields.last ? FLAG_LAST : 0);
  buffer[HDR_RESERVED_LAST_OFFSET] = 0;
  put_u64(buffer + HDR_CHECKSUM_OFFSET, fields.checksum);
}

static int read_header(const uint8_t *buffer, const run_state *state,
                       uint64_t *offset, uint64_t *payload, uint32_t *index,
                       int *last, uint64_t *checksum) {
  if (get_u64(buffer + 0) != MAGIC ||
      get_u32(buffer + HDR_VERSION_OFFSET) != VERSION ||
      get_u32(buffer + HDR_HEADER_BYTES_OFFSET) != HEADER_BYTES) {
    return 0;
  }
  if (get_u64(buffer + HDR_STREAM_OFFSET) != state->stream_id ||
      get_u64(buffer + HDR_TOTAL_OFFSET) != state->total) {
    return 0;
  }
  *offset = get_u64(buffer + HDR_OFFSET_OFFSET);
  *payload = get_u32(buffer + HDR_PAYLOAD_OFFSET);
  *index = get_u32(buffer + HDR_INDEX_OFFSET);
  if (get_u32(buffer + HDR_CHUNK_COUNT_OFFSET) != state->chunk_count ||
      buffer[HDR_KIND_OFFSET] != (uint8_t)state->kind ||
      buffer[HDR_RESERVED_KIND_OFFSET] != 0) {
    return 0;
  }
  if (buffer[HDR_RESERVED_LAST_OFFSET] != 0) {
    return 0;
  }
  *last = (buffer[HDR_LAST_OFFSET] & FLAG_LAST) != 0;
  *checksum = get_u64(buffer + HDR_CHECKSUM_OFFSET);
  if ((buffer[HDR_LAST_OFFSET] & ~FLAG_LAST) != 0) {
    return 0;
  }
  if (*index >= state->chunk_count ||
      *offset != (uint64_t)*index * state->chunk || *offset >= state->total ||
      *payload > state->chunk ||
      *payload != (state->total - *offset < state->chunk
                       ? state->total - *offset
                       : state->chunk)) {
    return 0;
  }
  return *last == (*index + 1 == state->chunk_count);
}

static uint64_t array_value(uint64_t stream_id, uint64_t index) {
  return stream_id ^ (index * VALUE_PRIME);
}

static int fill_payload(const run_state *state, uint8_t *data, uint64_t offset,
                        size_t len) {
  size_t index = 0;
  if (state->kind == KIND_DOCUMENT) {
    document_fill_range((document_range){.stream_id = state->stream_id,
                                         .offset = offset,
                                         .length = len},
                        data);
    return 1;
  }
  if (state->kind == KIND_ARRAY) {
    for (; index + BYTES_PER_U64 <= len; index += BYTES_PER_U64) {
      uint64_t element = (offset + index) / BYTES_PER_U64;
      put_u64(data + element, array_value(state->stream_id, element));
    }
  } else {
    for (; index + RECORD_WIDTH_BYTES <= len; index += RECORD_WIDTH_BYTES) {
      uint64_t element = (offset + index) / RECORD_WIDTH_BYTES;
      uint64_t value = element * VALUE_PRIME;
      put_u64(data + element, element);
      put_u64(data + element + BYTES_PER_U64, value);
      put_u64(data + element + 2U * (uint64_t)BYTES_PER_U64, state->stream_id);
      put_u64(data + element + 3U * (uint64_t)BYTES_PER_U64, element ^ value);
    }
  }
  return index == len;
}

static int check_payload(const run_state *state, const uint8_t *data,
                         uint64_t offset, size_t len) {
  size_t index = 0;
  if (state->kind == KIND_DOCUMENT) {
    return document_check_range((document_range){.stream_id = state->stream_id,
                                                 .offset = offset,
                                                 .length = len},
                                data);
  }
  if (state->kind == KIND_ARRAY) {
    for (; index + BYTES_PER_U64 <= len; index += BYTES_PER_U64) {
      uint64_t element = (offset + index) / BYTES_PER_U64;
      if (get_u64(data + element) != array_value(state->stream_id, element)) {
        return 0;
      }
    }
  } else {
    for (; index + RECORD_WIDTH_BYTES <= len; index += RECORD_WIDTH_BYTES) {
      uint64_t element = (offset + index) / RECORD_WIDTH_BYTES;
      uint64_t value = element * VALUE_PRIME;
      if (get_u64(data + element) != element ||
          get_u64(data + element + BYTES_PER_U64) != value ||
          get_u64(data + element + 2U * (uint64_t)BYTES_PER_U64) !=
              state->stream_id ||
          get_u64(data + element + 3U * (uint64_t)BYTES_PER_U64) !=
              (element ^ value)) {
        return 0;
      }
    }
  }
  return index == len;
}

static void *consumer_main(void *argument) {
  run_state *state = argument;
  uint64_t received = 0;
  uint64_t hash = HASH_OFFSET;
  uint64_t deadline = monotonic_ms() + WAIT_MS;

  while (received < state->chunk_count) {
    if (atomic_load(&state->failed)) {
      return NULL;
    }
    mpmc_shm_message message;
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
    memset(&message, 0, sizeof(message));
    mpmc_shm_status status = mpmc_shm_try_recv(state->channel, &message);
    if (status == MPMC_SHM_EMPTY) {
      if (monotonic_ms() > deadline) {
        set_error(state, "consumer timed out after %" PRIu64 " chunks",
                  received);
        return NULL;
      }
      sched_yield();
      continue;
    }
    if (status != MPMC_SHM_OK) {
      set_error(state, "receive failed: %s", mpmc_shm_strerror(status));
      return NULL;
    }

    int valid = 0;
    if (message.len >= HEADER_BYTES) {
      uint64_t offset = 0;
      uint64_t payload = 0;
      uint32_t index = 0;
      int last = 0;
      uint64_t checksum = 0;
      if (read_header(message.data, state, &offset, &payload, &index, &last,
                      &checksum) &&
          message.len == HEADER_BYTES + payload && payload <= SIZE_MAX &&
          (uint64_t)index == received) {
        hash = hash_update(hash, message.data + HEADER_BYTES, (size_t)payload);
        valid = hash == checksum &&
                check_payload(state, message.data + HEADER_BYTES, offset,
                              (size_t)payload) &&
                last == (index + 1 == state->chunk_count);
      }
    }
    mpmc_shm_status released = mpmc_shm_release(state->channel, &message);
    if (released != MPMC_SHM_OK) {
      set_error(state, "release failed: %s", mpmc_shm_strerror(released));
      return NULL;
    }
    if (!valid) {
      set_error(state, "invalid chunk %" PRIu64, received);
      return NULL;
    }
    ++received;
    deadline = monotonic_ms() + WAIT_MS;
  }
  return NULL;
}

struct reserve_request {
  uint64_t index;
  uint64_t deadline;
};

static int reserve_slot(run_state *state, struct reserve_request request,
                        void **buffer, uint64_t *capacity,
                        mpmc_shm_ticket *ticket) {
  for (;;) {
    if (atomic_load(&state->failed)) {
      return 1;
    }
    const mpmc_shm_status status =
        mpmc_shm_try_reserve(state->channel, buffer, capacity, ticket);
    if (status == MPMC_SHM_OK) {
      return 0;
    }
    if (status == MPMC_SHM_NO_BUFFER) {
      if (monotonic_ms() > request.deadline) {
        set_error(state, "producer timed out at chunk %" PRIu64, request.index);
        return 1;
      }
      sched_yield();
      continue;
    }
    set_error(state, "reserve failed: %s", mpmc_shm_strerror(status));
    return 1;
  }
}

static int producer(run_state *state) {
  uint64_t hash = HASH_OFFSET;
  uint64_t deadline = monotonic_ms() + WAIT_MS;

  for (uint64_t index = 0; index < state->chunk_count; ++index) {
    if (atomic_load(&state->failed)) {
      return 1;
    }
    const uint64_t offset = index * state->chunk;
    const uint64_t payload = state->total - offset < state->chunk
                                 ? state->total - offset
                                 : state->chunk;

    void *buffer = NULL;
    uint64_t capacity = 0;
    mpmc_shm_ticket ticket;
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
    memset(&ticket, 0, sizeof(ticket));
    if (reserve_slot(state, (struct reserve_request){index, deadline}, &buffer,
                     &capacity, &ticket) != 0) {
      return 1;
    }
    if (buffer == NULL || capacity < HEADER_BYTES + payload) {
      (void)mpmc_shm_cancel(state->channel, &ticket);
      set_error(state, "reserve returned a short slot");
      return 1;
    }

    uint8_t *slot = buffer;
    if (!fill_payload(state, slot + HEADER_BYTES, offset, (size_t)payload)) {
      (void)mpmc_shm_cancel(state->channel, &ticket);
      set_error(state, "payload is not aligned to its object width");
      return 1;
    }
    hash = hash_update(hash, slot + HEADER_BYTES, (size_t)payload);
    write_header(slot, state,
                 (header_fields){.offset = offset,
                                 .payload = payload,
                                 .index = (uint32_t)index,
                                 .last = index + 1 == state->chunk_count,
                                 .checksum = hash});
    const mpmc_shm_status status =
        mpmc_shm_publish(state->channel, &ticket, HEADER_BYTES + payload);
    if (status != MPMC_SHM_OK) {
      set_error(state, "publish failed: %s", mpmc_shm_strerror(status));
      return 1;
    }
    deadline = monotonic_ms() + WAIT_MS;
  }
  return 0;
}

static int parse_size(const char *text, uint64_t *out) {
  if (text == NULL || text[0] < '0' || text[0] > '9') {
    return 0;
  }
  char *end = NULL;
  errno = 0;
  unsigned long long value = strtoull(text, &end, DECIMAL_BASE);
  if (errno != 0 || end == text || value == 0) {
    return 0;
  }
  uint64_t multiplier = 1;
  if (*end == 'k' || *end == 'K' || *end == 'm' || *end == 'M' || *end == 'g' ||
      *end == 'G') {
    if (*end == 'g' || *end == 'G') {
      multiplier = UINT64_C(1) << (unsigned)GIB_SHIFT;
    } else if (*end == 'm' || *end == 'M') {
      multiplier = UINT64_C(1) << (unsigned)MIB_SHIFT;
    } else {
      multiplier = UINT64_C(1) << (unsigned)KIB_SHIFT;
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
    return 0;
  }
  *out = (uint64_t)value * multiplier;
  return *out > 0;
}

static const char *kind_name(unsigned kind) {
  if (kind == KIND_ARRAY) {
    return "array";
  }
  if (kind == KIND_RECORDS) {
    return "records";
  }
  return "document";
}

static void usage(FILE *out) {
  (void)fputs("usage: 06_large_object [--bytes N] [--chunk N] [--slots N] "
              "[--kind array|records|document]\n"
              "  defaults: --bytes 64M --chunk 4M --slots 2 --kind document\n"
              "  suffixes: K, M, G (powers of 1024)\n",
              out);
}

enum parse_result { PARSE_OK, PARSE_HELP, PARSE_ERROR };

static int parse_slots_value(const char *text, uint64_t *slots) {
  char *end = NULL;
  if (text[0] < '0' || text[0] > '9') {
    return 0;
  }
  *slots = strtoull(text, &end, DECIMAL_BASE);
  return end != text && *end == '\0';
}

/* Returns -1 after printing a value error, -2 for an unknown or incomplete
 * option, 0 for a flag, and 1 when the option consumed the next argument. */
static int apply_option(run_state *state, const char *name, const char *value,
                        uint64_t *slots) {
  if (strcmp(name, "--bytes") == 0) {
    if (value == NULL) {
      return -2;
    }
    if (!parse_size(value, &state->total)) {
      (void)fputs("invalid --bytes\n", stderr);
      return -1;
    }
    return 1;
  }
  if (strcmp(name, "--chunk") == 0) {
    if (value == NULL) {
      return -2;
    }
    if (!parse_size(value, &state->chunk)) {
      (void)fputs("invalid --chunk\n", stderr);
      return -1;
    }
    return 1;
  }
  if (strcmp(name, "--slots") == 0) {
    if (value == NULL) {
      return -2;
    }
    if (!parse_slots_value(value, slots)) {
      (void)fputs("invalid --slots\n", stderr);
      return -1;
    }
    return 1;
  }
  if (strcmp(name, "--kind") == 0) {
    if (value == NULL) {
      return -2;
    }
    if (strcmp(value, "array") == 0) {
      state->kind = KIND_ARRAY;
    } else if (strcmp(value, "records") == 0) {
      state->kind = KIND_RECORDS;
    } else if (strcmp(value, "document") == 0) {
      state->kind = KIND_DOCUMENT;
    } else {
      (void)fputs("invalid --kind\n", stderr);
      return -1;
    }
    return 1;
  }
  return -2;
}

static int parse_arguments(int argc, char **argv, run_state *state,
                           uint64_t *slots) {
  for (int i = 1; i < argc; ++i) {
    if (strcmp(argv[i], "--help") == 0) {
      usage(stdout);
      return PARSE_HELP;
    }
    const char *value = i + 1 < argc ? argv[i + 1] : NULL;
    const int effect = apply_option(state, argv[i], value, slots);
    if (effect == -2) {
      usage(stderr);
      return PARSE_ERROR;
    }
    if (effect < 0) {
      return PARSE_ERROR;
    }
    i += effect;
  }
  return PARSE_OK;
}

static int validate_geometry(run_state *state, uint64_t slots) {
  uint64_t width = 1;
  if (state->kind == KIND_ARRAY) {
    width = ARRAY_WIDTH_BYTES;
  } else if (state->kind == KIND_RECORDS) {
    width = RECORD_WIDTH_BYTES;
  }
  if ((width > 1 && (state->total % width != 0 || state->chunk % width != 0)) ||
      state->chunk == 0 ||
      state->chunk > MPMC_SHM_MAX_SLOT_SIZE - HEADER_BYTES ||
      slots < MIN_SLOTS || slots > MPMC_SHM_MAX_SLOTS ||
      (slots & (slots - 1)) != 0) {
    (void)fputs("invalid geometry or object width\n", stderr);
    return 2;
  }
  state->chunk_count =
      state->total / state->chunk + (state->total % state->chunk != 0);
  if (state->chunk_count == 0 || state->chunk_count > UINT32_MAX) {
    (void)fputs("object needs too many chunks\n", stderr);
    return 2;
  }
  const uint64_t slot_size = state->chunk + HEADER_BYTES;
  if (slot_size > MPMC_SHM_MAX_SLOT_SIZE ||
      slots > MPMC_SHM_MAX_BYTES / slot_size) {
    (void)fputs("channel geometry exceeds the mapping limit\n", stderr);
    return 2;
  }
  return 0;
}

static int open_channel(run_state *state, char *name, uint64_t slots) {
  struct timespec now;
  // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <time.h> to CLOCK_REALTIME
  (void)clock_gettime(CLOCK_REALTIME, &now);
  state->stream_id =
      ((uint64_t)(uint32_t)getpid() << (unsigned)STREAM_ID_SHIFT) ^
      (uint64_t)now.tv_sec ^ ((uint64_t)now.tv_nsec << (unsigned)NS_SHIFT);
  const int name_written =
      snprintf(name, MPMC_SHM_NAME_MAX + 1, "mpmc-large-%ld-%" PRIx64,
               (long)getpid(), state->stream_id);
  if (name_written < 0 || (size_t)name_written >= MPMC_SHM_NAME_MAX + 1) {
    (void)fputs("06_large_object: channel name too long\n", stderr);
    return 1;
  }
  const mpmc_shm_config config = {
      .size = sizeof(config),
      .peers = MPMC_SHM_PEERS_SAME_UID,
      .slots = slots,
      .slot_size = state->chunk + HEADER_BYTES,
  };
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): writes one fixed-format diagnostic to a stdio stream, not a caller buffer; Annex-K fprintf_s is unavailable on Linux and macOS
  (void)fprintf(stderr, "06_large_object: channel=%s\n", name);
  mpmc_shm_status status = MPMC_SHM_INVALID;
  state->channel = mpmc_shm_connect(name, &config, &status);
  if (state->channel == NULL) {
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): writes one fixed-format diagnostic to a stdio stream, not a caller buffer; Annex-K fprintf_s is unavailable on Linux and macOS
    (void)fprintf(stderr, "connect failed: %s\n", mpmc_shm_strerror(status));
    return 1;
  }
  return 0;
}

static int run_and_report(run_state *state, const char *name, uint64_t slots) {
  // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <pthread.h> to pthread_t
  pthread_t consumer = 0;
  if (pthread_create(&consumer, NULL, consumer_main, state) != 0) {
    (void)fputs("could not create consumer thread\n", stderr);
    mpmc_shm_close(state->channel);
    (void)mpmc_shm_remove(name, NULL);
    return 1;
  }
  const int failed = producer(state);
  pthread_join(consumer, NULL);
  if (failed || atomic_load(&state->failed)) {
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): writes one fixed-format diagnostic to a stdio stream, not a caller buffer; Annex-K fprintf_s is unavailable on Linux and macOS
    (void)fprintf(stderr, "06_large_object failed: %s\n",
                  state->error[0] != '\0' ? state->error : "producer failed");
    mpmc_shm_close(state->channel);
    (void)mpmc_shm_remove(name, NULL);
    return 1;
  }

  printf("06_large_object: kind=%s bytes=%" PRIu64 " chunks=%" PRIu64
         " chunk=%" PRIu64 " slots=%" PRIu64 " stream=%" PRIx64 "\n",
         kind_name(state->kind), state->total, state->chunk_count, state->chunk,
         slots, state->stream_id);
  mpmc_shm_close(state->channel);
  const mpmc_shm_status status = mpmc_shm_remove(name, NULL);
  if (status != MPMC_SHM_OK && status != MPMC_SHM_NOT_FOUND) {
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): writes one fixed-format diagnostic to a stdio stream, not a caller buffer; Annex-K fprintf_s is unavailable on Linux and macOS
    (void)fprintf(stderr, "warning: remove %s returned %s\n", name,
                  mpmc_shm_strerror(status));
  }
  return 0;
}

int main(int argc, char **argv) {
  run_state state;
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
  memset(&state, 0, sizeof(state));
  if (!document_conformance()) {
    return 1;
  }
  state.total = UINT64_C(64) << (unsigned)MIB_SHIFT;
  state.chunk = UINT64_C(4) << (unsigned)MIB_SHIFT;
  uint64_t slots = DEFAULT_SLOTS;
  state.kind = KIND_DOCUMENT;

  const int parsed = parse_arguments(argc, argv, &state, &slots);
  if (parsed != PARSE_OK) {
    return parsed == PARSE_HELP ? 0 : 2;
  }
  const int invalid = validate_geometry(&state, slots);
  if (invalid != 0) {
    return invalid;
  }
  char name[MPMC_SHM_NAME_MAX + 1];
  if (open_channel(&state, name, slots) != 0) {
    return 1;
  }
  return run_and_report(&state, name, slots);
}
