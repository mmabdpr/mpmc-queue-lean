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
 * 05_backpressure -- what MPMC_SHM_NO_BUFFER means for a producer.
 *
 * Scenario: an 8-slot channel is a bounded hand-off.  The producer fills
 * it, learns that send/reserve fail non-blockingly with MPMC_SHM_NO_BUFFER,
 * drains half, and resumes.  A deadline-bounded retry helper then shows the
 * alternative: retrying cannot create capacity, so it eventually gives up
 * with MPMC_SHM_TIMEOUT (the helper's own decision, not a library send
 * result) until the caller applies explicit backpressure by draining.
 *
 * Finally the channel is removed while the handle is live: sends and
 * reserves report MPMC_SHM_REMOVED, the handle is closed, and a second
 * remove reports MPMC_SHM_NOT_FOUND, which confirms the object is gone.
 *
 * Run:  bazel test //examples/c:05_backpressure --test_output=all
 *   or: bazel run //examples/c:05_backpressure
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

#define SLOTS UINT64_C(8)
#define SLOT_SIZE UINT64_C(16)
enum {
  RETRY_MS = 25U,
  MS_PER_SECOND = 1000,
  NS_PER_MS = 1000000L,
  REJECTED_SEQUENCE = 99,
  BASE_SEQUENCE = 100,
  FIRST_DRAINED_SEQUENCE = 101,
  LAST_SEQUENCE = 108,
  LATE_SEQUENCE = 109,
  NAME_BYTES = 128,
};

typedef struct payload {
  uint64_t sequence;
  uint64_t stamp;
} payload;

typedef struct send_request {
  uint64_t value;
  unsigned timeout_ms;
} send_request;

_Static_assert(sizeof(payload) == SLOT_SIZE, "payload must fill one slot");

static uint64_t now_ms(void) {
  struct timespec wait_time;
  // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <time.h> to CLOCK_MONOTONIC
  if (clock_gettime(CLOCK_MONOTONIC, &wait_time) != 0) {
    return 0;
  }
  return (uint64_t)wait_time.tv_sec * UINT64_C(1000) +
         (uint64_t)wait_time.tv_nsec / UINT64_C(1000000);
}

static void sleep_ms(long milliseconds) {
  struct timespec delay;
  delay.tv_sec = milliseconds / MS_PER_SECOND;
  delay.tv_nsec = (milliseconds % MS_PER_SECOND) * NS_PER_MS;
  // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <time.h> to nanosleep
  (void)nanosleep(&delay, NULL);
}

static int make_name(char *out, size_t capacity) {
  struct timespec wait_time;
  // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <time.h> to CLOCK_REALTIME
  if (clock_gettime(CLOCK_REALTIME, &wait_time) != 0) {
    return -1;
  }
  const uint64_t nonce = (uint64_t)wait_time.tv_sec * UINT64_C(1000000000) +
                         (uint64_t)wait_time.tv_nsec;
  int written = snprintf(out, capacity, "mpmc-backpressure-%ld-%016" PRIx64,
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

static int send_value(mpmc_shm *channel, uint64_t value) {
  payload message;
  message.sequence = value;
  message.stamp = value * UINT64_C(1000);
  mpmc_shm_status status =
      mpmc_shm_send(channel, &message, (uint64_t)sizeof(message));
  if (status != MPMC_SHM_OK) {
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): writes one fixed-format diagnostic to a stdio stream, not a caller buffer; Annex-K fprintf_s is unavailable on Linux and macOS
    (void)fprintf(stderr, "05_backpressure: send %" PRIu64 ": %s\n", value,
                  mpmc_shm_strerror(status));
    return -1;
  }
  return 0;
}

static int receive_value(mpmc_shm *channel, uint64_t expected) {
  mpmc_shm_message message;
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
  memset(&message, 0, sizeof(message));
  mpmc_shm_status status = mpmc_shm_try_recv(channel, &message);
  if (status != MPMC_SHM_OK) {
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): writes one fixed-format diagnostic to a stdio stream, not a caller buffer; Annex-K fprintf_s is unavailable on Linux and macOS
    (void)fprintf(stderr, "05_backpressure: receive %" PRIu64 ": %s\n",
                  expected, mpmc_shm_strerror(status));
    return -1;
  }

  payload received;
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
  memset(&received, 0, sizeof(received));
  int result = 0;
  if (message.len != (uint64_t)sizeof(received)) {
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): writes one fixed-format diagnostic to a stdio stream, not a caller buffer; Annex-K fprintf_s is unavailable on Linux and macOS
    (void)fprintf(
        stderr, "05_backpressure: receive %" PRIu64 " has length %" PRIu64 "\n",
        expected, message.len);
    result = -1;
  } else {
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
    memcpy(&received, message.data, sizeof(received));
  }
  status = mpmc_shm_release(channel, &message);
  if (status != MPMC_SHM_OK) {
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): writes one fixed-format diagnostic to a stdio stream, not a caller buffer; Annex-K fprintf_s is unavailable on Linux and macOS
    (void)fprintf(stderr, "05_backpressure: release %" PRIu64 ": %s\n",
                  expected, mpmc_shm_strerror(status));
    return -1;
  }
  if (result != 0) {
    return -1;
  }
  if (received.sequence != expected ||
      received.stamp != expected * UINT64_C(1000)) {
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): writes one fixed-format diagnostic to a stdio stream, not a caller buffer; Annex-K fprintf_s is unavailable on Linux and macOS
    (void)fprintf(stderr,
                  "05_backpressure: expected %" PRIu64 ", got %" PRIu64 "\n",
                  expected, received.sequence);
    return -1;
  }
  return 0;
}

