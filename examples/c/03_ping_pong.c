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
 * 03_ping_pong -- two-process shared-memory ping-pong.
 *
 * Scenario: a parent process creates two named channels (one for requests,
 * one for replies), forks, and the child attaches to both.  They exchange
 * 100 request/reply pairs; every receive has a wall-clock deadline and
 * treats MPMC_SHM_EMPTY as "sleep briefly and retry".  Two channels keep
 * the directions separate, so neither peer can consume its own message.
 *
 * The channel names are ASCII and contain the PID plus a CLOCK_MONOTONIC
 * nonce, so concurrent runs and reruns cannot collide.  Both peers declare
 * MPMC_SHM_PEERS_SAME_UID.  The inherited handles are not usable after
 * fork: the single-threaded child closes them (which only drops the
 * inherited mappings and descriptors) and connects again.
 *
 * All failures print a reason, close both channels, and remove both shared
 * objects; the process exits nonzero.  The last close normally unlinks an
 * object, so the final remove is expected to report MPMC_SHM_NOT_FOUND and
 * is deliberately treated as success.
 *
 * Run:  bazel test //examples/c:03_ping_pong --test_output=all
 *   or: bazel run //examples/c:03_ping_pong
 */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE 1
#endif

#include "mpmc/shm.h"

#include <errno.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
// NOLINTNEXTLINE(misc-include-cleaner): macOS SDK model: <sys/types.h> provides pid_t/ssize_t/off_t it cannot map
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

enum {
  ROUNDS = 100U,
  TEXT_BYTES = 48,
  NAME_BYTES = 96,
  SLOTS = 8,
  POLL_LIMIT = 10000U,
  PATH_BYTES = 128,
  MS_PER_SECOND = 1000,
  NS_PER_MS = 1000000L,
};
#define SLOT_SIZE UINT64_C(64)
#define WAIT_MS UINT64_C(3000)

/* `strerror` returns a pointer into a process-global buffer, so concurrent
 * diagnostic paths can overwrite each other's text.  `strerror_r` fills the
 * caller's buffer; glibc returns char* under _GNU_SOURCE and int otherwise. */
static const char *error_text(int error, char *buffer, size_t size) {
#if defined(__GLIBC__) && defined(_GNU_SOURCE)
  const char *text = strerror_r(error, buffer, size);
  if (text != buffer) {
    int written = snprintf(buffer, size, "%s", text);
    if (written < 0 || (size_t)written >= size) {
      return "error text truncated";
    }
  }
  return buffer;
#else
  // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <string.h> to strerror_r
  if (strerror_r(error, buffer, size) != 0) {
    int written = snprintf(buffer, size, "errno %d", error);
    if (written < 0 || (size_t)written >= size) {
      return "error text truncated";
    }
  }
  return buffer;
#endif
}

enum { KIND_PING = 1, KIND_PONG = 2 };

typedef struct wire_message {
  uint32_t kind;
  uint32_t round;
  uint64_t sequence;
  uint8_t text[TEXT_BYTES];
} wire_message;

_Static_assert(sizeof(wire_message) == SLOT_SIZE,
               "wire message must fit exactly one slot");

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

