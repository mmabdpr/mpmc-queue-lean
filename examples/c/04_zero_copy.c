/*
 * Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
 * SPDX-License-Identifier: CPAL-1.0
 * The contents of this file are subject to the Common Public Attribution
 * License Version 1.0 (the "License"); you may not use this file except in
 * compliance with the License. You may obtain a copy of the License at
 * https://opensource.org/license/cpal-1-0.
 * The Original Code is mpmc-lean. The Initial Developer is Mohammad Mahdi
 * Abdollahpour. See LICENSE and NOTICE.
 */
/*
 * 04_zero_copy -- reserve, fill in place, publish.
 *
 * Scenario: a 640x360 frame producer writes each frame directly into the
 * slot returned by mpmc_shm_try_reserve instead of copying into the channel.
 * The consumer validates the header, payload checksum, and sampled pixels
 * in place, then releases the slot.  A 32-frame burst shows several frames
 * in flight, and a copy-out round trip shows the mpmc_shm_send fallback for
 * callers that already have a frame in local memory.  A reserved slot that
 * is abandoned is returned with mpmc_shm_cancel and must not be delivered.
 *
 * Run:  bazel test //examples/c:04_zero_copy --test_output=all
 *   or: bazel run //examples/c:04_zero_copy
 */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE 1
#endif

#include "mpmc/shm.h"

#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define SLOTS UINT64_C(32)
#define SLOT_SIZE UINT64_C(256)
enum { FRAME_PAYLOAD = 160U };
#define FRAME_MAGIC UINT32_C(0x4d504d43) /* "MPMC" */
#define FRAME_VERSION UINT16_C(1)
enum {
  FRAME_WIDTH = 640U,
  FRAME_HEIGHT = 360U,
  BURST_FRAMES = 32U,
  FRAME_HEADER_BYTES = 32U,
  PATTERN_A = 31U,
  PATTERN_B = 7U,
  PATTERN_C = 11U,
  COPY_STEP = 29U,
  ZERO_COPY_ROUNDS = 48U,
  COPY_ROUNDS = 1000U,
  NAME_BYTES = 128U,
  PARTIAL_FRAME_BYTE = 0xeeU,
  PARTIAL_FRAME_BYTES = 8U,
};

typedef struct frame_header {
  uint32_t magic;
  uint16_t version;
  uint16_t width;
  uint16_t height;
  uint16_t flags;
  uint32_t payload_len;
  uint64_t sequence;
  uint64_t checksum;
} frame_header;

typedef struct frame_identity {
  uint64_t sequence;
  uint64_t checksum;
} frame_identity;

_Static_assert(sizeof(frame_header) == FRAME_HEADER_BYTES,
               "frame header must stay 32 bytes");
_Static_assert(sizeof(frame_header) + FRAME_PAYLOAD <= SLOT_SIZE,
               "frame must fit in one slot");

static uint64_t fnv1a(const uint8_t *data, size_t length) {
  uint64_t hash = UINT64_C(14695981039346656037);
  for (size_t i = 0; i < length; ++i) {
    hash ^= data[i];
    hash *= UINT64_C(1099511628211);
  }
  return hash;
}

static uint8_t pixel_value(uint64_t sequence, size_t index) {
  return (uint8_t)(sequence * PATTERN_A + index * PATTERN_B + PATTERN_C);
}

static void fill_payload(uint8_t *payload, uint64_t sequence) {
  for (size_t i = 0; i < FRAME_PAYLOAD; ++i) {
    payload[i] = pixel_value(sequence, i);
  }
}

static frame_header make_header(frame_identity identity) {
  frame_header header;
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
  memset(&header, 0, sizeof(header));
  header.magic = FRAME_MAGIC;
  header.version = FRAME_VERSION;
  header.width = FRAME_WIDTH;
  header.height = FRAME_HEIGHT;
  header.payload_len = FRAME_PAYLOAD;
  header.sequence = identity.sequence;
  header.checksum = identity.checksum;
  return header;
}

static int make_name(char *out, size_t capacity) {
  struct timespec wait_time;
  // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <time.h> to CLOCK_REALTIME
  if (clock_gettime(CLOCK_REALTIME, &wait_time) != 0) {
    return -1;
  }
  const uint64_t nonce = (uint64_t)wait_time.tv_sec * UINT64_C(1000000000) +
                         (uint64_t)wait_time.tv_nsec;
  int written = snprintf(out, capacity, "mpmc-zerocopy-%ld-%016" PRIx64,
                         (long)getpid(), nonce);
  if (written < 0 || (size_t)written >= capacity ||
      (size_t)written > MPMC_SHM_NAME_MAX) {
    return -1;
  }
  return 0;
}

