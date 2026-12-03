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
#define RETRY_MS 25u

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
  struct timespec ts;
  // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <time.h> to CLOCK_MONOTONIC
  if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
    return 0;
  }
  return (uint64_t)ts.tv_sec * UINT64_C(1000) +
         (uint64_t)ts.tv_nsec / UINT64_C(1000000);
}

static void sleep_ms(long milliseconds) {
  struct timespec delay;
  delay.tv_sec = milliseconds / 1000;
  delay.tv_nsec = (milliseconds % 1000) * 1000000L;
  // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <time.h> to nanosleep
  (void)nanosleep(&delay, NULL);
}

static int make_name(char *out, size_t capacity) {
  struct timespec ts;
  // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <time.h> to CLOCK_REALTIME
  if (clock_gettime(CLOCK_REALTIME, &ts) != 0) {
    return -1;
  }
  const uint64_t nonce =
      (uint64_t)ts.tv_sec * UINT64_C(1000000000) + (uint64_t)ts.tv_nsec;
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): C11 Annex-K `_s` variants are unavailable on Linux and macOS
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
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): C11 Annex-K `_s` variants are unavailable on Linux and macOS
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
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): C11 Annex-K `_s` variants are unavailable on Linux and macOS
    (void)fprintf(stderr, "05_backpressure: send %" PRIu64 ": %s\n", value,
                  mpmc_shm_strerror(status));
    return -1;
  }
  return 0;
}

static int receive_value(mpmc_shm *channel, uint64_t expected) {
  mpmc_shm_message message;
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): C11 Annex-K `_s` variants are unavailable on Linux and macOS
  memset(&message, 0, sizeof(message));
  mpmc_shm_status status = mpmc_shm_try_recv(channel, &message);
  if (status != MPMC_SHM_OK) {
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): C11 Annex-K `_s` variants are unavailable on Linux and macOS
    (void)fprintf(stderr, "05_backpressure: receive %" PRIu64 ": %s\n",
                  expected, mpmc_shm_strerror(status));
    return -1;
  }

  payload received;
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): C11 Annex-K `_s` variants are unavailable on Linux and macOS
  memset(&received, 0, sizeof(received));
  int rc = 0;
  if (message.len != (uint64_t)sizeof(received)) {
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): C11 Annex-K `_s` variants are unavailable on Linux and macOS
    (void)fprintf(
        stderr, "05_backpressure: receive %" PRIu64 " has length %" PRIu64 "\n",
        expected, message.len);
    rc = -1;
  } else {
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): C11 Annex-K `_s` variants are unavailable on Linux and macOS
    memcpy(&received, message.data, sizeof(received));
  }
  status = mpmc_shm_release(channel, &message);
  if (status != MPMC_SHM_OK) {
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): C11 Annex-K `_s` variants are unavailable on Linux and macOS
    (void)fprintf(stderr, "05_backpressure: release %" PRIu64 ": %s\n",
                  expected, mpmc_shm_strerror(status));
    return -1;
  }
  if (rc != 0) {
    return -1;
  }
  if (received.sequence != expected ||
      received.stamp != expected * UINT64_C(1000)) {
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): C11 Annex-K `_s` variants are unavailable on Linux and macOS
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

