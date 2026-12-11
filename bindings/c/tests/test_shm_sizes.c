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
 * Cross-process 1P1C correctness at three slot sizes (64 B, 4 KiB, 1 MiB).
 *
 * The parent sends complete-slot patterned messages; the child receives in
 * publication order and verifies every byte before releasing the slot.  This
 * exercises the real IPC atomic backend and the free/data queue handoffs at
 * payload sizes that cross cache-line, page, and large-copy boundaries.
 */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE 1
#endif

#include "mpmc/shm.h"

#include "test_shm_util.h"
#include "test_util.h"

#include <inttypes.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
// NOLINTNEXTLINE(misc-include-cleaner): macOS SDK model: <sys/types.h> provides pid_t/ssize_t/off_t it cannot map
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

enum {
  PATTERN_SHIFT = 8U,
  SPIN_LIMIT = 50000000UL,
  NAME_BYTES = 96,
  GEOMETRY_SLOTS = 16,
};

typedef struct size_case {
  uint64_t slot_size;
  uint64_t count;
} size_case;

typedef struct payload_request {
  uint64_t len;
  uint64_t sequence;
} payload_request;

typedef struct consume_spec {
  uint64_t count;
  int ready_fd;
} consume_spec;

typedef struct produce_spec {
  uint64_t slot_size;
  uint64_t count;
} produce_spec;

static uint8_t pattern_byte(uint64_t sequence, uint64_t offset) {
  return (uint8_t)((sequence * UINT64_C(131)) ^ (offset * UINT64_C(17)) ^
                   (offset >> (unsigned)PATTERN_SHIFT));
}

static void fill_payload(uint8_t *bytes, payload_request request) {
  for (uint64_t i = 0; i < request.len; ++i) {
    bytes[i] = pattern_byte(request.sequence, i);
  }
}

static int check_payload(const uint8_t *bytes, payload_request request) {
  for (uint64_t i = 0; i < request.len; ++i) {
    if (bytes[i] != pattern_byte(request.sequence, i)) {
      return 0;
    }
  }
  return 1;
}

static int child_consume(mpmc_shm *inherited, const char *name,
                         const mpmc_shm_config *cfg, consume_spec spec) {
  mpmc_shm_close(inherited);

  mpmc_shm_status err = MPMC_SHM_OK;
  mpmc_shm *channel = mpmc_shm_connect(name, cfg, &err);
  if (channel == NULL) {
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): writes one fixed-format diagnostic to a stdio stream, not a caller buffer; Annex-K fprintf_s is unavailable on Linux and macOS
    (void)fprintf(stderr, "child: connect failed: %s\n",
                  mpmc_shm_strerror(err));
    return 1;
  }
  uint8_t ready = 1;
  if (write(spec.ready_fd, &ready, 1) != 1) {
    mpmc_shm_close(channel);
    return 1;
  }
  close(spec.ready_fd);

  for (uint64_t i = 0; i < spec.count; ++i) {
    mpmc_shm_message msg;
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
    memset(&msg, 0, sizeof(msg));
    unsigned long spins = 0;
    for (;;) {
      mpmc_shm_status status = mpmc_shm_try_recv(channel, &msg);
      if (status == MPMC_SHM_OK) {
        break;
      }
      if (status != MPMC_SHM_EMPTY) {
        // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): writes one fixed-format diagnostic to a stdio stream, not a caller buffer; Annex-K fprintf_s is unavailable on Linux and macOS
        (void)fprintf(stderr, "child: receive %" PRIu64 " failed: %s\n", i,
                      mpmc_shm_strerror(status));
        mpmc_shm_close(channel);
        return 1;
      }
      if (++spins > SPIN_LIMIT) {
        // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): writes one fixed-format diagnostic to a stdio stream, not a caller buffer; Annex-K fprintf_s is unavailable on Linux and macOS
        (void)fprintf(stderr, "child: timed out at %" PRIu64 "\n", i);
        mpmc_shm_close(channel);
        return 1;
      }
      sched_yield();
    }
    if (msg.len != cfg->slot_size ||
        !check_payload(msg.data, (payload_request){cfg->slot_size, i})) {
      // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): writes one fixed-format diagnostic to a stdio stream, not a caller buffer; Annex-K fprintf_s is unavailable on Linux and macOS
      (void)fprintf(stderr, "child: payload mismatch at %" PRIu64 "\n", i);
      mpmc_shm_close(channel);
      return 1;
    }
    if (mpmc_shm_release(channel, &msg) != MPMC_SHM_OK) {
      // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): writes one fixed-format diagnostic to a stdio stream, not a caller buffer; Annex-K fprintf_s is unavailable on Linux and macOS
      (void)fprintf(stderr, "child: release %" PRIu64 " failed\n", i);
      mpmc_shm_close(channel);
      return 1;
    }
  }

  {
    mpmc_shm_message msg;
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
    memset(&msg, 0, sizeof(msg));
    if (mpmc_shm_try_recv(channel, &msg) != MPMC_SHM_EMPTY) {
      (void)fputs("child: unexpected extra message\n", stderr);
      mpmc_shm_close(channel);
      return 1;
    }
  }
  mpmc_shm_close(channel);
  return 0;
}