/* A retry loop with a deadline.  MPMC_SHM_TIMEOUT is this helper's verdict
 * when its own budget runs out; the library itself never blocks on send. */
static mpmc_shm_status send_with_deadline(mpmc_shm *channel,
                                          send_request request) {
  payload message;
  message.sequence = request.value;
  message.stamp = request.value * UINT64_C(1000);
  const uint64_t deadline = now_ms() + request.timeout_ms;
  unsigned attempts = 0;

  for (;;) {
    mpmc_shm_status status =
        mpmc_shm_send(channel, &message, (uint64_t)sizeof(message));
    if (status != MPMC_SHM_NO_BUFFER) {
      return status;
    }
    if (now_ms() >= deadline || ++attempts > request.timeout_ms) {
      return MPMC_SHM_TIMEOUT;
    }
    sleep_ms(1);
  }
}

static int check_full_send(mpmc_shm *channel) {
  /* Explicit backpressure: fill, observe the immediate failure, drain. */
  for (uint64_t i = 0; i < SLOTS; ++i) {
    if (send_value(channel, i) != 0) {
      return -1;
    }
  }
  payload rejected;
  rejected.sequence = REJECTED_SEQUENCE;
  rejected.stamp = REJECTED_SEQUENCE;
  const mpmc_shm_status status =
      mpmc_shm_send(channel, &rejected, (uint64_t)sizeof(rejected));
  if (status != MPMC_SHM_NO_BUFFER) {
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): writes one fixed-format diagnostic to a stdio stream, not a caller buffer; Annex-K fprintf_s is unavailable on Linux and macOS
    (void)fprintf(stderr,
                  "05_backpressure: full-channel send returned %s, "
                  "expected MPMC_SHM_NO_BUFFER\n",
                  mpmc_shm_strerror(status));
    return -1;
  }
  return 0;
}

static int check_full_reserve(mpmc_shm *channel) {
  void *buffer = NULL;
  uint64_t capacity = 0;
  mpmc_shm_ticket ticket;
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
  memset(&ticket, 0, sizeof(ticket));
  const mpmc_shm_status status =
      mpmc_shm_try_reserve(channel, &buffer, &capacity, &ticket);
  if (status != MPMC_SHM_NO_BUFFER) {
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): writes one fixed-format diagnostic to a stdio stream, not a caller buffer; Annex-K fprintf_s is unavailable on Linux and macOS
    (void)fprintf(stderr, "05_backpressure: full-channel reserve returned %s\n",
                  mpmc_shm_strerror(status));
    if (status == MPMC_SHM_OK) {
      (void)mpmc_shm_cancel(channel, &ticket);
    }
    return -1;
  }
  puts("05_backpressure: full after 8 sends; send/reserve returned "
       "MPMC_SHM_NO_BUFFER without blocking");
  return 0;
}

static int check_drain_refill(mpmc_shm *channel) {
  for (uint64_t i = 0; i < 4; ++i) {
    if (receive_value(channel, i) != 0) {
      return -1;
    }
  }
  for (uint64_t i = SLOTS; i < SLOTS + 4; ++i) {
    if (send_value(channel, i) != 0) {
      return -1;
    }
  }
  for (uint64_t i = 4; i < SLOTS + 4; ++i) {
    if (receive_value(channel, i) != 0) {
      return -1;
    }
  }
  return 0;
}

static int check_retry_timeout(mpmc_shm *channel) {
  /* Retry loop: without a consumer, waiting cannot make room. */
  for (uint64_t i = 0; i < SLOTS; ++i) {
    if (send_value(channel, BASE_SEQUENCE + i) != 0) {
      return -1;
    }
  }
  const mpmc_shm_status status = send_with_deadline(
      channel, (send_request){.value = 1000, .timeout_ms = RETRY_MS});
  if (status != MPMC_SHM_TIMEOUT) {
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): writes one fixed-format diagnostic to a stdio stream, not a caller buffer; Annex-K fprintf_s is unavailable on Linux and macOS
    (void)fprintf(stderr,
                  "05_backpressure: retry loop returned %s, "
                  "expected the helper's timeout\n",
                  mpmc_shm_strerror(status));
    return -1;
  }
  printf("05_backpressure: retry loop gave up after %u ms with no consumer; "
         "draining a slot frees capacity\n",
         RETRY_MS);
  return 0;
}