static mpmc_shm_config make_config(void) {
  mpmc_shm_config config;
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
  memset(&config, 0, sizeof(config));
  config.size = (uint32_t)sizeof(config);
  config.slots = SLOTS;
  config.slot_size = SLOT_SIZE;
  config.peers = MPMC_SHM_PEERS_SAME_UID;
  return config;
}

/* Reserve once, write the frame into shared memory, publish exactly once. */
static int produce_in_place(mpmc_shm *channel, uint64_t sequence) {
  void *buffer = NULL;
  uint64_t capacity = 0;
  mpmc_shm_ticket ticket;
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
  memset(&ticket, 0, sizeof(ticket));

  mpmc_shm_status status =
      mpmc_shm_try_reserve(channel, &buffer, &capacity, &ticket);
  if (status != MPMC_SHM_OK) {
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): writes one fixed-format diagnostic to a stdio stream, not a caller buffer; Annex-K fprintf_s is unavailable on Linux and macOS
    (void)fprintf(stderr, "04_zero_copy: reserve frame %" PRIu64 ": %s\n",
                  sequence, mpmc_shm_strerror(status));
    return -1;
  }
  if (buffer == NULL ||
      capacity < (uint64_t)sizeof(frame_header) + FRAME_PAYLOAD) {
    (void)mpmc_shm_cancel(channel, &ticket);
    (void)fputs("04_zero_copy: reserved slot is too small for a frame\n",
                stderr);
    return -1;
  }

  uint8_t *base = (uint8_t *)buffer;
  uint8_t *payload = base + sizeof(frame_header);
  fill_payload(payload, sequence);
  frame_header header = make_header((frame_identity){
      .sequence = sequence, .checksum = fnv1a(payload, FRAME_PAYLOAD)});
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
  memcpy(base, &header, sizeof(header));

  status = mpmc_shm_publish(channel, &ticket,
                            (uint64_t)sizeof(header) + FRAME_PAYLOAD);
  if (status != MPMC_SHM_OK) {
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): writes one fixed-format diagnostic to a stdio stream, not a caller buffer; Annex-K fprintf_s is unavailable on Linux and macOS
    (void)fprintf(stderr, "04_zero_copy: publish frame %" PRIu64 ": %s\n",
                  sequence, mpmc_shm_strerror(status));
    return -1;
  }
  return 0;
}

/* Validate the published bytes without copying them out of shared memory. */
static int validate_in_place(const mpmc_shm_message *message,
                             uint64_t sequence) {
  if (message->len < (uint64_t)sizeof(frame_header)) {
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): writes one fixed-format diagnostic to a stdio stream, not a caller buffer; Annex-K fprintf_s is unavailable on Linux and macOS
    (void)fprintf(stderr,
                  "04_zero_copy: frame %" PRIu64
                  " is shorter than its header (%" PRIu64 " bytes)\n",
                  sequence, message->len);
    return -1;
  }

  frame_header header;
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
  memcpy(&header, message->data, sizeof(header));
  if (header.magic != FRAME_MAGIC) {
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): writes one fixed-format diagnostic to a stdio stream, not a caller buffer; Annex-K fprintf_s is unavailable on Linux and macOS
    (void)fprintf(stderr, "04_zero_copy: frame %" PRIu64 " has bad magic\n",
                  sequence);
    return -1;
  }
  if (header.version != FRAME_VERSION || header.width != FRAME_WIDTH ||
      header.height != FRAME_HEIGHT) {
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): writes one fixed-format diagnostic to a stdio stream, not a caller buffer; Annex-K fprintf_s is unavailable on Linux and macOS
    (void)fprintf(stderr, "04_zero_copy: frame %" PRIu64 " has bad geometry\n",
                  sequence);
    return -1;
  }
  if (header.payload_len != FRAME_PAYLOAD ||
      message->len != (uint64_t)sizeof(header) + header.payload_len) {
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): writes one fixed-format diagnostic to a stdio stream, not a caller buffer; Annex-K fprintf_s is unavailable on Linux and macOS
    (void)fprintf(stderr,
                  "04_zero_copy: frame %" PRIu64 " has inconsistent lengths\n",
                  sequence);
    return -1;
  }
  if (header.sequence != sequence) {
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): writes one fixed-format diagnostic to a stdio stream, not a caller buffer; Annex-K fprintf_s is unavailable on Linux and macOS
    (void)fprintf(stderr,
                  "04_zero_copy: expected frame %" PRIu64 ", got %" PRIu64 "\n",
                  sequence, header.sequence);
    return -1;
  }

  const uint8_t *payload = message->data + sizeof(header);
  if (fnv1a(payload, FRAME_PAYLOAD) != header.checksum) {
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): writes one fixed-format diagnostic to a stdio stream, not a caller buffer; Annex-K fprintf_s is unavailable on Linux and macOS
    (void)fprintf(stderr,
                  "04_zero_copy: frame %" PRIu64 " failed its checksum\n",
                  sequence);
    return -1;
  }
  for (size_t i = 0; i < FRAME_PAYLOAD; i += COPY_STEP) {
    if (payload[i] != pixel_value(header.sequence, i)) {
      // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): writes one fixed-format diagnostic to a stdio stream, not a caller buffer; Annex-K fprintf_s is unavailable on Linux and macOS
      (void)fprintf(stderr,
                    "04_zero_copy: frame %" PRIu64
                    " has a corrupted pixel at %zu\n",
                    sequence, i);
      return -1;
    }
  }
  return 0;
}