static int make_names(char *request, size_t request_capacity, char *reply,
                      size_t reply_capacity) {
  struct timespec wait_time;
  if (clock_gettime(CLOCK_MONOTONIC, &wait_time) != 0) {
    return -1;
  }
  const uint64_t nonce = (uint64_t)wait_time.tv_sec * UINT64_C(1000000000) +
                         (uint64_t)wait_time.tv_nsec;
  char base[NAME_BYTES];
  int written = snprintf(base, sizeof(base), "mpmc-pingpong-%ld-%016" PRIx64,
                         (long)getpid(), nonce);
  if (written < 0 || (size_t)written >= sizeof(base)) {
    return -1;
  }

  written = snprintf(request, request_capacity, "%s-req", base);
  if (written < 0 || (size_t)written >= request_capacity ||
      (size_t)written > MPMC_SHM_NAME_MAX) {
    return -1;
  }
  written = snprintf(reply, reply_capacity, "%s-rsp", base);
  if (written < 0 || (size_t)written >= reply_capacity ||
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

static void fill_text(uint8_t *text, size_t capacity, const char *word,
                      uint32_t round) {
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
  memset(text, 0, capacity);
  int written = snprintf((char *)text, capacity, "%s %u", word, round);
  if (written < 0 || (size_t)written >= capacity) {
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
    memset(text, 0, capacity);
  }
}

static int check_text(const wire_message *message, const char *word) {
  uint8_t expected[TEXT_BYTES];
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
  memset(expected, 0, sizeof(expected));
  int written = snprintf((char *)expected, sizeof(expected), "%s %u", word,
                         message->round);
  if (written < 0 || (size_t)written >= sizeof(expected)) {
    return 0;
  }
  return memcmp(message->text, expected, sizeof(expected)) == 0;
}

static int send_message(mpmc_shm *channel, const wire_message *message,
                        const char *role) {
  for (unsigned attempt = 0; attempt < POLL_LIMIT; ++attempt) {
    mpmc_shm_status status =
        mpmc_shm_send(channel, message, (uint64_t)sizeof(*message));
    if (status == MPMC_SHM_OK) {
      return 0;
    }
    if (status != MPMC_SHM_NO_BUFFER) {
      // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): writes one fixed-format diagnostic to a stdio stream, not a caller buffer; Annex-K fprintf_s is unavailable on Linux and macOS
      (void)fprintf(stderr, "%s: send failed: %s\n", role,
                    mpmc_shm_strerror(status));
      return -1;
    }
    sleep_ms(1); /* full: one message is in flight, so this is transient */
  }
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): writes one fixed-format diagnostic to a stdio stream, not a caller buffer; Annex-K fprintf_s is unavailable on Linux and macOS
  (void)fprintf(stderr, "%s: send timed out waiting for free capacity\n", role);
  return -1;
}

/* Receive one message of the expected kind and round before the deadline. */
static int receive_message(mpmc_shm *channel, uint32_t kind, uint32_t round,
                           wire_message *out, const char *role) {
  const uint64_t deadline = now_ms() + WAIT_MS;
  unsigned attempts = 0;

  for (;;) {
    mpmc_shm_message message;
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
    memset(&message, 0, sizeof(message));
    mpmc_shm_status status = mpmc_shm_try_recv(channel, &message);

    if (status == MPMC_SHM_OK) {
      int valid = 1;
      if (message.len != (uint64_t)sizeof(*out)) {
        // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): writes one fixed-format diagnostic to a stdio stream, not a caller buffer; Annex-K fprintf_s is unavailable on Linux and macOS
        (void)fprintf(stderr, "%s: bad message length %" PRIu64 "\n", role,
                      message.len);
        valid = 0;
      } else {
        // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
        memcpy(out, message.data, sizeof(*out));
      }
      status = mpmc_shm_release(channel, &message);
      if (status != MPMC_SHM_OK) {
        // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): writes one fixed-format diagnostic to a stdio stream, not a caller buffer; Annex-K fprintf_s is unavailable on Linux and macOS
        (void)fprintf(stderr, "%s: release failed: %s\n", role,
                      mpmc_shm_strerror(status));
        return -1;
      }
      if (!valid) {
        return -1;
      }
      if (out->kind != kind || out->round != round) {
        // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): writes one fixed-format diagnostic to a stdio stream, not a caller buffer; Annex-K fprintf_s is unavailable on Linux and macOS
        (void)fprintf(stderr, "%s: unexpected message kind %u round %u\n", role,
                      out->kind, out->round);
        return -1;
      }
      return 0;
    }

    if (status != MPMC_SHM_EMPTY) {
      // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): writes one fixed-format diagnostic to a stdio stream, not a caller buffer; Annex-K fprintf_s is unavailable on Linux and macOS
      (void)fprintf(stderr, "%s: receive failed: %s\n", role,
                    mpmc_shm_strerror(status));
      return -1;
    }
    if (now_ms() >= deadline || ++attempts > POLL_LIMIT) {
      // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): writes one fixed-format diagnostic to a stdio stream, not a caller buffer; Annex-K fprintf_s is unavailable on Linux and macOS
      (void)fprintf(stderr, "%s: timed out waiting for %s round %u\n", role,
                    kind == KIND_PING ? "ping" : "pong", round);
      return -1;
    }
    sleep_ms(1);
  }
}

static int child_run(const char *request_name, const char *reply_name,
                     const mpmc_shm_config *config) {
  mpmc_shm_status error = MPMC_SHM_OK;
  mpmc_shm *requests = mpmc_shm_connect(request_name, config, &error);
  if (requests == NULL) {
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): writes one fixed-format diagnostic to a stdio stream, not a caller buffer; Annex-K fprintf_s is unavailable on Linux and macOS
    (void)fprintf(stderr, "pingpong child: connect %s failed: %s\n",
                  request_name, mpmc_shm_strerror(error));
    return 2;
  }
  mpmc_shm *replies = mpmc_shm_connect(reply_name, config, &error);
  if (replies == NULL) {
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): writes one fixed-format diagnostic to a stdio stream, not a caller buffer; Annex-K fprintf_s is unavailable on Linux and macOS
    (void)fprintf(stderr, "pingpong child: connect %s failed: %s\n", reply_name,
                  mpmc_shm_strerror(error));
    mpmc_shm_close(requests);
    return 2;
  }

  int result = 0;
  for (uint32_t round = 0; round < ROUNDS && result == 0; ++round) {
    wire_message ping;
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
    memset(&ping, 0, sizeof(ping));
    if (receive_message(requests, KIND_PING, round, &ping, "pingpong child") !=
        0) {
      result = 3;
      break;
    }
    if (!check_text(&ping, "ping")) {
      // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): writes one fixed-format diagnostic to a stdio stream, not a caller buffer; Annex-K fprintf_s is unavailable on Linux and macOS
      (void)fprintf(stderr, "pingpong child: corrupted ping text in round %u\n",
                    round);
      result = 3;
      break;
    }

    wire_message pong;
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
    memset(&pong, 0, sizeof(pong));
    pong.kind = KIND_PONG;
    pong.round = round;
    pong.sequence = ping.sequence + 1;
    fill_text(pong.text, sizeof(pong.text), "pong", round);
    if (send_message(replies, &pong, "pingpong child") != 0) {
      result = 4;
    }
  }

  mpmc_shm_close(replies);
  mpmc_shm_close(requests);
  return result;
}

