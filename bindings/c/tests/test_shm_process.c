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
 * Two-process 1P1C shared-memory test.
 *
 * The child inherits a handle across fork.  It proves that inherited
 * operations return MPMC_SHM_FORKED, that the stale close only closes
 * inherited descriptors, and that a fresh connect in the child attaches to
 * the parent's live generation.  Payloads are checked byte-for-byte.
 */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE 1
#endif

#include "mpmc/shm.h"

// NOLINTNEXTLINE(misc-include-cleaner): macOS SDK model: <sys/types.h> provides pid_t/ssize_t/off_t it cannot map
#include <sys/types.h>
#include "test_shm_util.h"
#include "test_util.h"

#include <errno.h>
#include <inttypes.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#define MESSAGE_COUNT 5000u
#define PATTERN_BYTES 64u

typedef struct test_message {
  uint64_t sequence;
  uint8_t pattern[PATTERN_BYTES];
} test_message;

static void fill_message(test_message *message, uint64_t sequence) {
  message->sequence = sequence;
  for (uint64_t i = 0; i < PATTERN_BYTES; ++i) {
    message->pattern[i] = (uint8_t)(sequence + i * 17U);
  }
}

static int check_message(const test_message *message, uint64_t sequence) {
  test_message expected;
  fill_message(&expected, sequence);
  return memcmp(message, &expected, sizeof(expected)) == 0;
}

static int child_consume(mpmc_shm *inherited, const char *name,
                         mpmc_shm_config *cfg, int ready_fd,
                         mpmc_shm_ticket *inherited_ticket) {
  if (mpmc_shm_send(inherited, "x", 1) != MPMC_SHM_FORKED) {
    return 1;
  }
  {
    mpmc_shm_message msg;
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): C11 Annex-K `_s` variants are unavailable on Linux and macOS
    memset(&msg, 0, sizeof(msg));
    if (mpmc_shm_try_recv(inherited, &msg) != MPMC_SHM_FORKED) {
      return 1;
    }
  }
  if (mpmc_shm_publish(inherited, inherited_ticket, 0) != MPMC_SHM_FORKED) {
    return 1;
  }
  if (mpmc_shm_cancel(inherited, inherited_ticket) != MPMC_SHM_FORKED) {
    return 1;
  }
  {
    mpmc_shm_message fake;
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): C11 Annex-K `_s` variants are unavailable on Linux and macOS
    memset(&fake, 0, sizeof(fake));
    fake.owner = inherited;
    fake.slot = 0;
    if (mpmc_shm_release(inherited, &fake) != MPMC_SHM_FORKED) {
      return 1;
    }
    if (mpmc_shm_requeue(inherited, &fake) != MPMC_SHM_FORKED) {
      return 1;
    }
  }
  mpmc_shm_close(inherited);

  mpmc_shm_status err = MPMC_SHM_OK;
  mpmc_shm *ch = mpmc_shm_connect(name, cfg, &err);
  if (ch == NULL) {
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): C11 Annex-K `_s` variants are unavailable on Linux and macOS
    (void)fprintf(stderr, "child: connect failed: %s\n",
                  mpmc_shm_strerror(err));
    return 1;
  }
  uint8_t ready = 1;
  if (write(ready_fd, &ready, 1) != 1) {
    mpmc_shm_close(ch);
    return 1;
  }

  for (uint64_t i = 0; i < MESSAGE_COUNT; ++i) {
    mpmc_shm_message msg;
    mpmc_shm_status status;
    unsigned spins = 0;
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): C11 Annex-K `_s` variants are unavailable on Linux and macOS
    memset(&msg, 0, sizeof(msg));
    for (;;) {
      status = mpmc_shm_try_recv(ch, &msg);
      if (status == MPMC_SHM_OK) {
        break;
      }
      if (status != MPMC_SHM_EMPTY) {
        // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): C11 Annex-K `_s` variants are unavailable on Linux and macOS
        (void)fprintf(stderr, "child: receive %" PRIu64 " failed: %s\n", i,
                      mpmc_shm_strerror(status));
        mpmc_shm_close(ch);
        return 1;
      }
      if (++spins > 5000000U) {
        // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): C11 Annex-K `_s` variants are unavailable on Linux and macOS
        (void)fprintf(stderr, "child: timed out at %" PRIu64 "\n", i);
        mpmc_shm_close(ch);
        return 1;
      }
      sched_yield();
    }
    if (msg.len != sizeof(test_message) ||
        !check_message((const test_message *)msg.data, i)) {
      // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): C11 Annex-K `_s` variants are unavailable on Linux and macOS
      (void)fprintf(stderr, "child: payload mismatch at %" PRIu64 "\n", i);
      mpmc_shm_release(ch, &msg);
      mpmc_shm_close(ch);
      return 1;
    }
    if (mpmc_shm_release(ch, &msg) != MPMC_SHM_OK) {
      mpmc_shm_close(ch);
      return 1;
    }
  }
  {
    mpmc_shm_message msg;
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): C11 Annex-K `_s` variants are unavailable on Linux and macOS
    memset(&msg, 0, sizeof(msg));
    if (mpmc_shm_try_recv(ch, &msg) != MPMC_SHM_EMPTY) {
      mpmc_shm_close(ch);
      return 1;
    }
  }
  mpmc_shm_close(ch);
  return 0;
}

