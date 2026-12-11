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
  MESSAGE_COUNT = 5000U,
  PATTERN_BYTES = 64U,
  PATTERN_STEP = 17U,
  SPIN_LIMIT = 5000000U,
  NAME_BYTES = 64,
  GEOMETRY_SLOTS = 8,
  GEOMETRY_SLOT_BYTES = 128,
};

typedef struct test_message {
  uint64_t sequence;
  uint8_t pattern[PATTERN_BYTES];
} test_message;

static void fill_message(test_message *message, uint64_t sequence) {
  message->sequence = sequence;
  for (uint64_t i = 0; i < PATTERN_BYTES; ++i) {
    message->pattern[i] = (uint8_t)(sequence + i * PATTERN_STEP);
  }
}

static int check_message(const test_message *message, uint64_t sequence) {
  test_message expected;
  fill_message(&expected, sequence);
  return memcmp(message, &expected, sizeof(expected)) == 0;
}

static int check_forked_operations(mpmc_shm *inherited,
                                   mpmc_shm_ticket *inherited_ticket) {
  mpmc_shm_message msg;
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
  memset(&msg, 0, sizeof(msg));
  mpmc_shm_message fake;
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
  memset(&fake, 0, sizeof(fake));
  fake.owner = inherited;
  fake.slot = 0;

  const mpmc_shm_status sent = mpmc_shm_send(inherited, "x", 1);
  const mpmc_shm_status received = mpmc_shm_try_recv(inherited, &msg);
  const mpmc_shm_status published =
      mpmc_shm_publish(inherited, inherited_ticket, 0);
  const mpmc_shm_status cancelled =
      mpmc_shm_cancel(inherited, inherited_ticket);
  const mpmc_shm_status released = mpmc_shm_release(inherited, &fake);
  const mpmc_shm_status requeued = mpmc_shm_requeue(inherited, &fake);

  if (sent != MPMC_SHM_FORKED) {
    return 1;
  }
  if (received != MPMC_SHM_FORKED) {
    return 1;
  }
  if (published != MPMC_SHM_FORKED) {
    return 1;
  }
  if (cancelled != MPMC_SHM_FORKED) {
    return 1;
  }
  if (released != MPMC_SHM_FORKED) {
    return 1;
  }
  if (requeued != MPMC_SHM_FORKED) {
    return 1;
  }
  return 0;
}

static int wait_for_message(mpmc_shm *channel, uint64_t index,
                            mpmc_shm_message *msg) {
  unsigned spins = 0;
  for (;;) {
    mpmc_shm_status status = mpmc_shm_try_recv(channel, msg);
    if (status == MPMC_SHM_OK) {
      return 0;
    }
    if (status != MPMC_SHM_EMPTY) {
      // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): writes one fixed-format diagnostic to a stdio stream, not a caller buffer; Annex-K fprintf_s is unavailable on Linux and macOS
      (void)fprintf(stderr, "child: receive %" PRIu64 " failed: %s\n", index,
                    mpmc_shm_strerror(status));
      return 1;
    }
    if (++spins > SPIN_LIMIT) {
      // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): writes one fixed-format diagnostic to a stdio stream, not a caller buffer; Annex-K fprintf_s is unavailable on Linux and macOS
      (void)fprintf(stderr, "child: timed out at %" PRIu64 "\n", index);
      return 1;
    }
    sched_yield();
  }
}

static int check_received_message(mpmc_shm *channel, mpmc_shm_message *msg,
                                  uint64_t index) {
  if (msg->len != sizeof(test_message) ||
      !check_message((const test_message *)msg->data, index)) {
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): writes one fixed-format diagnostic to a stdio stream, not a caller buffer; Annex-K fprintf_s is unavailable on Linux and macOS
    (void)fprintf(stderr, "child: payload mismatch at %" PRIu64 "\n", index);
    mpmc_shm_release(channel, msg);
    return 1;
  }
  if (mpmc_shm_release(channel, msg) != MPMC_SHM_OK) {
    return 1;
  }
  return 0;
}

static int check_channel_empty(mpmc_shm *channel) {
  mpmc_shm_message msg;
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
  memset(&msg, 0, sizeof(msg));
  return mpmc_shm_try_recv(channel, &msg) != MPMC_SHM_EMPTY;
}