static int parent_produce(mpmc_shm *channel, uint8_t *buffer,
                          produce_spec spec) {
  for (uint64_t i = 0; i < spec.count; ++i) {
    fill_payload(buffer, (payload_request){spec.slot_size, i});
    for (;;) {
      mpmc_shm_status status = mpmc_shm_send(channel, buffer, spec.slot_size);
      if (status == MPMC_SHM_OK) {
        break;
      }
      if (status != MPMC_SHM_NO_BUFFER) {
        // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): writes one fixed-format diagnostic to a stdio stream, not a caller buffer; Annex-K fprintf_s is unavailable on Linux and macOS
        (void)fprintf(stderr, "parent: send %" PRIu64 " failed: %s\n", i,
                      mpmc_shm_strerror(status));
        return 1;
      }
      sched_yield();
    }
  }
  return 0;
}

static int open_size_case(const char *name, const size_case *test,
                          mpmc_shm_config *cfg, mpmc_shm **parent,
                          uint8_t **buffer) {
  mpmc_shm_status err = MPMC_SHM_OK;
  *parent = mpmc_shm_connect(name, cfg, &err);
  CHECK(*parent != NULL);
  if (*parent == NULL) {
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): writes one fixed-format diagnostic to a stdio stream, not a caller buffer; Annex-K fprintf_s is unavailable on Linux and macOS
    (void)fprintf(stderr, "parent: connect %" PRIu64 " failed: %s\n",
                  test->slot_size, mpmc_shm_strerror(err));
    return 1;
  }
  *buffer = (uint8_t *)malloc((size_t)test->slot_size);
  CHECK(*buffer != NULL);
  if (*buffer == NULL) {
    mpmc_shm_close(*parent);
    (void)mpmc_shm_remove(name, NULL);
    return 1;
  }
  return 0;
}

static void run_size_handshake(mpmc_shm *parent, uint8_t *buffer,
                               const size_case *test, int *ready_pipe) {
  close(ready_pipe[1]);
  uint8_t ready = 0;
  // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <sys/types.h> to ssize_t
  ssize_t got = read(ready_pipe[0], &ready, 1);
  close(ready_pipe[0]);
  const int handshake_ok = got == 1 && ready == 1;
  int produced = 0;
  if (handshake_ok) {
    produced = parent_produce(parent, buffer,
                              (produce_spec){test->slot_size, test->count});
  }
  CHECK(handshake_ok);
  CHECK(produced == 0);
}

// NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <sys/types.h> to pid_t
static void finish_size_case(pid_t pid, mpmc_shm *parent, uint8_t *buffer,
                             const char *name) {
  int child_status = 0;
  const pid_t waited = waitpid(pid, &child_status, 0);
  const int child_ok =
      WIFEXITED(child_status) && WEXITSTATUS(child_status) == 0;
  free(buffer);
  mpmc_shm_close(parent);
  (void)mpmc_shm_remove(name, NULL);
  CHECK(waited == pid);
  CHECK(child_ok);
}

static void run_case(const size_case *test) {
  char name[NAME_BYTES];
  mpmc_test_format(name, sizeof(name), "shm-sizes-%ld-%" PRIu64, (long)getpid(),
                   test->slot_size);
  mpmc_shm_config cfg =
      mpmc_test_config((mpmc_test_geometry){GEOMETRY_SLOTS, test->slot_size});
  mpmc_shm *parent = NULL;
  uint8_t *buffer = NULL;
  if (open_size_case(name, test, &cfg, &parent, &buffer) != 0) {
    return;
  }

  int ready_pipe[2];
  CHECK(pipe(ready_pipe) == 0);
  if (failures != 0) {
    free(buffer);
    mpmc_shm_close(parent);
    (void)mpmc_shm_remove(name, NULL);
    return;
  }
  // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <sys/types.h> to pid_t
  pid_t pid = fork();
  CHECK(pid >= 0);
  if (pid < 0) {
    close(ready_pipe[0]);
    close(ready_pipe[1]);
    free(buffer);
    mpmc_shm_close(parent);
    (void)mpmc_shm_remove(name, NULL);
    return;
  }
  if (pid == 0) {
    close(ready_pipe[0]);
    int result = child_consume(parent, name, &cfg,
                               (consume_spec){test->count, ready_pipe[1]});
    _exit(result);
  }

  run_size_handshake(parent, buffer, test, ready_pipe);
  finish_size_case(pid, parent, buffer, name);
}

int main(void) {
  static const size_case cases[] = {
      {64, 5000},
      {4096, 2000},
      {UINT64_C(1) << 20U, 200},
  };
  for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
    run_case(&cases[i]);
  }
  if (failures != 0) {
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): writes one fixed-format diagnostic to a stdio stream, not a caller buffer; Annex-K fprintf_s is unavailable on Linux and macOS
    (void)fprintf(stderr, "%d shm size failure(s)\n", failures);
    return 1;
  }
  puts("shm_sizes: ok");
  return 0;
}
