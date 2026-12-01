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
// production-sized transfer. See examples/large_object/README.md.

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

#define HEADER_BYTES 64u
#define MAGIC UINT64_C(0x4d504d434c415247)
#define VERSION 1u
#define KIND_ARRAY 1u
#define KIND_RECORDS 2u
#define FLAG_LAST 1u
#define HASH_OFFSET UINT64_C(0xcbf29ce484222325)
#define HASH_PRIME UINT64_C(0x100000001b3)
#define VALUE_PRIME UINT64_C(0x9e3779b97f4a7c15)
#define WAIT_MS 120000u

typedef struct run {
  mpmc_shm *channel;
  uint64_t total;
  uint64_t chunk;
  uint64_t chunk_count;
  uint64_t stream_id;
  unsigned kind;
  atomic_int failed;
  char error[256];
} run;

static uint64_t monotonic_ms(void) {
  struct timespec ts;
  if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
    return 0;
  }
  return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

static void set_error(run *r, const char *format, ...) {
  if (atomic_exchange(&r->failed, 1) != 0) {
    return;
  }
  va_list args;
  va_start(args, format);
  (void)vsnprintf(r->error, sizeof(r->error), format, args);
  va_end(args);
}

static void put_u32(uint8_t *p, uint32_t value) {
  p[0] = (uint8_t)value;
  p[1] = (uint8_t)(value >> 8);
  p[2] = (uint8_t)(value >> 16);
  p[3] = (uint8_t)(value >> 24);
}

static void put_u64(uint8_t *p, uint64_t value) {
  put_u32(p, (uint32_t)value);
  put_u32(p + 4, (uint32_t)(value >> 32));
}

static uint32_t get_u32(const uint8_t *p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
         ((uint32_t)p[3] << 24);
}

static uint64_t get_u64(const uint8_t *p) {
  return (uint64_t)get_u32(p) | ((uint64_t)get_u32(p + 4) << 32);
}

static uint64_t hash_update(uint64_t hash, const uint8_t *data, size_t len) {
  size_t i = 0;
  for (; i + 8 <= len; i += 8) {
    hash = (hash ^ get_u64(data + i)) * HASH_PRIME;
  }
  for (; i < len; ++i) {
    hash = (hash ^ data[i]) * HASH_PRIME;
  }
  return hash;
}

static void write_header(uint8_t *p, const run *r, uint64_t offset,
                         uint64_t payload, uint32_t index, int last,
                         uint64_t checksum) {
  memset(p, 0, HEADER_BYTES);
  put_u64(p + 0, MAGIC);
  put_u32(p + 8, VERSION);
  put_u32(p + 12, HEADER_BYTES);
  put_u64(p + 16, r->stream_id);
  put_u64(p + 24, r->total);
  put_u64(p + 32, offset);
  put_u32(p + 40, (uint32_t)payload);
  put_u32(p + 44, index);
  put_u32(p + 48, (uint32_t)r->chunk_count);
  p[52] = (uint8_t)r->kind;
  p[53] = 0;
  p[54] = (uint8_t)(last ? FLAG_LAST : 0);
  p[55] = 0;
  put_u64(p + 56, checksum);
}

static int read_header(const uint8_t *p, const run *r, uint64_t *offset,
                       uint64_t *payload, uint32_t *index, int *last,
                       uint64_t *checksum) {
  if (get_u64(p + 0) != MAGIC || get_u32(p + 8) != VERSION ||
      get_u32(p + 12) != HEADER_BYTES) {
    return 0;
  }
  if (get_u64(p + 16) != r->stream_id || get_u64(p + 24) != r->total) {
    return 0;
  }
  *offset = get_u64(p + 32);
  *payload = get_u32(p + 40);
  *index = get_u32(p + 44);
  if (get_u32(p + 48) != r->chunk_count || p[52] != (uint8_t)r->kind ||
      p[53] != 0) {
    return 0;
  }
  if (p[55] != 0) {
    return 0;
  }
  *last = (p[54] & FLAG_LAST) != 0;
  *checksum = get_u64(p + 56);
  if ((p[54] & ~FLAG_LAST) != 0) {
    return 0;
  }
  if (*index >= r->chunk_count ||
      *offset != (uint64_t)*index * r->chunk ||
      *offset >= r->total || *payload > r->chunk ||
      *payload != (r->total - *offset < r->chunk ? r->total - *offset
                                                 : r->chunk)) {
    return 0;
  }
  return *last == (*index + 1 == r->chunk_count);
}