static int consume_in_place(mpmc_shm *channel, uint64_t sequence) {
  mpmc_shm_message message;
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
  memset(&message, 0, sizeof(message));
  mpmc_shm_status status = mpmc_shm_try_recv(channel, &message);
  if (status != MPMC_SHM_OK) {
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): writes one fixed-format diagnostic to a stdio stream, not a caller buffer; Annex-K fprintf_s is unavailable on Linux and macOS
    (void)fprintf(stderr, "04_zero_copy: receive frame %" PRIu64 ": %s\n",
                  sequence, mpmc_shm_strerror(status));
    return -1;
  }

  int result = validate_in_place(&message, sequence);
  status = mpmc_shm_release(channel, &message);
  if (status != MPMC_SHM_OK) {
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): writes one fixed-format diagnostic to a stdio stream, not a caller buffer; Annex-K fprintf_s is unavailable on Linux and macOS
    (void)fprintf(stderr, "04_zero_copy: release frame %" PRIu64 ": %s\n",
                  sequence, mpmc_shm_strerror(status));
    return -1;
  }
  return result;
}

/* Fallback: local frame -> copy send -> copy out -> release. */
static int copy_path_roundtrip(mpmc_shm *channel, uint64_t sequence) {
  uint8_t outgoing[sizeof(frame_header) + FRAME_PAYLOAD];

  frame_header header =
      make_header((frame_identity){.sequence = sequence, .checksum = 0});
  uint8_t *payload = outgoing + sizeof(header);
  fill_payload(payload, sequence);
  header.checksum = fnv1a(payload, FRAME_PAYLOAD);
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
  memcpy(outgoing, &header, sizeof(header));

  mpmc_shm_status status = mpmc_shm_send(channel, outgoing, sizeof(outgoing));
  if (status != MPMC_SHM_OK) {
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): writes one fixed-format diagnostic to a stdio stream, not a caller buffer; Annex-K fprintf_s is unavailable on Linux and macOS
    (void)fprintf(stderr, "04_zero_copy: copy send frame %" PRIu64 ": %s\n",
                  sequence, mpmc_shm_strerror(status));
    return -1;
  }

  mpmc_shm_message message;
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
  memset(&message, 0, sizeof(message));
  status = mpmc_shm_try_recv(channel, &message);
  if (status != MPMC_SHM_OK) {
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): writes one fixed-format diagnostic to a stdio stream, not a caller buffer; Annex-K fprintf_s is unavailable on Linux and macOS
    (void)fprintf(stderr, "04_zero_copy: copy receive frame %" PRIu64 ": %s\n",
                  sequence, mpmc_shm_strerror(status));
    return -1;
  }

  uint8_t received[sizeof(outgoing)];
  int result = 0;
  if (message.len != (uint64_t)sizeof(received)) {
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): writes one fixed-format diagnostic to a stdio stream, not a caller buffer; Annex-K fprintf_s is unavailable on Linux and macOS
    (void)fprintf(stderr, "04_zero_copy: copy receive length %" PRIu64 "\n",
                  message.len);
    result = -1;
  } else {
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
    memcpy(received, message.data, sizeof(received));
  }
  status = mpmc_shm_release(channel, &message);
  if (status != MPMC_SHM_OK) {
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): writes one fixed-format diagnostic to a stdio stream, not a caller buffer; Annex-K fprintf_s is unavailable on Linux and macOS
    (void)fprintf(stderr, "04_zero_copy: copy release frame %" PRIu64 ": %s\n",
                  sequence, mpmc_shm_strerror(status));
    return -1;
  }
  if (result == 0 && memcmp(outgoing, received, sizeof(outgoing)) != 0) {
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): writes one fixed-format diagnostic to a stdio stream, not a caller buffer; Annex-K fprintf_s is unavailable on Linux and macOS
    (void)fprintf(stderr,
                  "04_zero_copy: copy-out frame %" PRIu64
                  " differs from the sent frame\n",
                  sequence);
    result = -1;
  }
  return result;
}