static int child_consume(mpmc_shm *inherited, const char *name,
                         mpmc_shm_config *cfg, int ready_fd,
                         mpmc_shm_ticket *inherited_ticket) {
  if (check_forked_operations(inherited, inherited_ticket) != 0) {
    return 1;
  }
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
  if (write(ready_fd, &ready, 1) != 1) {
    mpmc_shm_close(channel);
    return 1;
  }

  for (uint64_t i = 0; i < MESSAGE_COUNT; ++i) {
    mpmc_shm_message msg;
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
    memset(&msg, 0, sizeof(msg));
    if (wait_for_message(channel, i, &msg) != 0) {
      mpmc_shm_close(channel);
      return 1;
    }
    if (check_received_message(channel, &msg, i) != 0) {
      mpmc_shm_close(channel);
      return 1;
    }
  }
  if (check_channel_empty(channel) != 0) {
    mpmc_shm_close(channel);
    return 1;
  }
  mpmc_shm_close(channel);
  return 0;
}

static int parent_produce(mpmc_shm *channel) {
  for (uint64_t i = 0; i < MESSAGE_COUNT; ++i) {
    test_message message;
    fill_message(&message, i);
    for (;;) {
      mpmc_shm_status status =
          mpmc_shm_send(channel, &message, sizeof(message));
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

static int read_ready(int ready_fd) {
  uint8_t ready = 0;
  // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <sys/types.h> to ssize_t
  ssize_t got = read(ready_fd, &ready, 1);
  close(ready_fd);
  return got == 1 && ready == 1;
}

// NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <sys/types.h> to pid_t
static int check_child_exit(pid_t pid) {
  int child_status = 0;
  if (waitpid(pid, &child_status, 0) != pid) {
    return 1;
  }
  return !(WIFEXITED(child_status) && WEXITSTATUS(child_status) == 0);
}

static void run_producer_handshake(mpmc_shm *parent, int ready_fd) {
  int ready = read_ready(ready_fd);
  int produced = 0;
  if (ready) {
    produced = parent_produce(parent);
  }
  CHECK(ready);
  CHECK(produced == 0);
}

// NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <sys/types.h> to pid_t
static void finish_process(mpmc_shm *parent, mpmc_shm_ticket *ticket,
                           const char *name, pid_t pid) {
  const int child_exited = check_child_exit(pid);
  /* The child's forked publish/cancel attempts must leave the parent's
   * reservation intact. */
  const mpmc_shm_status cancelled = mpmc_shm_cancel(parent, ticket);
  mpmc_shm_close(parent);
  const mpmc_shm_status removed = mpmc_shm_remove(name, NULL);
  CHECK(child_exited == 0);
  CHECK(cancelled == MPMC_SHM_OK);
  CHECK(removed == MPMC_SHM_NOT_FOUND);
}

int main(void) {
  char name[NAME_BYTES];
  mpmc_test_format(name, sizeof(name), "shm-proc-%ld", (long)getpid());
  mpmc_shm_config cfg = mpmc_test_config(
      (mpmc_test_geometry){GEOMETRY_SLOTS, GEOMETRY_SLOT_BYTES});
  mpmc_shm_status err = MPMC_SHM_OK;
  mpmc_shm *parent = mpmc_shm_connect(name, &cfg, &err);
  if (parent == NULL) {
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): writes one fixed-format diagnostic to a stdio stream, not a caller buffer; Annex-K fprintf_s is unavailable on Linux and macOS
    (void)fprintf(stderr, "parent: connect failed: %s\n",
                  mpmc_shm_strerror(err));
    return 1;
  }
  void *inherited_buffer = NULL;
  uint64_t inherited_capacity = 0;
  mpmc_shm_ticket inherited_ticket;
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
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
    int result =
        child_consume(parent, name, &cfg, ready_pipe[1], &inherited_ticket);
    close(ready_pipe[1]);
    _exit(result);
  }

  close(ready_pipe[1]);
  run_producer_handshake(parent, ready_pipe[0]);
  finish_process(parent, &inherited_ticket, name, pid);

  if (failures != 0) {
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): writes one fixed-format diagnostic to a stdio stream, not a caller buffer; Annex-K fprintf_s is unavailable on Linux and macOS
    (void)fprintf(stderr, "%d shm process failure(s)\n", failures);
    return 1;
  }
  puts("shm_process: ok");
  return 0;
}