static uint64_t array_value(uint64_t stream_id, uint64_t index) {
  return stream_id ^ (index * VALUE_PRIME);
}

static int fill_payload(const run *r, uint8_t *data, uint64_t offset,
                        size_t len) {
  size_t i = 0;
  if (r->kind == KIND_ARRAY) {
    for (; i + 8 <= len; i += 8) {
      uint64_t index = (offset + i) / 8u;
      put_u64(data + i, array_value(r->stream_id, index));
    }
  } else {
    for (; i + 32 <= len; i += 32) {
      uint64_t index = (offset + i) / 32u;
      uint64_t value = index * VALUE_PRIME;
      put_u64(data + i + 0, index);
      put_u64(data + i + 8, value);
      put_u64(data + i + 16, r->stream_id);
      put_u64(data + i + 24, index ^ value);
    }
  }
  return i == len;
}

static int check_payload(const run *r, const uint8_t *data, uint64_t offset,
                         size_t len) {
  size_t i = 0;
  if (r->kind == KIND_ARRAY) {
    for (; i + 8 <= len; i += 8) {
      uint64_t index = (offset + i) / 8u;
      if (get_u64(data + i) != array_value(r->stream_id, index)) {
        return 0;
      }
    }
  } else {
    for (; i + 32 <= len; i += 32) {
      uint64_t index = (offset + i) / 32u;
      uint64_t value = index * VALUE_PRIME;
      if (get_u64(data + i + 0) != index ||
          get_u64(data + i + 8) != value ||
          get_u64(data + i + 16) != r->stream_id ||
          get_u64(data + i + 24) != (index ^ value)) {
        return 0;
      }
    }
  }
  return i == len;
}

static void *consumer_main(void *argument) {
  run *r = argument;
  uint64_t received = 0;
  uint64_t hash = HASH_OFFSET;
  uint64_t deadline = monotonic_ms() + WAIT_MS;

  while (received < r->chunk_count) {
    if (atomic_load(&r->failed)) {
      return NULL;
    }
    mpmc_shm_message message;
    memset(&message, 0, sizeof(message));
    mpmc_shm_status status = mpmc_shm_try_recv(r->channel, &message);
    if (status == MPMC_SHM_EMPTY) {
      if (monotonic_ms() > deadline) {
        set_error(r, "consumer timed out after %" PRIu64 " chunks", received);
        return NULL;
      }
      sched_yield();
      continue;
    }
    if (status != MPMC_SHM_OK) {
      set_error(r, "receive failed: %s", mpmc_shm_strerror(status));
      return NULL;
    }

    int valid = 0;
    if (message.len >= HEADER_BYTES) {
      uint64_t offset = 0;
      uint64_t payload = 0;
      uint32_t index = 0;
      int last = 0;
      uint64_t checksum = 0;
      if (read_header(message.data, r, &offset, &payload, &index, &last,
                      &checksum) &&
          message.len == HEADER_BYTES + payload &&
          payload <= SIZE_MAX && (uint64_t)index == received) {
        hash = hash_update(hash, message.data + HEADER_BYTES, (size_t)payload);
        valid = hash == checksum &&
                check_payload(r, message.data + HEADER_BYTES, offset,
                              (size_t)payload) &&
                last == (index + 1 == r->chunk_count);
      }
    }
    mpmc_shm_status released = mpmc_shm_release(r->channel, &message);
    if (released != MPMC_SHM_OK) {
      set_error(r, "release failed: %s", mpmc_shm_strerror(released));
      return NULL;
    }
    if (!valid) {
      set_error(r, "invalid chunk %" PRIu64, received);
      return NULL;
    }
    ++received;
    deadline = monotonic_ms() + WAIT_MS;
  }
  return NULL;
}