/* Reserve, decide the frame is bad, cancel, and prove nothing was queued. */
static int cancel_reservation(mpmc_shm *channel) {
  void *buffer = NULL;
  uint64_t capacity = 0;
  mpmc_shm_ticket ticket;
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
  memset(&ticket, 0, sizeof(ticket));

  mpmc_shm_status status =
      mpmc_shm_try_reserve(channel, &buffer, &capacity, &ticket);
  if (status != MPMC_SHM_OK) {
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): writes one fixed-format diagnostic to a stdio stream, not a caller buffer; Annex-K fprintf_s is unavailable on Linux and macOS
    (void)fprintf(stderr, "04_zero_copy: cancel-path reserve: %s\n",
                  mpmc_shm_strerror(status));
    return -1;
  }
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
  memset(buffer, PARTIAL_FRAME_BYTE,
         PARTIAL_FRAME_BYTES); /* a partially written, unusable frame */
  status = mpmc_shm_cancel(channel, &ticket);
  if (status != MPMC_SHM_OK) {
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): writes one fixed-format diagnostic to a stdio stream, not a caller buffer; Annex-K fprintf_s is unavailable on Linux and macOS
    (void)fprintf(stderr, "04_zero_copy: cancel-path cancel: %s\n",
                  mpmc_shm_strerror(status));
    return -1;
  }

  mpmc_shm_message message;
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
  memset(&message, 0, sizeof(message));
  status = mpmc_shm_try_recv(channel, &message);
  if (status != MPMC_SHM_EMPTY) {
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): writes one fixed-format diagnostic to a stdio stream, not a caller buffer; Annex-K fprintf_s is unavailable on Linux and macOS
    (void)fprintf(stderr, "04_zero_copy: cancelled slot was delivered (%s)\n",
                  mpmc_shm_strerror(status));
    if (status == MPMC_SHM_OK) {
      (void)mpmc_shm_release(channel, &message);
    }
    return -1;
  }
  return 0;
}

static int run_in_place_frames(mpmc_shm *channel) {
  /* One frame at a time, validated in place. */
  for (uint64_t sequence = 0; sequence < ZERO_COPY_ROUNDS; ++sequence) {
    if (produce_in_place(channel, sequence) != 0 ||
        consume_in_place(channel, sequence) != 0) {
      return -1;
    }
  }
  return 0;
}

static int run_burst(mpmc_shm *channel) {
  /* A burst exercises several reserved slots in flight. */
  for (uint64_t i = 0; i < BURST_FRAMES; ++i) {
    if (produce_in_place(channel, ZERO_COPY_ROUNDS + i) != 0) {
      return -1;
    }
  }
  for (uint64_t i = 0; i < BURST_FRAMES; ++i) {
    if (consume_in_place(channel, ZERO_COPY_ROUNDS + i) != 0) {
      return -1;
    }
  }
  return 0;
}

static int check_empty(mpmc_shm *channel) {
  mpmc_shm_message message;
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
  memset(&message, 0, sizeof(message));
  if (mpmc_shm_try_recv(channel, &message) != MPMC_SHM_EMPTY) {
    (void)fputs("04_zero_copy: channel not empty at shutdown\n", stderr);
    return -1;
  }
  return 0;
}

static int run_scenarios(mpmc_shm *channel) {
  int result = 0;
  if (run_in_place_frames(channel) != 0) {
    result = 1;
  }
  if (result == 0 && run_burst(channel) != 0) {
    result = 1;
  }
  /* Secondary path for frames that already live in local memory. */
  if (result == 0 && copy_path_roundtrip(channel, COPY_ROUNDS) != 0) {
    result = 1;
  }
  /* Error path: a reservation that is not published must be cancelled. */
  if (result == 0 && cancel_reservation(channel) != 0) {
    result = 1;
  }
  if (result == 0 && check_empty(channel) != 0) {
    result = 1;
  }
  return result;
}

int main(void) {
  char name[NAME_BYTES];
  if (make_name(name, sizeof(name)) != 0) {
    (void)fputs("04_zero_copy: could not build a unique channel name\n",
                stderr);
    return 1;
  }

  mpmc_shm_config config = make_config();
  mpmc_shm_status error = MPMC_SHM_OK;
  mpmc_shm *channel = mpmc_shm_connect(name, &config, &error);
  if (channel == NULL) {
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): writes one fixed-format diagnostic to a stdio stream, not a caller buffer; Annex-K fprintf_s is unavailable on Linux and macOS
    (void)fprintf(stderr, "04_zero_copy: connect %s failed: %s\n", name,
                  mpmc_shm_strerror(error));
    (void)mpmc_shm_remove(name, NULL);
    return 1;
  }

  const int result = run_scenarios(channel);

  mpmc_shm_close(channel);
  (void)mpmc_shm_remove(name, NULL); /* NOT_FOUND means cleanup is done */

  if (result != 0) {
    return 1;
  }
  printf("04_zero_copy: ok (80 in-place frames, %u-frame burst, copy-out "
         "fallback, cancel verified)\n",
         BURST_FRAMES);
  return 0;
}