static int parent_produce(mpmc_shm *ch) {
  for (uint64_t i = 0; i < MESSAGE_COUNT; ++i) {
    test_message message;
    fill_message(&message, i);
    for (;;) {
      mpmc_shm_status status = mpmc_shm_send(ch, &message, sizeof(message));
      if (status == MPMC_SHM_OK) {
        break;
      }
      if (status != MPMC_SHM_NO_BUFFER) {
        // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): C11 Annex-K `_s` variants are unavailable on Linux and macOS
        (void)fprintf(stderr, "parent: send %" PRIu64 " failed: %s\n", i,
                      mpmc_shm_strerror(status));
        return 1;
      }
      sched_yield();
    }
  }
  return 0;
}

int main(void) {
  char name[64];
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): C11 Annex-K `_s` variants are unavailable on Linux and macOS
  (void)snprintf(name, sizeof(name), "shm-proc-%ld", (long)getpid());
  mpmc_shm_config cfg = mpmc_test_config((mpmc_test_geometry){8, 128});
  mpmc_shm_status err = MPMC_SHM_OK;
  mpmc_shm *parent = mpmc_shm_connect(name, &cfg, &err);
  if (parent == NULL) {
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): C11 Annex-K `_s` variants are unavailable on Linux and macOS
    (void)fprintf(stderr, "parent: connect failed: %s\n",
                  mpmc_shm_strerror(err));
    return 1;
  }
  void *inherited_buffer = NULL;
  uint64_t inherited_capacity = 0;
  mpmc_shm_ticket inherited_ticket;
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): C11 Annex-K `_s` variants are unavailable on Linux and macOS
  memset(&inherited_ticket, 0, sizeof(inherited_ticket));
  if (mpmc_shm_try_reserve(parent, &inherited_buffer, &inherited_capacity,
                           &inherited_ticket) != MPMC_SHM_OK) {
    mpmc_shm_close(parent);
    return 1;
  }

  int ready_pipe[2];
  if (pipe(ready_pipe) != 0) {
    (void)mpmc_shm_cancel(parent, &inherited_ticket);
    mpmc_shm_close(parent);
    return 1;
  }
  // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <sys/types.h> to pid_t
  pid_t pid = fork();
  if (pid < 0) {
    close(ready_pipe[0]);
    close(ready_pipe[1]);
    (void)mpmc_shm_cancel(parent, &inherited_ticket);
    mpmc_shm_close(parent);
    return 1;
  }
  if (pid == 0) {
    close(ready_pipe[0]);
    int rc =
        child_consume(parent, name, &cfg, ready_pipe[1], &inherited_ticket);
    close(ready_pipe[1]);
    _exit(rc);
  }

  close(ready_pipe[1]);
  uint8_t ready = 0;
  // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <sys/types.h> to ssize_t
  ssize_t got = read(ready_pipe[0], &ready, 1);
  close(ready_pipe[0]);
  CHECK(got == 1 && ready == 1);

  if (got == 1) {
    CHECK(parent_produce(parent) == 0);
  }

  int child_status = 0;
  CHECK(waitpid(pid, &child_status, 0) == pid);
  CHECK(WIFEXITED(child_status) && WEXITSTATUS(child_status) == 0);

  /* The child's forked publish/cancel attempts must leave the parent's
   * reservation intact. */
  CHECK(mpmc_shm_cancel(parent, &inherited_ticket) == MPMC_SHM_OK);
  mpmc_shm_close(parent);
  CHECK(mpmc_shm_remove(name, &err) == MPMC_SHM_NOT_FOUND);

  if (failures != 0) {
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): C11 Annex-K `_s` variants are unavailable on Linux and macOS
    (void)fprintf(stderr, "%d shm process failure(s)\n", failures);
    return 1;
  }
  puts("shm_process: ok");
  return 0;
}