static int producer(run *r) {
  uint64_t hash = HASH_OFFSET;
  uint64_t deadline = monotonic_ms() + WAIT_MS;

  for (uint64_t index = 0; index < r->chunk_count; ++index) {
    if (atomic_load(&r->failed)) {
      return 1;
    }
    uint64_t offset = index * r->chunk;
    uint64_t payload = r->total - offset < r->chunk ? r->total - offset
                                                    : r->chunk;

    void *buffer = NULL;
    uint64_t capacity = 0;
    mpmc_shm_ticket ticket;
    memset(&ticket, 0, sizeof(ticket));
    for (;;) {
      if (atomic_load(&r->failed)) {
        return 1;
      }
      mpmc_shm_status status =
          mpmc_shm_try_reserve(r->channel, &buffer, &capacity, &ticket);
      if (status == MPMC_SHM_OK) {
        break;
      }
      if (status == MPMC_SHM_NO_BUFFER) {
        if (monotonic_ms() > deadline) {
          set_error(r, "producer timed out at chunk %" PRIu64, index);
          return 1;
        }
        sched_yield();
        continue;
      }
      set_error(r, "reserve failed: %s", mpmc_shm_strerror(status));
      return 1;
    }
    if (buffer == NULL || capacity < HEADER_BYTES + payload) {
      (void)mpmc_shm_cancel(r->channel, &ticket);
      set_error(r, "reserve returned a short slot");
      return 1;
    }

    uint8_t *slot = buffer;
    if (!fill_payload(r, slot + HEADER_BYTES, offset, (size_t)payload)) {
      (void)mpmc_shm_cancel(r->channel, &ticket);
      set_error(r, "payload is not aligned to its object width");
      return 1;
    }
    hash = hash_update(hash, slot + HEADER_BYTES, (size_t)payload);
    write_header(slot, r, offset, payload, (uint32_t)index,
                 index + 1 == r->chunk_count, hash);
    mpmc_shm_status status =
        mpmc_shm_publish(r->channel, &ticket, HEADER_BYTES + payload);
    if (status != MPMC_SHM_OK) {
      set_error(r, "publish failed: %s", mpmc_shm_strerror(status));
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
  unsigned long long value = strtoull(text, &end, 10);
  if (errno != 0 || end == text || value == 0) {
    return 0;
  }
  uint64_t multiplier = 1;
  if (*end == 'k' || *end == 'K' || *end == 'm' || *end == 'M' ||
      *end == 'g' || *end == 'G') {
    multiplier = *end == 'g' || *end == 'G'
                     ? UINT64_C(1) << 30
                     : (*end == 'm' || *end == 'M' ? UINT64_C(1) << 20
                                                   : UINT64_C(1) << 10);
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

static void usage(FILE *out) {
  fprintf(out,
          "usage: 06_large_object [--bytes N] [--chunk N] [--slots N] "
          "[--kind array|records]\n"
          "  defaults: --bytes 64M --chunk 4M --slots 2 --kind records\n"
          "  suffixes: K, M, G (powers of 1024)\n");
}

int main(int argc, char **argv) {
  run r;
  memset(&r, 0, sizeof(r));
  r.total = UINT64_C(64) << 20;
  r.chunk = UINT64_C(4) << 20;
  uint64_t slots = 2;
  r.kind = KIND_RECORDS;

  for (int i = 1; i < argc; ++i) {
    if (strcmp(argv[i], "--bytes") == 0 && i + 1 < argc) {
      if (!parse_size(argv[++i], &r.total)) {
        fprintf(stderr, "invalid --bytes\n");
        return 2;
      }
    } else if (strcmp(argv[i], "--chunk") == 0 && i + 1 < argc) {
      if (!parse_size(argv[++i], &r.chunk)) {
        fprintf(stderr, "invalid --chunk\n");
        return 2;
      }
    } else if (strcmp(argv[i], "--slots") == 0 && i + 1 < argc) {
      char *end = NULL;
      if (argv[i + 1][0] < '0' || argv[i + 1][0] > '9') {
        fprintf(stderr, "invalid --slots\n");
        return 2;
      }
      slots = strtoull(argv[++i], &end, 10);
      if (end == argv[i] || *end != '\0') {
        fprintf(stderr, "invalid --slots\n");
        return 2;
      }
    } else if (strcmp(argv[i], "--kind") == 0 && i + 1 < argc) {
      if (strcmp(argv[++i], "array") == 0) {
        r.kind = KIND_ARRAY;
      } else if (strcmp(argv[i], "records") == 0) {
        r.kind = KIND_RECORDS;
      } else {
        fprintf(stderr, "invalid --kind\n");
        return 2;
      }
    } else if (strcmp(argv[i], "--help") == 0) {
      usage(stdout);
      return 0;
    } else {
      usage(stderr);
      return 2;
    }
  }

  const uint64_t width = r.kind == KIND_ARRAY ? 8u : 32u;
  if (r.total % width != 0 || r.chunk % width != 0 || r.chunk < HEADER_BYTES ||
      r.chunk > MPMC_SHM_MAX_SLOT_SIZE - HEADER_BYTES ||
      slots < 2 || slots > MPMC_SHM_MAX_SLOTS ||
      (slots & (slots - 1)) != 0) {
    fprintf(stderr, "invalid geometry or object width\n");
    return 2;
  }
  r.chunk_count = r.total / r.chunk + (r.total % r.chunk != 0);
  if (r.chunk_count == 0 || r.chunk_count > UINT32_MAX) {
    fprintf(stderr, "object needs too many chunks\n");
    return 2;
  }
  uint64_t slot_size = r.chunk + HEADER_BYTES;
  if (slot_size > MPMC_SHM_MAX_SLOT_SIZE ||
      slots > MPMC_SHM_MAX_BYTES / slot_size) {
    fprintf(stderr, "channel geometry exceeds the mapping limit\n");
    return 2;
  }

  struct timespec now;
  (void)clock_gettime(CLOCK_REALTIME, &now);
  r.stream_id = ((uint64_t)(uint32_t)getpid() << 32) ^
                (uint64_t)now.tv_sec ^ ((uint64_t)now.tv_nsec << 17);
  char name[MPMC_SHM_NAME_MAX + 1];
  (void)snprintf(name, sizeof(name), "mpmc-large-%ld-%" PRIx64, (long)getpid(),
                 r.stream_id);
  mpmc_shm_config config = {
      .size = sizeof(config),
      .peers = MPMC_SHM_PEERS_SAME_UID,
      .slots = slots,
      .slot_size = slot_size,
  };
  fprintf(stderr, "06_large_object: channel=%s\n", name);
  mpmc_shm_status status = MPMC_SHM_INVALID;
  r.channel = mpmc_shm_connect(name, &config, &status);
  if (r.channel == NULL) {
    fprintf(stderr, "connect failed: %s\n", mpmc_shm_strerror(status));
    return 1;
  }

  pthread_t consumer;
  if (pthread_create(&consumer, NULL, consumer_main, &r) != 0) {
    fprintf(stderr, "could not create consumer thread\n");
    mpmc_shm_close(r.channel);
    (void)mpmc_shm_remove(name, NULL);
    return 1;
  }
  int failed = producer(&r);
  pthread_join(consumer, NULL);
  if (failed || atomic_load(&r.failed)) {
    fprintf(stderr, "06_large_object failed: %s\n",
            r.error[0] != '\0' ? r.error : "producer failed");
    mpmc_shm_close(r.channel);
    (void)mpmc_shm_remove(name, NULL);
    return 1;
  }

  printf("06_large_object: kind=%s bytes=%" PRIu64 " chunks=%" PRIu64
         " chunk=%" PRIu64 " slots=%" PRIu64 " stream=%" PRIx64 "\n",
         r.kind == KIND_ARRAY ? "array" : "records", r.total, r.chunk_count,
         r.chunk, slots, r.stream_id);
  mpmc_shm_close(r.channel);
  status = mpmc_shm_remove(name, NULL);
  if (status != MPMC_SHM_OK && status != MPMC_SHM_NOT_FOUND) {
    fprintf(stderr, "warning: remove %s returned %s\n", name,
            mpmc_shm_strerror(status));
  }
  return 0;
}