static int check_drain_capacity(mpmc_shm *channel) {
  if (receive_value(channel, BASE_SEQUENCE) != 0) {
    return -1;
  }
  if (send_value(channel, LAST_SEQUENCE) != 0) {
    return -1;
  }
  for (uint64_t expected = FIRST_DRAINED_SEQUENCE; expected <= LAST_SEQUENCE;
       ++expected) {
    if (receive_value(channel, expected) != 0) {
      return -1;
    }
  }
  return 0;
}

static int check_remove_live(mpmc_shm *channel, const char *name,
                             mpmc_shm_status *error) {
  /* Removal with a live handle retires the object; operations observe it. */
  const mpmc_shm_status removed = mpmc_shm_remove(name, error);
  if (removed != MPMC_SHM_OK) {
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): writes one fixed-format diagnostic to a stdio stream, not a caller buffer; Annex-K fprintf_s is unavailable on Linux and macOS
    (void)fprintf(stderr, "05_backpressure: remove while live: %s\n",
                  mpmc_shm_strerror(removed));
    return -1;
  }
  payload late;
  late.sequence = LATE_SEQUENCE;
  late.stamp = LATE_SEQUENCE;
  const mpmc_shm_status status =
      mpmc_shm_send(channel, &late, (uint64_t)sizeof(late));
  if (status != MPMC_SHM_REMOVED) {
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): writes one fixed-format diagnostic to a stdio stream, not a caller buffer; Annex-K fprintf_s is unavailable on Linux and macOS
    (void)fprintf(stderr, "05_backpressure: send after remove: %s\n",
                  mpmc_shm_strerror(status));
    return -1;
  }
  return 0;
}

static int check_reserve_after_remove(mpmc_shm *channel) {
  void *buffer = NULL;
  uint64_t capacity = 0;
  mpmc_shm_ticket ticket;
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
  memset(&ticket, 0, sizeof(ticket));
  const mpmc_shm_status status =
      mpmc_shm_try_reserve(channel, &buffer, &capacity, &ticket);
  if (status != MPMC_SHM_REMOVED) {
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): writes one fixed-format diagnostic to a stdio stream, not a caller buffer; Annex-K fprintf_s is unavailable on Linux and macOS
    (void)fprintf(stderr, "05_backpressure: reserve after remove: %s\n",
                  mpmc_shm_strerror(status));
    if (status == MPMC_SHM_OK) {
      (void)mpmc_shm_cancel(channel, &ticket);
    }
    return -1;
  }
  return 0;
}

static int check_receive_after_remove(mpmc_shm *channel) {
  mpmc_shm_message message;
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
  memset(&message, 0, sizeof(message));
  const mpmc_shm_status status = mpmc_shm_try_recv(channel, &message);
  if (status != MPMC_SHM_REMOVED) {
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): writes one fixed-format diagnostic to a stdio stream, not a caller buffer; Annex-K fprintf_s is unavailable on Linux and macOS
    (void)fprintf(stderr, "05_backpressure: receive after remove: %s\n",
                  mpmc_shm_strerror(status));
    if (status == MPMC_SHM_OK) {
      (void)mpmc_shm_release(channel, &message);
    }
    return -1;
  }
  return 0;
}

static int run_scenarios(mpmc_shm *channel, const char *name,
                         mpmc_shm_status *error) {
  if (check_full_send(channel) != 0 || check_full_reserve(channel) != 0 ||
      check_drain_refill(channel) != 0 || check_retry_timeout(channel) != 0 ||
      check_drain_capacity(channel) != 0 ||
      check_remove_live(channel, name, error) != 0 ||
      check_reserve_after_remove(channel) != 0 ||
      check_receive_after_remove(channel) != 0) {
    return -1;
  }
  return 0;
}

int main(void) {
  char name[NAME_BYTES];
  if (make_name(name, sizeof(name)) != 0) {
    (void)fputs("05_backpressure: could not build a unique channel name\n",
                stderr);
    return 1;
  }

  mpmc_shm_config config = make_config();
  mpmc_shm_status error = MPMC_SHM_OK;
  mpmc_shm *channel = mpmc_shm_connect(name, &config, &error);
  if (channel == NULL) {
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): writes one fixed-format diagnostic to a stdio stream, not a caller buffer; Annex-K fprintf_s is unavailable on Linux and macOS
    (void)fprintf(stderr, "05_backpressure: connect %s failed: %s\n", name,
                  mpmc_shm_strerror(error));
    (void)mpmc_shm_remove(name, NULL);
    return 1;
  }

  int result = run_scenarios(channel, name, &error) == 0 ? 0 : 1;

  mpmc_shm_close(channel);
  const mpmc_shm_status cleanup = mpmc_shm_remove(name, NULL);
  if (result == 0 && cleanup != MPMC_SHM_NOT_FOUND) {
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): writes one fixed-format diagnostic to a stdio stream, not a caller buffer; Annex-K fprintf_s is unavailable on Linux and macOS
    (void)fprintf(stderr, "05_backpressure: cleanup remove returned %s\n",
                  mpmc_shm_strerror(cleanup));
    result = 1;
  }

  if (result != 0) {
    return 1;
  }
  puts("05_backpressure: ok (NO_BUFFER, retry vs explicit drain, and "
       "remove cleanup verified)");
  return 0;
}