int main(void) {
  char name[128];
  if (make_name(name, sizeof(name)) != 0) {
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): C11 Annex-K `_s` variants are unavailable on Linux and macOS
    (void)fprintf(stderr,
                  "05_backpressure: could not build a unique channel name\n");
    return 1;
  }

  mpmc_shm_config config = make_config();
  mpmc_shm_status error = MPMC_SHM_OK;
  mpmc_shm *channel = mpmc_shm_connect(name, &config, &error);
  if (channel == NULL) {
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): C11 Annex-K `_s` variants are unavailable on Linux and macOS
    (void)fprintf(stderr, "05_backpressure: connect %s failed: %s\n", name,
                  mpmc_shm_strerror(error));
    (void)mpmc_shm_remove(name, NULL);
    return 1;
  }

  int rc = 0;

  /* Explicit backpressure: fill, observe the immediate failure, drain. */
  for (uint64_t i = 0; i < SLOTS; ++i) {
    if (send_value(channel, i) != 0) {
      rc = 1;
      goto done;
    }
  }
  {
    payload rejected;
    rejected.sequence = 99;
    rejected.stamp = 99;
    mpmc_shm_status status =
        mpmc_shm_send(channel, &rejected, (uint64_t)sizeof(rejected));
    if (status != MPMC_SHM_NO_BUFFER) {
      // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): C11 Annex-K `_s` variants are unavailable on Linux and macOS
      (void)fprintf(stderr,
                    "05_backpressure: full-channel send returned %s, "
                    "expected MPMC_SHM_NO_BUFFER\n",
                    mpmc_shm_strerror(status));
      rc = 1;
      goto done;
    }
  }
  {
    void *buffer = NULL;
    uint64_t capacity = 0;
    mpmc_shm_ticket ticket;
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): C11 Annex-K `_s` variants are unavailable on Linux and macOS
    memset(&ticket, 0, sizeof(ticket));
    mpmc_shm_status status =
        mpmc_shm_try_reserve(channel, &buffer, &capacity, &ticket);
    if (status != MPMC_SHM_NO_BUFFER) {
      // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): C11 Annex-K `_s` variants are unavailable on Linux and macOS
      (void)fprintf(stderr,
                    "05_backpressure: full-channel reserve returned %s\n",
                    mpmc_shm_strerror(status));
      if (status == MPMC_SHM_OK) {
        (void)mpmc_shm_cancel(channel, &ticket);
      }
      rc = 1;
      goto done;
    }
  }
  puts("05_backpressure: full after 8 sends; send/reserve returned "
       "MPMC_SHM_NO_BUFFER without blocking");

  for (uint64_t i = 0; i < 4; ++i) {
    if (receive_value(channel, i) != 0) {
      rc = 1;
      goto done;
    }
  }
  for (uint64_t i = SLOTS; i < SLOTS + 4; ++i) {
    if (send_value(channel, i) != 0) {
      rc = 1;
      goto done;
    }
  }
  for (uint64_t i = 4; i < SLOTS + 4; ++i) {
    if (receive_value(channel, i) != 0) {
      rc = 1;
      goto done;
    }
  }

  /* Retry loop: without a consumer, waiting cannot make room. */
  for (uint64_t i = 0; i < SLOTS; ++i) {
    if (send_value(channel, 100 + i) != 0) {
      rc = 1;
      goto done;
    }
  }
  {
    mpmc_shm_status status = send_with_deadline(
        channel, (send_request){.value = 1000, .timeout_ms = RETRY_MS});
    if (status != MPMC_SHM_TIMEOUT) {
      // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): C11 Annex-K `_s` variants are unavailable on Linux and macOS
      (void)fprintf(stderr,
                    "05_backpressure: retry loop returned %s, "
                    "expected the helper's timeout\n",
                    mpmc_shm_strerror(status));
      rc = 1;
      goto done;
    }
  }
  printf("05_backpressure: retry loop gave up after %u ms with no consumer; "
         "draining a slot frees capacity\n",
         RETRY_MS);

  if (receive_value(channel, 100) != 0) {
    rc = 1;
    goto done;
  }
  if (send_value(channel, 108) != 0) {
    rc = 1;
    goto done;
  }
  for (uint64_t expected = 101; expected <= 108; ++expected) {
    if (receive_value(channel, expected) != 0) {
      rc = 1;
      goto done;
    }
  }

  /* Removal with a live handle retires the object; operations observe it. */
  {
    mpmc_shm_status status = mpmc_shm_remove(name, &error);
    if (status != MPMC_SHM_OK) {
      // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): C11 Annex-K `_s` variants are unavailable on Linux and macOS
      (void)fprintf(stderr, "05_backpressure: remove while live: %s\n",
                    mpmc_shm_strerror(status));
      rc = 1;
      goto done;
    }
    payload late;
    late.sequence = 109;
    late.stamp = 109;
    status = mpmc_shm_send(channel, &late, (uint64_t)sizeof(late));
    if (status != MPMC_SHM_REMOVED) {
      // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): C11 Annex-K `_s` variants are unavailable on Linux and macOS
      (void)fprintf(stderr, "05_backpressure: send after remove: %s\n",
                    mpmc_shm_strerror(status));
      rc = 1;
      goto done;
    }
  }
  {
    void *buffer = NULL;
    uint64_t capacity = 0;
    mpmc_shm_ticket ticket;
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): C11 Annex-K `_s` variants are unavailable on Linux and macOS
    memset(&ticket, 0, sizeof(ticket));
    mpmc_shm_status status =
        mpmc_shm_try_reserve(channel, &buffer, &capacity, &ticket);
    if (status != MPMC_SHM_REMOVED) {
      // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): C11 Annex-K `_s` variants are unavailable on Linux and macOS
      (void)fprintf(stderr, "05_backpressure: reserve after remove: %s\n",
                    mpmc_shm_strerror(status));
      if (status == MPMC_SHM_OK) {
        (void)mpmc_shm_cancel(channel, &ticket);
      }
      rc = 1;
      goto done;
    }
  }
  {
    mpmc_shm_message message;
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): C11 Annex-K `_s` variants are unavailable on Linux and macOS
    memset(&message, 0, sizeof(message));
    mpmc_shm_status status = mpmc_shm_try_recv(channel, &message);
    if (status != MPMC_SHM_REMOVED) {
      // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): C11 Annex-K `_s` variants are unavailable on Linux and macOS
      (void)fprintf(stderr, "05_backpressure: receive after remove: %s\n",
                    mpmc_shm_strerror(status));
      if (status == MPMC_SHM_OK) {
        (void)mpmc_shm_release(channel, &message);
      }
      rc = 1;
      goto done;
    }
  }

done:
  mpmc_shm_close(channel);
  {
    mpmc_shm_status cleanup = mpmc_shm_remove(name, NULL);
    if (rc == 0 && cleanup != MPMC_SHM_NOT_FOUND) {
      // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): C11 Annex-K `_s` variants are unavailable on Linux and macOS
      (void)fprintf(stderr, "05_backpressure: cleanup remove returned %s\n",
                    mpmc_shm_strerror(cleanup));
      rc = 1;
    }
  }

  if (rc != 0) {
    return 1;
  }
  puts("05_backpressure: ok (NO_BUFFER, retry vs explicit drain, and "
       "remove cleanup verified)");
  return 0;
}