int main(void) {
  char request_name[PATH_BYTES];
  char reply_name[PATH_BYTES];
  if (make_names(request_name, sizeof(request_name), reply_name,
                 sizeof(reply_name)) != 0) {
    (void)fputs("03_ping_pong: could not build unique channel names\n", stderr);
    return 1;
  }

  mpmc_shm_config config = make_config();
  mpmc_shm_status error = MPMC_SHM_OK;
  mpmc_shm *requests = mpmc_shm_connect(request_name, &config, &error);
  if (requests == NULL) {
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): writes one fixed-format diagnostic to a stdio stream, not a caller buffer; Annex-K fprintf_s is unavailable on Linux and macOS
    (void)fprintf(stderr, "03_ping_pong: connect %s failed: %s\n", request_name,
                  mpmc_shm_strerror(error));
    (void)mpmc_shm_remove(request_name, NULL);
    (void)mpmc_shm_remove(reply_name, NULL);
    return 1;
  }
  mpmc_shm *replies = mpmc_shm_connect(reply_name, &config, &error);
  if (replies == NULL) {
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): writes one fixed-format diagnostic to a stdio stream, not a caller buffer; Annex-K fprintf_s is unavailable on Linux and macOS
    (void)fprintf(stderr, "03_ping_pong: connect %s failed: %s\n", reply_name,
                  mpmc_shm_strerror(error));
    mpmc_shm_close(requests);
    (void)mpmc_shm_remove(request_name, NULL);
    (void)mpmc_shm_remove(reply_name, NULL);
    return 1;
  }

  // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <sys/types.h> to pid_t
  pid_t pid = fork();
  if (pid < 0) {
    char error_buffer[PATH_BYTES];
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): writes one fixed-format diagnostic to a stdio stream, not a caller buffer; Annex-K fprintf_s is unavailable on Linux and macOS
    (void)fprintf(stderr, "03_ping_pong: fork failed: %s\n",
                  error_text(errno, error_buffer, sizeof(error_buffer)));
    mpmc_shm_close(replies);
    mpmc_shm_close(requests);
    (void)mpmc_shm_remove(request_name, NULL);
    (void)mpmc_shm_remove(reply_name, NULL);
    return 1;
  }
  if (pid == 0) {
    /* Single-threaded child: drop the parent's inherited handles, then
     * attach to the live generations as an independent peer. */
    mpmc_shm_close(replies);
    mpmc_shm_close(requests);
    _exit(child_run(request_name, reply_name, &config));
  }

  int result = 0;
  for (uint32_t round = 0; round < ROUNDS && result == 0; ++round) {
    wire_message ping;
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
    memset(&ping, 0, sizeof(ping));
    ping.kind = KIND_PING;
    ping.round = round;
    ping.sequence = (uint64_t)round * UINT64_C(0x100000000) + 1;
    fill_text(ping.text, sizeof(ping.text), "ping", round);

    if (send_message(requests, &ping, "pingpong parent") != 0) {
      result = 1;
      break;
    }

    wire_message pong;
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
    memset(&pong, 0, sizeof(pong));
    if (receive_message(replies, KIND_PONG, round, &pong, "pingpong parent") !=
        0) {
      result = 1;
      break;
    }
    if (!check_text(&pong, "pong")) {
      // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): writes one fixed-format diagnostic to a stdio stream, not a caller buffer; Annex-K fprintf_s is unavailable on Linux and macOS
      (void)fprintf(
          stderr, "pingpong parent: corrupted pong text in round %u\n", round);
      result = 1;
      break;
    }
    if (pong.sequence != ping.sequence + 1) {
      // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): writes one fixed-format diagnostic to a stdio stream, not a caller buffer; Annex-K fprintf_s is unavailable on Linux and macOS
      (void)fprintf(stderr, "pingpong parent: sequence mismatch in round %u\n",
                    round);
      result = 1;
      break;
    }
  }

  int child_status = 0;
  pid_t waited = -1;
  do {
    waited = waitpid(pid, &child_status, 0);
  } while (waited < 0 && errno == EINTR);
  if (waited != pid) {
    char error_buffer[PATH_BYTES];
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): writes one fixed-format diagnostic to a stdio stream, not a caller buffer; Annex-K fprintf_s is unavailable on Linux and macOS
    (void)fprintf(stderr, "03_ping_pong: waitpid failed: %s\n",
                  error_text(errno, error_buffer, sizeof(error_buffer)));
    result = 1;
  } else if (!WIFEXITED(child_status) || WEXITSTATUS(child_status) != 0) {
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): writes one fixed-format diagnostic to a stdio stream, not a caller buffer; Annex-K fprintf_s is unavailable on Linux and macOS
    (void)fprintf(stderr, "pingpong parent: child exited with status %d\n",
                  WIFEXITED(child_status) ? WEXITSTATUS(child_status) : -1);
    result = 1;
  }

  mpmc_shm_close(replies);
  mpmc_shm_close(requests);
  (void)mpmc_shm_remove(request_name, NULL); /* NOT_FOUND: already gone */
  (void)mpmc_shm_remove(reply_name, NULL);

  if (result != 0) {
    return 1;
  }
  printf("03_ping_pong: ok (%u round trips between parent %ld and child)\n",
         ROUNDS, (long)getpid());
  return 0;
}
