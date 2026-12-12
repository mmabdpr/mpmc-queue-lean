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
 * Internal shared-memory core tests.  This translation unit links a copy of
 * src/mpmc_shm.c compiled with MPMC_SHM_TESTING so it can inject corrupt
 * descriptors, inspect mapping bases, and simulate a pre-prefix crash.
 *
 * AAA exception: the crash-point matrix runs each injected crash in its own
 * subtest, records the recovery outcome, and asserts the outcomes only after
 * the scenario helpers return.  Scenario drivers arrange fixtures and invoke
 * these subtests; every leaf check lives in an Arrange-Act-Assert subtest.
 */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE 1
#endif

#include "mpmc/shm.h"

#include "shm_test_hooks.h"

#include "test_shm_util.h"
#include "test_util.h"

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
// NOLINTNEXTLINE(misc-include-cleaner): macOS SDK model: <sys/types.h> provides pid_t/ssize_t/off_t it cannot map
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

enum {
  TEST_NAME_BYTES = 64,
  TEST_LONG_NAME_BYTES = 96,
  TEST_PAYLOAD_BYTES = 32,
  TEST_INTERNAL_BYTES = 40,
  TEST_PATH_BYTES = 4096,
  TEST_PATH_SLACK_BYTES = 104,
  TEST_LONG_PATH_BYTES = TEST_PATH_BYTES + TEST_PATH_SLACK_BYTES,
  TEST_SMALL_MAPPING_BYTES = 1088,
  TEST_GEOMETRY_SLOTS = 4,
  TEST_GEOMETRY_PAYLOAD = 16,
  TEST_GEOMETRY_WIDE_SLOTS = 8,
  TEST_GEOMETRY_WIDE_PAYLOAD = 64,
  TEST_PAGE_BYTES = 4096,
  TEST_CORRUPT_PAYLOAD_BYTE = 0x5a,
  TEST_WITNESS_OFFSET_BYTES = 1024,
  TEST_WITNESS_DESTROY_BYTES = 8,
  TEST_FOREIGN_NAME_BYTES = 7,
  TEST_FILE_MODE = 0600,
  TEST_EXIT_MAPPING = 11,
  TEST_EXIT_PREFIX = 12,
  TEST_EXIT_HEADER = 13,
  TEST_EXIT_REMOVED = 14,
  TEST_EXIT_LIVE = 15
};

static void check_mapping_bases(const mpmc_shm *ch1, const mpmc_shm *ch2) {
  uint64_t base1 = mpmc_shm_test_mapping_base(ch1);
  uint64_t base2 = mpmc_shm_test_mapping_base(ch2);
  uint64_t bytes1 = mpmc_shm_test_mapping_bytes(ch1);
  uint64_t bytes2 = mpmc_shm_test_mapping_bytes(ch2);
  CHECK(base1 != 0 && base2 != 0);
  CHECK(bytes1 != 0 && bytes1 == bytes2);
  CHECK(base1 != base2);
}

/* The producer and consumer are distinct channel roles, and the received
 * message must point into the consumer's mapping range.  Both members have
 * the same type, so the compiler cannot detect a transposition; designated
 * initializers label the role at each call site instead. */
struct channel_pair {
  mpmc_shm *producer;
  mpmc_shm *consumer;
};

struct mapping_range {
  uint64_t base;
  uint64_t bytes;
};

static void check_cross_send(struct channel_pair channels, const char *text,
                             struct mapping_range range) {
  const int sent = mpmc_shm_send(channels.producer, text, 8) == MPMC_SHM_OK;
  mpmc_shm_message msg;
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
  memset(&msg, 0, sizeof(msg));
  const int received =
      mpmc_shm_try_recv(channels.consumer, &msg) == MPMC_SHM_OK;
  uintptr_t data = (uintptr_t)msg.data;
  const int data_in_range = data >= (uintptr_t)range.base &&
                            data < (uintptr_t)(range.base + range.bytes);
  const int payload_ok = msg.len == 8 && memcmp(msg.data, text, 8) == 0;
  const int released = mpmc_shm_release(channels.consumer, &msg) == MPMC_SHM_OK;
  CHECK(sent);
  CHECK(received);
  CHECK(data_in_range);
  CHECK(payload_ok);
  CHECK(released);
}

static void test_two_mappings(void) {
  char name[TEST_NAME_BYTES];
  mpmc_test_name(name, sizeof(name), "shm-core", "mappings");
  mpmc_shm_config cfg = mpmc_test_config((mpmc_test_geometry){
      TEST_GEOMETRY_WIDE_SLOTS, TEST_GEOMETRY_WIDE_PAYLOAD});
  mpmc_shm_status err = MPMC_SHM_OK;
  mpmc_shm *ch1 = mpmc_shm_connect(name, &cfg, &err);
  mpmc_shm *ch2 = mpmc_shm_connect(name, &cfg, &err);
  CHECK(ch1 != NULL);
  CHECK(ch2 != NULL);
  if (ch1 == NULL || ch2 == NULL) {
    if (ch1 != NULL) {
      mpmc_shm_close(ch1);
    }
    if (ch2 != NULL) {
      mpmc_shm_close(ch2);
    }
    return;
  }
  check_mapping_bases(ch1, ch2);
  const struct mapping_range ch2_range = {mpmc_shm_test_mapping_base(ch2),
                                          mpmc_shm_test_mapping_bytes(ch2)};
  check_cross_send((struct channel_pair){.producer = ch1, .consumer = ch2},
                   "from-one", ch2_range);
  const struct mapping_range ch1_range = {mpmc_shm_test_mapping_base(ch1),
                                          mpmc_shm_test_mapping_bytes(ch1)};
  check_cross_send((struct channel_pair){.producer = ch2, .consumer = ch1},
                   "from-two", ch1_range);

  mpmc_shm_close(ch2);
  mpmc_shm_close(ch1);
  (void)mpmc_shm_remove(name, NULL);
}

static void check_corrupt_length(mpmc_shm *channel) {
  /* A valid slot id with an over-large length. */
  const int injected = mpmc_shm_test_inject_descriptor(
                           channel, (UINT64_C(1000) << 24U) | UINT64_C(0)) == 0;
  mpmc_shm_message msg;
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
  memset(&msg, 0, sizeof(msg));
  const int received = mpmc_shm_try_recv(channel, &msg) == MPMC_SHM_CORRUPT;
  const int owner_cleared = msg.owner == NULL;
  const int data_cleared = msg.data == NULL;
  CHECK(injected);
  CHECK(received);
  CHECK(owner_cleared);
  CHECK(data_cleared);
}

static void check_corrupt_slot(mpmc_shm *channel) {
  /* A length that is fine but a slot id outside the 24-bit capacity. */
  const int injected =
      mpmc_shm_test_inject_descriptor(channel, (UINT64_C(0) << 24U) |
                                                   UINT64_C(0xFFFFFF)) == 0;
  mpmc_shm_message msg;
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
  memset(&msg, 0, sizeof(msg));
  const int received = mpmc_shm_try_recv(channel, &msg) == MPMC_SHM_CORRUPT;
  CHECK(injected);
  CHECK(received);
}

static void check_healthy_queue(mpmc_shm *channel) {
  /* The queue kernel itself is still healthy. */
  char payload[TEST_PAYLOAD_BYTES];
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
  memset(payload, TEST_CORRUPT_PAYLOAD_BYTE, sizeof(payload));
  const int sent =
      mpmc_shm_send(channel, payload, sizeof(payload)) == MPMC_SHM_OK;
  mpmc_shm_message msg;
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
  memset(&msg, 0, sizeof(msg));
  const int received = mpmc_shm_try_recv(channel, &msg) == MPMC_SHM_OK;
  const int length_ok = msg.len == sizeof(payload);
  const int payload_ok = msg.data[0] == 0x5a && msg.data[31] == 0x5a;
  const int released = mpmc_shm_release(channel, &msg) == MPMC_SHM_OK;
  CHECK(sent);
  CHECK(received);
  CHECK(length_ok);
  CHECK(payload_ok);
  CHECK(released);
}

static void test_corrupt_descriptor(void) {
  char name[TEST_NAME_BYTES];
  mpmc_test_name(name, sizeof(name), "shm-core", "descriptor");
  mpmc_shm_config cfg = mpmc_test_config(
      (mpmc_test_geometry){TEST_GEOMETRY_WIDE_SLOTS, TEST_PAYLOAD_BYTES});
  mpmc_shm_status err = MPMC_SHM_OK;
  mpmc_shm *channel = mpmc_shm_connect(name, &cfg, &err);
  CHECK(channel != NULL);
  if (channel == NULL) {
    return;
  }

  check_corrupt_length(channel);
  check_corrupt_slot(channel);
  CHECK(mpmc_shm_test_inject_descriptor(NULL, 0) == -1);
  check_healthy_queue(channel);
  mpmc_shm_close(channel);
  (void)mpmc_shm_remove(name, NULL);
}

static int spawn_prefix_crash(const char *name, const mpmc_shm_config *cfg) {
  // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <sys/types.h> to pid_t
  pid_t pid = fork();
  const int forked = pid >= 0;
  if (pid == 0) {
    mpmc_shm_status err = MPMC_SHM_OK;
    mpmc_shm *channel = mpmc_shm_connect(name, cfg, &err);
    if (channel == NULL) {
      _exit(2);
    }
    mpmc_shm_test_corrupt_prefix(channel);
    /* Simulate a crash: do not close, unlink, or release anything. */
    _exit(0);
  }
  int child_status = 0;
  // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <sys/types.h> to pid_t
  const pid_t waited = forked ? waitpid(pid, &child_status, 0) : -1;
  const int child_ok =
      WIFEXITED(child_status) && WEXITSTATUS(child_status) == 0;
  CHECK(forked);
  CHECK(waited == pid);
  CHECK(child_ok);
  return 1;
}

static void check_prefix_unrecoverable(const char *name,
                                       const mpmc_shm_config *cfg) {
  mpmc_shm_status err = MPMC_SHM_OK;
  const mpmc_shm *channel = mpmc_shm_connect(name, cfg, &err);
  const mpmc_shm_status connect_status = err;

  /* The unauthenticated object must still exist; clean it up explicitly. */
  char internal[TEST_INTERNAL_BYTES];
  const mpmc_shm_status name_status =
      mpmc_shm_test_internal_name(name, internal, sizeof(internal));
  const int slash_ok = internal[0] == '/';
  // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <fcntl.h> to O_RDWR
  const int descriptor = shm_open(internal, O_RDWR, 0);
  if (descriptor >= 0) {
    close(descriptor);
  }
  const int unlinked = shm_unlink(internal) == 0;
  CHECK(channel == NULL);
  CHECK(connect_status == MPMC_SHM_CORRUPT);
  CHECK(name_status == MPMC_SHM_OK);
  CHECK(slash_ok);
  CHECK(descriptor >= 0);
  CHECK(unlinked);
}

static void check_prefix_recovered(const char *name,
                                   const mpmc_shm_config *cfg) {
  mpmc_shm_status err = MPMC_SHM_OK;
  mpmc_shm *channel = mpmc_shm_connect(name, cfg, &err);
  int sent = 0;
  int received = 0;
  int payload_ok = 0;
  int released = 0;
  if (channel != NULL) {
    // NOLINTNEXTLINE(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers): the literal is the value under test
    sent = mpmc_shm_send(channel, "recovered", 9) == MPMC_SHM_OK;
    mpmc_shm_message msg;
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
    memset(&msg, 0, sizeof(msg));
    received = mpmc_shm_try_recv(channel, &msg) == MPMC_SHM_OK;
    // NOLINTNEXTLINE(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers): the literal is the value under test
    payload_ok = msg.len == 9 && memcmp(msg.data, "recovered", 9) == 0;
    released = mpmc_shm_release(channel, &msg) == MPMC_SHM_OK;
    mpmc_shm_close(channel);
  }
  CHECK(channel != NULL);
  CHECK(sent);
  CHECK(received);
  CHECK(payload_ok);
  CHECK(released);
}

static void test_manual_recovery_prefix(void) {
  char name[TEST_NAME_BYTES];
  mpmc_test_name(name, sizeof(name), "shm-core", "prefix");
  mpmc_shm_config cfg = mpmc_test_config(
      (mpmc_test_geometry){TEST_GEOMETRY_SLOTS, TEST_GEOMETRY_PAYLOAD});
  (void)spawn_prefix_crash(name, &cfg);
  check_prefix_unrecoverable(name, &cfg);
  check_prefix_recovered(name, &cfg);
  (void)mpmc_shm_remove(name, NULL);
}

static void check_foreign_collision(const char *name,
                                    const mpmc_shm_config *cfg,
                                    const char *internal) {
  /* A pre-existing object without our authenticated prefix is manual
   * recovery: connect and remove must fail closed and leave it in place. */
  mpmc_shm_status err = MPMC_SHM_OK;
  const mpmc_shm *channel = mpmc_shm_connect(name, cfg, &err);
  const mpmc_shm_status connect_status = err;
  const mpmc_shm_status removed = mpmc_shm_remove(name, &err);
  const mpmc_shm_status remove_status = err;
  const int still_there = shm_open(internal, O_RDWR, 0);
  if (still_there >= 0) {
    close(still_there);
  }
  const int unlinked = shm_unlink(internal) == 0;
  CHECK(channel == NULL);
  CHECK(connect_status == MPMC_SHM_CORRUPT);
  CHECK(removed == MPMC_SHM_CORRUPT);
  CHECK(remove_status == MPMC_SHM_CORRUPT);
  CHECK(still_there >= 0);
  CHECK(unlinked);
}

static void test_excl_collision(void) {
  char name[TEST_NAME_BYTES];
  mpmc_test_name(name, sizeof(name), "shm-core", "collision");
  mpmc_shm_config cfg = mpmc_test_config(
      (mpmc_test_geometry){TEST_GEOMETRY_SLOTS, TEST_GEOMETRY_PAYLOAD});
  char internal[TEST_INTERNAL_BYTES];
  CHECK(mpmc_shm_test_internal_name(name, internal, sizeof(internal)) ==
        MPMC_SHM_OK);

  int descriptor =
      // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <fcntl.h> to O_CREAT and O_EXCL
      shm_open(internal, O_RDWR | O_CREAT | O_EXCL, TEST_FILE_MODE);
  CHECK(descriptor >= 0);
  if (descriptor < 0) {
    return;
  }
  CHECK(ftruncate(descriptor, 4096) == 0);
  close(descriptor);

  check_foreign_collision(name, &cfg, internal);

  mpmc_shm_status err = MPMC_SHM_OK;
  mpmc_shm *channel = mpmc_shm_connect(name, &cfg, &err);
  CHECK(channel != NULL);
  if (channel != NULL) {
    mpmc_shm_close(channel);
  }
  (void)mpmc_shm_remove(name, NULL);
}

static void get_sidecar_paths(const mpmc_shm *channel, char *dir,
                              size_t dir_cap, char *lock_path, size_t lock_cap,
                              char *live_path, size_t live_cap) {
  char lock_name[TEST_NAME_BYTES];
  char live_name[TEST_NAME_BYTES];
  const mpmc_shm_status paths_status = mpmc_shm_test_sidecar_paths(
      channel, dir, dir_cap, lock_name, sizeof(lock_name), live_name,
      sizeof(live_name));
  if (paths_status == MPMC_SHM_OK) {
    mpmc_test_format(lock_path, lock_cap, "%s/%s", dir, lock_name);
    mpmc_test_format(live_path, live_cap, "%s/%s", dir, live_name);
  }
  CHECK(paths_status == MPMC_SHM_OK);
}

static void check_sidecar_files(const char *lock_path, const char *live_path) {
  struct stat lock_metadata;
  struct stat live_metadata;
  const int lock_ok =
      stat(lock_path, &lock_metadata) == 0 && S_ISREG(lock_metadata.st_mode);
  const int live_ok =
      stat(live_path, &live_metadata) == 0 && S_ISREG(live_metadata.st_mode);
  const int size_ok = live_metadata.st_size == 64;
  CHECK(lock_ok);
  CHECK(live_ok);
  CHECK(size_ok);
}

static void test_sidecar_lifecycle(void) {
  char name[TEST_NAME_BYTES];
  mpmc_test_name(name, sizeof(name), "shm-core", "sidecar");
  mpmc_shm_config cfg = mpmc_test_config(
      (mpmc_test_geometry){TEST_GEOMETRY_SLOTS, TEST_GEOMETRY_PAYLOAD});
  mpmc_shm_status err = MPMC_SHM_OK;
  mpmc_shm *channel = mpmc_shm_connect(name, &cfg, &err);
  CHECK(channel != NULL);
  if (channel == NULL) {
    return;
  }
  char dir[TEST_PATH_BYTES];
  char lock_path[TEST_LONG_PATH_BYTES];
  char live_path[TEST_LONG_PATH_BYTES];
  get_sidecar_paths(channel, dir, sizeof(dir), lock_path, sizeof(lock_path),
                    live_path, sizeof(live_path));

  check_sidecar_files(lock_path, live_path);

  mpmc_shm_nonce gen1 = mpmc_shm_generation(channel);
  mpmc_shm_close(channel);
  check_sidecar_files(lock_path, live_path);
  CHECK(mpmc_shm_remove(name, &err) == MPMC_SHM_NOT_FOUND);

  channel = mpmc_shm_connect(name, &cfg, &err);
  CHECK(channel != NULL);
  if (channel != NULL) {
    mpmc_shm_nonce gen2 = mpmc_shm_generation(channel);
    CHECK(gen1.lo != gen2.lo || gen1.hi != gen2.hi);
    mpmc_shm_close(channel);
  }
  (void)mpmc_shm_remove(name, NULL);
  (void)unlink(live_path);
  (void)unlink(lock_path);
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity): linear scenario composition; extracting helpers would hide the tested sequence
static void spawn_crash_after_commit(const char *name,
                                     const mpmc_shm_config *cfg,
                                     mpmc_shm_nonce *child_generation) {
  int generation_pipe[2];
  const int piped = pipe(generation_pipe) == 0;
  // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <sys/types.h> to pid_t
  pid_t pid = piped ? fork() : -1;
  const int forked = pid >= 0;
  if (pid == 0) {
    close(generation_pipe[0]);
    mpmc_shm_status err = MPMC_SHM_OK;
    mpmc_shm *channel = mpmc_shm_connect(name, cfg, &err);
    if (channel == NULL) {
      _exit(2);
    }
    mpmc_shm_nonce generation = mpmc_shm_generation(channel);
    if (write(generation_pipe[1], &generation, sizeof(generation)) !=
        // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <sys/types.h> to ssize_t
        (ssize_t)sizeof(generation)) {
      _exit(2);
    }
    /* Simulate a crash after commit: no close, no unlink. */
    _exit(0);
  }
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
  memset(child_generation, 0, sizeof(*child_generation));
  ssize_t read_bytes = -1;
  if (piped) {
    close(generation_pipe[1]);
    if (forked) {
      read_bytes =
          read(generation_pipe[0], child_generation, sizeof(*child_generation));
    }
    close(generation_pipe[0]);
  }
  int child_status = 0;
  // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <sys/types.h> to pid_t
  const pid_t waited = forked ? waitpid(pid, &child_status, 0) : -1;
  const int child_ok =
      WIFEXITED(child_status) && WEXITSTATUS(child_status) == 0;
  CHECK(piped);
  CHECK(forked);
  CHECK(read_bytes == (ssize_t)sizeof(*child_generation));
  CHECK(waited == pid);
  CHECK(child_ok);
}

static void check_reclaim_queue(mpmc_shm *channel);

static void check_crash_reclaimed(const char *name, const mpmc_shm_config *cfg,
                                  const mpmc_shm_nonce *child_generation) {
  mpmc_shm_status err = MPMC_SHM_OK;
  mpmc_shm *channel = mpmc_shm_connect(name, cfg, &err);
  int generation_changed = 0;
  if (channel != NULL) {
    mpmc_shm_nonce generation = mpmc_shm_generation(channel);
    generation_changed = generation.lo != child_generation->lo ||
                         generation.hi != child_generation->hi;
    check_reclaim_queue(channel);
    mpmc_shm_close(channel);
  }
  CHECK(channel != NULL);
  CHECK(generation_changed);
}

static void check_reclaim_queue(mpmc_shm *channel) {
  const int sent = mpmc_shm_send(channel, "ok", 2) == MPMC_SHM_OK;
  mpmc_shm_message msg;
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
  memset(&msg, 0, sizeof(msg));
  const int received = mpmc_shm_try_recv(channel, &msg) == MPMC_SHM_OK;
  const int payload_ok = msg.len == 2 && memcmp(msg.data, "ok", 2) == 0;
  const int released = mpmc_shm_release(channel, &msg) == MPMC_SHM_OK;
  CHECK(sent);
  CHECK(received);
  CHECK(payload_ok);
  CHECK(released);
}

static void check_crash_removed(const char *name) {
  /* remove of a holder-free authenticated object unlinks it directly. */
  mpmc_shm_status err = MPMC_SHM_OK;
  const mpmc_shm_status removed = mpmc_shm_remove(name, &err);
  const mpmc_shm_status removed_status = err;
  const mpmc_shm_status removed_again = mpmc_shm_remove(name, &err);
  CHECK(removed == MPMC_SHM_OK);
  CHECK(removed_status == MPMC_SHM_OK);
  CHECK(removed_again == MPMC_SHM_NOT_FOUND);
}

static void test_crash_reclaim_and_remove(void) {
  char reclaim_name[TEST_NAME_BYTES];
  char remove_name[TEST_NAME_BYTES];
  mpmc_test_name(reclaim_name, sizeof(reclaim_name), "shm-core",
                 "crash-reclaim");
  mpmc_test_name(remove_name, sizeof(remove_name), "shm-core", "crash-remove");
  mpmc_shm_config cfg = mpmc_test_config(
      (mpmc_test_geometry){TEST_GEOMETRY_SLOTS, TEST_GEOMETRY_PAYLOAD});

  mpmc_shm_nonce generation;
  spawn_crash_after_commit(reclaim_name, &cfg, &generation);
  check_crash_reclaimed(reclaim_name, &cfg, &generation);
  (void)mpmc_shm_remove(reclaim_name, NULL);

  spawn_crash_after_commit(remove_name, &cfg, &generation);
  check_crash_removed(remove_name);
}

/* The public name, the internal shm object name, and the .live sidecar path
 * identify one generation.  All three are strings, so the compiler cannot
 * catch a transposition; designated initializers label each path role at the
 * call site and keep the three adjacent values auditable. */
struct generation_names {
  const char *name;
  const char *internal;
  const char *live_path;
};

static void check_live_record_mismatch(struct generation_names names,
                                       const mpmc_shm_config *cfg,
                                       mpmc_shm *channel) {
  mpmc_shm_status err = MPMC_SHM_OK;
  const int truncated = truncate(names.live_path, 0) == 0;

  /* Last close cannot authenticate the .live record, so it must leave the
   * object for manual recovery rather than unlinking it. */
  mpmc_shm_close(channel);
  const mpmc_shm *reconnected = mpmc_shm_connect(names.name, cfg, &err);
  const mpmc_shm_status connect_status = err;
  const mpmc_shm_status removed = mpmc_shm_remove(names.name, &err);
  const int unlinked = shm_unlink(names.internal) == 0;
  CHECK(truncated);
  CHECK(reconnected == NULL);
  CHECK(connect_status == MPMC_SHM_MISMATCH);
  CHECK(removed == MPMC_SHM_MISMATCH);
  CHECK(unlinked);
}

static void test_live_record_replacement(void) {
  char name[TEST_NAME_BYTES];
  mpmc_test_name(name, sizeof(name), "shm-core", "live-replaced");
  mpmc_shm_config cfg = mpmc_test_config(
      (mpmc_test_geometry){TEST_GEOMETRY_SLOTS, TEST_GEOMETRY_PAYLOAD});
  mpmc_shm_status err = MPMC_SHM_OK;
  mpmc_shm *channel = mpmc_shm_connect(name, &cfg, &err);
  CHECK(channel != NULL);
  if (channel == NULL) {
    return;
  }
  char dir[TEST_PATH_BYTES];
  char lock_path[TEST_LONG_PATH_BYTES];
  char live_path[TEST_LONG_PATH_BYTES];
  get_sidecar_paths(channel, dir, sizeof(dir), lock_path, sizeof(lock_path),
                    live_path, sizeof(live_path));

  char internal[TEST_INTERNAL_BYTES];
  CHECK(mpmc_shm_test_internal_name(name, internal, sizeof(internal)) ==
        MPMC_SHM_OK);
  const struct generation_names names = {
      .name = name, .internal = internal, .live_path = live_path};
  check_live_record_mismatch(names, &cfg, channel);

  channel = mpmc_shm_connect(name, &cfg, &err);
  CHECK(channel != NULL);
  if (channel != NULL) {
    mpmc_shm_close(channel);
  }
  (void)mpmc_shm_remove(name, NULL);
  (void)unlink(live_path);
  (void)unlink(lock_path);
}

static int prepare_sidecars(const char *name, const mpmc_shm_config *cfg,
                            char *internal, size_t internal_cap, char *dir,
                            size_t dir_cap, char *lock_path, size_t lock_cap,
                            char *live_path, size_t live_cap) {
  mpmc_shm_status err = MPMC_SHM_OK;
  mpmc_shm *channel = mpmc_shm_connect(name, cfg, &err);
  if (channel == NULL) {
    return 0;
  }
  char lock_name[TEST_NAME_BYTES];
  char live_name[TEST_NAME_BYTES];
  int succeeded = mpmc_shm_test_internal_name(name, internal, internal_cap) ==
                      MPMC_SHM_OK &&
                  mpmc_shm_test_sidecar_paths(channel, dir, dir_cap, lock_name,
                                              sizeof(lock_name), live_name,
                                              sizeof(live_name)) == MPMC_SHM_OK;
  if (succeeded) {
    mpmc_test_format(lock_path, lock_cap, "%s/%s", dir, lock_name);
    mpmc_test_format(live_path, live_cap, "%s/%s", dir, live_name);
  }
  mpmc_shm_close(channel);
  if (succeeded) {
    (void)shm_unlink(internal);
  }
  return succeeded;
}

static int object_exists(const char *internal) {
  int descriptor = shm_open(internal, O_RDWR, 0);
  if (descriptor < 0) {
    return 0;
  }
  close(descriptor);
  return 1;
}

/* recover must require an object-bound witness, not merely a .live intent.
 * A forged/foreign/missing witness leaves the object untouched. */
static void spawn_shm_open_crash(const char *name, const mpmc_shm_config *cfg) {
  pid_t pid = fork();
  const int forked = pid >= 0;
  if (pid == 0) {
    mpmc_shm_status err = MPMC_SHM_OK;
    mpmc_shm_test_set_crash_point(MPMC_SHM_TEST_CRASH_AFTER_SHM_OPEN);
    mpmc_shm *channel = mpmc_shm_connect(name, cfg, &err);
    if (channel != NULL) {
      mpmc_shm_close(channel);
    }
    _exit(3);
  }
  int child_status = 0;
  const pid_t waited = forked ? waitpid(pid, &child_status, 0) : -1;
  const int child_ok = WIFEXITED(child_status);
  CHECK(forked);
  CHECK(waited == pid);
  CHECK(child_ok);
}

static void corrupt_bound_witness(const char *internal) {
  const int descriptor = shm_open(internal, O_RDWR, 0);
  void *map = MAP_FAILED;
  if (descriptor >= 0) {
    map = mmap(NULL, TEST_SMALL_MAPPING_BYTES, PROT_READ | PROT_WRITE,
               MAP_SHARED, descriptor, 0);
  }
  if (map != MAP_FAILED) {
    /* Destroy the object-bound witness, not the prefix. */
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
    memset((uint8_t *)map + TEST_WITNESS_OFFSET_BYTES, 0,
           TEST_WITNESS_DESTROY_BYTES);
    (void)munmap(map, TEST_SMALL_MAPPING_BYTES);
  }
  if (descriptor >= 0) {
    close(descriptor);
  }
  CHECK(descriptor >= 0);
  CHECK(map != MAP_FAILED);
}

static void test_recovery_requires_bound_witness(void) {
  char name[TEST_NAME_BYTES];
  mpmc_test_name(name, sizeof(name), "shm-core", "recover-witness");
  mpmc_shm_config cfg = mpmc_test_config(
      (mpmc_test_geometry){TEST_GEOMETRY_SLOTS, TEST_GEOMETRY_PAYLOAD});
  char internal[TEST_INTERNAL_BYTES];
  char dir[TEST_PATH_BYTES];
  char lock_path[TEST_LONG_PATH_BYTES];
  char live_path[TEST_LONG_PATH_BYTES];
  CHECK(prepare_sidecars(name, &cfg, internal, sizeof(internal), dir,
                         sizeof(dir), lock_path, sizeof(lock_path), live_path,
                         sizeof(live_path)));
  (void)shm_unlink(internal);

  spawn_shm_open_crash(name, &cfg);
  CHECK(object_exists(internal));
  corrupt_bound_witness(internal);

  mpmc_shm_status err = MPMC_SHM_OK;
  CHECK(mpmc_shm_recover(name, &err) == MPMC_SHM_MISMATCH);
  CHECK(object_exists(internal));

  /* A matching witness is accepted.  Restore the object by creating a fresh
   * generation only after the forged one is removed explicitly. */
  CHECK(shm_unlink(internal) == 0);
  (void)unlink(live_path);
  (void)unlink(lock_path);
}

/*
 * Kill a creator at each documented cold-path step.  Pre-prefix deaths are
 * manual recovery (fail closed, object left in place); post-prefix deaths are
 * reclaimed because the frozen ownership prefix authenticates.
 */
struct crash_case {
  int point;
  int pre_prefix;
};

static void spawn_crash_point(const char *name, const mpmc_shm_config *cfg,
                              int point) {
  pid_t pid = fork();
  CHECK(pid >= 0);
  if (pid == 0) {
    mpmc_shm_status err = MPMC_SHM_OK;
    mpmc_shm_test_set_crash_point(point);
    mpmc_shm *channel = mpmc_shm_connect(name, cfg, &err);
    if (channel != NULL) {
      mpmc_shm_close(channel);
    }
    _exit(3);
  }
  int child_status = 0;
  CHECK(waitpid(pid, &child_status, 0) == pid);
  CHECK(WIFEXITED(child_status));
  CHECK(WEXITSTATUS(child_status) == MPMC_SHM_TEST_CRASH_EXIT_BASE + point);
}

static void check_live_write_crash(const char *name, const mpmc_shm_config *cfg,
                                   const char *internal) {
  /* The intent record was written but no object was created; the next
   * creator overwrites it and proceeds. */
  const int absent = !object_exists(internal);
  mpmc_shm_status err = MPMC_SHM_OK;
  mpmc_shm *channel = mpmc_shm_connect(name, cfg, &err);
  int sent = 0;
  if (channel != NULL) {
    // NOLINTNEXTLINE(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers): the literal is the value under test
    sent = mpmc_shm_send(channel, "fresh", 5) == MPMC_SHM_OK;
    mpmc_shm_close(channel);
  }
  (void)mpmc_shm_remove(name, NULL);
  CHECK(absent);
  CHECK(channel != NULL);
  CHECK(sent);
}

static void check_pre_prefix_fails_closed(const char *name,
                                          const mpmc_shm_config *cfg,
                                          const char *internal) {
  mpmc_shm_status err = MPMC_SHM_OK;
  mpmc_shm *channel = mpmc_shm_connect(name, cfg, &err);
  const mpmc_shm_status connect_status = err;
  const int exists = object_exists(internal);
  CHECK(channel == NULL);
  CHECK(connect_status == MPMC_SHM_CORRUPT);
  CHECK(exists);
}

static void check_pre_prefix_crash(const char *name, const mpmc_shm_config *cfg,
                                   const char *internal) {
  /* No authenticated prefix: fail closed and leave the object for manual
   * recovery. */
  const int existed = object_exists(internal);
  check_pre_prefix_fails_closed(name, cfg, internal);
  mpmc_shm_status err = MPMC_SHM_OK;
  mpmc_shm_status recover_status = mpmc_shm_recover(name, &err);
  const mpmc_shm_status recover_err = err;
  const int gone = !object_exists(internal);
  mpmc_shm *channel = mpmc_shm_connect(name, cfg, &err);
  int sent = 0;
  if (channel != NULL) {
    // NOLINTNEXTLINE(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers): the literal is the value under test
    sent = mpmc_shm_send(channel, "recovered", 9) == MPMC_SHM_OK;
    mpmc_shm_close(channel);
  }
  (void)mpmc_shm_remove(name, NULL);
  CHECK(existed);
  CHECK(recover_status == MPMC_SHM_OK);
  CHECK(recover_err == MPMC_SHM_OK);
  CHECK(gone);
  CHECK(channel != NULL);
  CHECK(sent);
}

static void check_reclaimed_queue(mpmc_shm *channel) {
  const int sent = mpmc_shm_send(channel, "reclaimed", 9) == MPMC_SHM_OK;
  mpmc_shm_message msg;
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
  memset(&msg, 0, sizeof(msg));
  const int received = mpmc_shm_try_recv(channel, &msg) == MPMC_SHM_OK;
  const int payload_ok = msg.len == 9 && memcmp(msg.data, "reclaimed", 9) == 0;
  const int released = mpmc_shm_release(channel, &msg) == MPMC_SHM_OK;
  CHECK(sent);
  CHECK(received);
  CHECK(payload_ok);
  CHECK(released);
}

static void check_prefix_crash(const char *name, const mpmc_shm_config *cfg,
                               const char *internal) {
  /* Prefix authenticates: reclaim and create a fresh generation. */
  const int existed = object_exists(internal);
  mpmc_shm_status err = MPMC_SHM_OK;
  mpmc_shm *channel = mpmc_shm_connect(name, cfg, &err);
  if (channel != NULL) {
    check_reclaimed_queue(channel);
    mpmc_shm_close(channel);
  }
  (void)mpmc_shm_remove(name, NULL);
  CHECK(existed);
  CHECK(channel != NULL);
}

static void run_crash_point(const struct crash_case *crash,
                            const mpmc_shm_config *cfg) {
  char name[TEST_LONG_NAME_BYTES];
  mpmc_test_format(name, sizeof(name), "shm-core-crash-%ld-%d", (long)getpid(),
                   crash->point);
  char internal[TEST_INTERNAL_BYTES];
  char dir[TEST_PATH_BYTES];
  char lock_path[TEST_LONG_PATH_BYTES];
  char live_path[TEST_LONG_PATH_BYTES];
  CHECK(prepare_sidecars(name, cfg, internal, sizeof(internal), dir,
                         sizeof(dir), lock_path, sizeof(lock_path), live_path,
                         sizeof(live_path)));
  (void)shm_unlink(internal);

  spawn_crash_point(name, cfg, crash->point);
  if (crash->point == MPMC_SHM_TEST_CRASH_AFTER_LIVE_WRITE) {
    check_live_write_crash(name, cfg, internal);
  } else if (crash->pre_prefix) {
    check_pre_prefix_crash(name, cfg, internal);
  } else {
    check_prefix_crash(name, cfg, internal);
  }
  (void)shm_unlink(internal);
  (void)unlink(live_path);
  (void)unlink(lock_path);
}

static void test_creator_crash_points(void) {
  static const struct crash_case cases[] = {
      {MPMC_SHM_TEST_CRASH_AFTER_LIVE_WRITE, 0},
      {MPMC_SHM_TEST_CRASH_AFTER_SHM_OPEN, 1},
      {MPMC_SHM_TEST_CRASH_AFTER_FTRUNCATE, 1},
      {MPMC_SHM_TEST_CRASH_AFTER_PREFIX_FALLOCATE, 1},
      {MPMC_SHM_TEST_CRASH_AFTER_PREFIX_COMMIT, 0},
      {MPMC_SHM_TEST_CRASH_AFTER_FREE_QUEUE_SEED, 0},
      {MPMC_SHM_TEST_CRASH_AFTER_HEADER_MAGIC, 0},
  };
  mpmc_shm_config cfg = mpmc_test_config(
      (mpmc_test_geometry){TEST_GEOMETRY_SLOTS, TEST_GEOMETRY_PAYLOAD});
  for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
    run_crash_point(&cases[i], &cfg);
  }
}

/*
 * A holder lives on generation 1's .live inode.  Another process removes the
 * names and creates generation 2 (a new shm object and a new .live inode).
 * remove() and the old holder's last close must never unlink generation 2.
 */

/* Both ends of the ready and done pipes.  The child receives the whole pair
 * so it closes the inherited descriptors by name instead of deriving the
 * opposite end's number.  The four descriptors are all ints, so the compiler
 * cannot catch a transposition; designated initializers label each end and
 * keep the descriptor roles explicit. */
struct child_pipes {
  int ready_read;
  int ready_write;
  int done_read;
  int done_write;
};

/* The parent's handle on the replacement child. */
struct child_control {
  pid_t pid;
  int done_fd;
};

static void replacement_child(struct generation_names names,
                              const mpmc_shm_config *cfg,
                              struct child_pipes pipes) {
  close(pipes.ready_read);
  close(pipes.done_write);
  /* Replace the .live directory entry and remove the old shm name.  The
   * parent keeps the old inode mapped and its .live fd open. */
  if (unlink(names.live_path) != 0 && errno != ENOENT) {
    _exit(TEST_EXIT_MAPPING);
  }
  if (shm_unlink(names.internal) != 0 && errno != ENOENT) {
    _exit(TEST_EXIT_PREFIX);
  }
  mpmc_shm_status child_err = MPMC_SHM_OK;
  mpmc_shm *ch2 = mpmc_shm_connect(names.name, cfg, &child_err);
  if (ch2 == NULL) {
    _exit(TEST_EXIT_HEADER);
  }
  mpmc_shm_nonce gen2 = mpmc_shm_generation(ch2);
  if (write(pipes.ready_write, &gen2, sizeof(gen2)) != (ssize_t)sizeof(gen2)) {
    _exit(TEST_EXIT_REMOVED);
  }
  close(pipes.ready_write);
  char release = 0;
  if (read(pipes.done_read, &release, 1) != 1) {
    _exit(TEST_EXIT_LIVE);
  }
  close(pipes.done_read);
  mpmc_shm_close(ch2);
  _exit(0);
}

static void check_marked_removal(struct generation_names names) {
  /* The new generation has a live holder: remove marks it but must not
   * unlink. */
  mpmc_shm_status err = MPMC_SHM_OK;
  CHECK(mpmc_shm_remove(names.name, &err) == MPMC_SHM_OK);
  CHECK(err == MPMC_SHM_OK);
  CHECK(object_exists(names.internal));
}

static void finish_replacement(struct child_control control,
                               const char *internal) {
  const int wrote = write(control.done_fd, "x", 1) == 1;
  close(control.done_fd);
  int child_status = 0;
  const pid_t waited = waitpid(control.pid, &child_status, 0);
  const int child_ok =
      WIFEXITED(child_status) && WEXITSTATUS(child_status) == 0;

  /* The new holder's last close finishes the removal. */
  const int gone = shm_open(internal, O_RDWR, 0);
  if (gone >= 0) {
    close(gone);
  }
  CHECK(wrote);
  CHECK(waited == control.pid);
  CHECK(child_ok);
  CHECK(gone < 0);
}

static void read_child_generation(int ready_fd, const mpmc_shm_nonce *gen1) {
  mpmc_shm_nonce gen2;
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
  memset(&gen2, 0, sizeof(gen2));
  const ssize_t read_bytes = read(ready_fd, &gen2, sizeof(gen2));
  close(ready_fd);
  const int changed = gen1->lo != gen2.lo || gen1->hi != gen2.hi;
  CHECK(read_bytes == (ssize_t)sizeof(gen2));
  CHECK(changed);
}

static void test_live_replaced_new_generation(void) {
  char name[TEST_NAME_BYTES];
  mpmc_test_name(name, sizeof(name), "shm-core", "live-newgen");
  mpmc_shm_config cfg = mpmc_test_config(
      (mpmc_test_geometry){TEST_GEOMETRY_SLOTS, TEST_GEOMETRY_PAYLOAD});
  mpmc_shm_status err = MPMC_SHM_OK;
  mpmc_shm *ch1 = mpmc_shm_connect(name, &cfg, &err);
  CHECK(ch1 != NULL);
  if (ch1 == NULL) {
    return;
  }
  char internal[TEST_INTERNAL_BYTES];
  char dir[TEST_PATH_BYTES];
  char lock_path[TEST_LONG_PATH_BYTES];
  char live_path[TEST_LONG_PATH_BYTES];
  CHECK(mpmc_shm_test_internal_name(name, internal, sizeof(internal)) ==
        MPMC_SHM_OK);
  get_sidecar_paths(ch1, dir, sizeof(dir), lock_path, sizeof(lock_path),
                    live_path, sizeof(live_path));
  mpmc_shm_nonce gen1 = mpmc_shm_generation(ch1);

  const struct generation_names names = {
      .name = name, .internal = internal, .live_path = live_path};
  int ready_pipe[2];
  int done_pipe[2];
  CHECK(pipe(ready_pipe) == 0);
  CHECK(pipe(done_pipe) == 0);
  const struct child_pipes pipes = {.ready_read = ready_pipe[0],
                                    .ready_write = ready_pipe[1],
                                    .done_read = done_pipe[0],
                                    .done_write = done_pipe[1]};
  pid_t pid = fork();
  CHECK(pid >= 0);
  if (pid == 0) {
    replacement_child(names, &cfg, pipes);
  }

  close(ready_pipe[1]);
  close(done_pipe[0]);
  read_child_generation(ready_pipe[0], &gen1);

  check_marked_removal(names);

  /* Closing the old generation must not unlink the new object either. */
  mpmc_shm_close(ch1);
  CHECK(object_exists(internal));

  const struct child_control control = {.pid = pid, .done_fd = done_pipe[1]};
  finish_replacement(control, internal);
  (void)shm_unlink(internal);
  (void)unlink(live_path);
  (void)unlink(lock_path);
}

static void check_forced_eexist(const char *name, const mpmc_shm_config *cfg,
                                const char *internal) {
  /* Forced EEXIST with no object: fail closed and create nothing. */
  mpmc_shm_status err = MPMC_SHM_OK;
  mpmc_shm_test_arm_shm_open_eexist(1);
  mpmc_shm *channel = mpmc_shm_connect(name, cfg, &err);
  const mpmc_shm_status connect_status = err;
  mpmc_shm_test_arm_shm_open_eexist(0);
  const int absent = !object_exists(internal);
  CHECK(channel == NULL);
  CHECK(connect_status == MPMC_SHM_NAME_COLLISION);
  CHECK(absent);
}

static void create_foreign_object(const char *internal) {
  /* A pre-existing foreign object must not be initialized when the exclusive
   * create collides with it. */
  const int descriptor =
      shm_open(internal, O_RDWR | O_CREAT | O_EXCL, TEST_FILE_MODE);
  int truncated = 0;
  void *foreign = MAP_FAILED;
  if (descriptor >= 0) {
    // NOLINTNEXTLINE(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers): the literal is the value under test
    truncated = ftruncate(descriptor, 8192) == 0;
    foreign = mmap(NULL, TEST_PAGE_BYTES, PROT_READ | PROT_WRITE, MAP_SHARED,
                   descriptor, 0);
  }
  if (foreign != MAP_FAILED) {
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
    memcpy(foreign, "FOREIGN", TEST_FOREIGN_NAME_BYTES);
    (void)munmap(foreign, TEST_PAGE_BYTES);
  }
  if (descriptor >= 0) {
    close(descriptor);
  }
  CHECK(descriptor >= 0);
  CHECK(truncated);
  CHECK(foreign != MAP_FAILED);
}

static void check_foreign_object_preserved(const char *internal) {
  const int descriptor = shm_open(internal, O_RDWR, 0);
  void *foreign = MAP_FAILED;
  int preserved = 0;
  if (descriptor >= 0) {
    foreign = mmap(NULL, TEST_PAGE_BYTES, PROT_READ, MAP_SHARED, descriptor, 0);
  }
  if (foreign != MAP_FAILED) {
    // NOLINTNEXTLINE(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers): the literal is the value under test
    preserved = memcmp(foreign, "FOREIGN", 7) == 0;
    (void)munmap(foreign, TEST_PAGE_BYTES);
  }
  if (descriptor >= 0) {
    close(descriptor);
  }
  CHECK(descriptor >= 0);
  CHECK(foreign != MAP_FAILED);
  CHECK(preserved);
}

static void test_excl_eexist_hook(void) {
  char name[TEST_NAME_BYTES];
  mpmc_test_name(name, sizeof(name), "shm-core", "eexist-hook");
  mpmc_shm_config cfg = mpmc_test_config(
      (mpmc_test_geometry){TEST_GEOMETRY_SLOTS, TEST_GEOMETRY_PAYLOAD});
  char internal[TEST_INTERNAL_BYTES];
  char dir[TEST_PATH_BYTES];
  char lock_path[TEST_LONG_PATH_BYTES];
  char live_path[TEST_LONG_PATH_BYTES];
  CHECK(prepare_sidecars(name, &cfg, internal, sizeof(internal), dir,
                         sizeof(dir), lock_path, sizeof(lock_path), live_path,
                         sizeof(live_path)));
  (void)shm_unlink(internal);

  check_forced_eexist(name, &cfg, internal);
  create_foreign_object(internal);

  mpmc_shm_status err = MPMC_SHM_OK;
  mpmc_shm_test_arm_shm_open_eexist(1);
  mpmc_shm *channel = mpmc_shm_connect(name, &cfg, &err);
  CHECK(channel == NULL);
  CHECK(err == MPMC_SHM_CORRUPT);
  mpmc_shm_test_arm_shm_open_eexist(0);
  check_foreign_object_preserved(internal);
  CHECK(shm_unlink(internal) == 0);

  channel = mpmc_shm_connect(name, &cfg, &err);
  CHECK(channel != NULL);
  if (channel != NULL) {
    mpmc_shm_close(channel);
  }
  (void)mpmc_shm_remove(name, NULL);
  (void)unlink(live_path);
  (void)unlink(lock_path);
}

static void test_allocation_rollback(void) {
  char name[TEST_NAME_BYTES];
  mpmc_test_name(name, sizeof(name), "shm-core", "alloc-rollback");
  mpmc_shm_config cfg = mpmc_test_config(
      (mpmc_test_geometry){TEST_GEOMETRY_SLOTS, TEST_GEOMETRY_PAYLOAD});
  mpmc_shm_status err = MPMC_SHM_OK;
  char internal[TEST_INTERNAL_BYTES];
  char dir[TEST_PATH_BYTES];
  char lock_path[TEST_LONG_PATH_BYTES];
  char live_path[TEST_LONG_PATH_BYTES];
  CHECK(prepare_sidecars(name, &cfg, internal, sizeof(internal), dir,
                         sizeof(dir), lock_path, sizeof(lock_path), live_path,
                         sizeof(live_path)));
  (void)shm_unlink(internal);

  /* On Linux this forces posix_fallocate to report ENOSPC; the portable build
   * uses the same pre-prefix failure point (no SIGBUS is simulated). */
  mpmc_shm_test_arm_fallocate_failure(1);
  mpmc_shm *failed = mpmc_shm_connect(name, &cfg, &err);
  const mpmc_shm_status connect_status = err;
  mpmc_shm_test_arm_fallocate_failure(0);

  /* The object this call created was rolled back, and the .live record is
   * still the complete record written once before shm_open; it is never
   * rewritten while the generation is named. */
  const int absent = !object_exists(internal);
  struct stat metadata;
  const int stat_ok = stat(live_path, &metadata) == 0;
  const int size_ok = metadata.st_size == 64;

  mpmc_shm *channel = mpmc_shm_connect(name, &cfg, &err);
  if (channel != NULL) {
    mpmc_shm_close(channel);
  }
  (void)mpmc_shm_remove(name, NULL);
  (void)unlink(live_path);
  (void)unlink(lock_path);
  CHECK(failed == NULL);
  CHECK(connect_status == MPMC_SHM_NO_SPACE);
  CHECK(absent);
  CHECK(stat_ok);
  CHECK(size_ok);
  CHECK(channel != NULL);
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity): linear scenario composition; extracting helpers would hide the tested sequence
static void test_abi_gate(void) {
  char name[TEST_NAME_BYTES];
  mpmc_test_name(name, sizeof(name), "shm-core", "abi");
  mpmc_shm_config cfg = mpmc_test_config(
      (mpmc_test_geometry){TEST_GEOMETRY_SLOTS, TEST_GEOMETRY_WIDE_PAYLOAD});
  mpmc_shm_status err = MPMC_SHM_OK;

  /* The kernel ABI is a versioned 32-bit truncation; the atomic ABI is a
   * non-zero backend bitset.  A second attach must agree on the header. */
  const uint32_t expected = mpmc_shm_kernel_abi();
  const int scheme_ok =
      (mpmc_shm_kernel_abi() >> 28U) == MPMC_SHM_KERNEL_ABI_SCHEME;
  const int abi64_ok = mpmc_shm_kernel_abi64() != 0;
  const int atomic_abi_ok = mpmc_shm_atomic_abi() != 0;

  mpmc_shm *ch1 = mpmc_shm_connect(name, &cfg, &err);
  const int created = ch1 != NULL;
  if (ch1 == NULL) {
    CHECK(created);
    return;
  }
  mpmc_shm_test_set_kernel_abi(ch1, expected ^ UINT32_C(1));
  const mpmc_shm *bad = mpmc_shm_connect(name, &cfg, &err);
  const mpmc_shm_status bad_status = err;

  mpmc_shm_test_set_kernel_abi(ch1, expected);
  mpmc_shm *ch2 = mpmc_shm_connect(name, &cfg, &err);
  if (ch2 != NULL) {
    mpmc_shm_close(ch2);
  }
  mpmc_shm_close(ch1);
  (void)mpmc_shm_remove(name, NULL);
  CHECK(scheme_ok);
  CHECK(abi64_ok);
  CHECK(atomic_abi_ok);
  CHECK(created);
  CHECK(bad == NULL);
  CHECK(bad_status == MPMC_SHM_VERSION_MISMATCH);
  CHECK(ch2 != NULL);
}

/*
 * Base/head live-channel compatibility vector.
 *
 * Base commit 550eb53 emitted MPMC_GENERATED_KERNEL_DIGEST =
 * 3337966274801312337.  The canonical ABI hash sequence (domain string,
 * version/ABI tags, queue and descriptor geometry, prefix constants, and
 * header field offsets) is unchanged between 550eb53 and this build; only the
 * digest input differed.  Replaying that sequence with the base digest, and
 * confirmed by building the 550eb53 shared-memory translation unit, gives
 * kernel_abi64 = 6019101490980657178 and the versioned 32-bit truncation
 * kernel_abi = 0x1ced181a (485300250).
 *
 * The head rendered text hashes to 769867836274632867, kept only as the
 * generated-file integrity digest (MPMC_GENERATED_KERNEL_DIGEST).  The
 * live-channel fingerprint uses MPMC_GENERATED_KERNEL_ABI_DIGEST, pinned to
 * the base value, so base and head binaries accept each other's live
 * channels.
 */
enum { BASE_KERNEL_ABI32 = 485300250 };

static const uint64_t BASE_KERNEL_ABI64 = UINT64_C(6019101490980657178);

/* Bit 32 is above the low 32-bit truncation, so flipping it leaves the
 * separately pinned 32-bit field unchanged and only a full-width comparison
 * can reject the mutation. */
static const uint64_t BASE_KERNEL_ABI64_HIGH_BIT = UINT64_C(0x100000000);

/* Probe one attach attempt and close the channel when it is accepted.  The
 * vector test uses these so each gate assertion stays a single CHECK. */
static int kernel_abi_attach_accepts(const char *name,
                                     const mpmc_shm_config *cfg,
                                     mpmc_shm_status *err) {
  mpmc_shm *channel = mpmc_shm_connect(name, cfg, err);
  if (channel != NULL) {
    mpmc_shm_close(channel);
    return 1;
  }
  return 0;
}

static int kernel_abi_attach_rejects(const char *name,
                                     const mpmc_shm_config *cfg,
                                     mpmc_shm_status *err) {
  mpmc_shm *channel = mpmc_shm_connect(name, cfg, err);
  if (channel != NULL) {
    mpmc_shm_close(channel);
    return 0;
  }
  return *err == MPMC_SHM_VERSION_MISMATCH;
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity): linear scenario composition; extracting helpers would hide the tested sequence
static void test_kernel_abi_compatibility_vector(void) {
  char name[TEST_NAME_BYTES];
  mpmc_test_name(name, sizeof(name), "shm-core", "abi-base");
  mpmc_shm_config cfg = mpmc_test_config(
      (mpmc_test_geometry){TEST_GEOMETRY_SLOTS, TEST_GEOMETRY_WIDE_PAYLOAD});
  mpmc_shm_status err = MPMC_SHM_OK;

  const int abi_pair_ok =
      mpmc_shm_kernel_abi() == (uint32_t)BASE_KERNEL_ABI32 &&
      (mpmc_shm_kernel_abi() >> 28U) == MPMC_SHM_KERNEL_ABI_SCHEME;
  const int abi64_pinned = mpmc_shm_kernel_abi64() == BASE_KERNEL_ABI64;

  mpmc_shm *ch1 = mpmc_shm_connect(name, &cfg, &err);
  const int created = ch1 != NULL;
  if (ch1 == NULL) {
    CHECK(created);
    return;
  }

  /* The creator published the pinned base pair.  Rewrite the 32-bit gate with
   * the exact base value and require attach to accept it; the 64-bit field is
   * the same pinned value because the current function equals the base
   * vector. */
  mpmc_shm_test_set_kernel_abi(ch1, (uint32_t)BASE_KERNEL_ABI32);
  const int base_accepted = kernel_abi_attach_accepts(name, &cfg, &err);

  /* Keep the comparison live: a one-bit change at the pinned base value must
   * still reject the attach. */
  mpmc_shm_test_set_kernel_abi(ch1, (uint32_t)BASE_KERNEL_ABI32 ^ UINT32_C(1));
  const int toggled_rejected = kernel_abi_attach_rejects(name, &cfg, &err);

  /* Restore the 32-bit gate and exercise the 64-bit fingerprint on its own:
   * the pinned value accepts, and a one-bit change must reject with
   * MPMC_SHM_VERSION_MISMATCH even though the 32-bit truncation matches.
   * Flip bit 32, not bit 0: a comparison accidentally truncated to the low
   * 32 bits would still see the unchanged truncation, so only the full-width
   * check can reject this mutation.  The separate 32-bit field stays pinned
   * at BASE_KERNEL_ABI32 throughout. */
  mpmc_shm_test_set_kernel_abi(ch1, (uint32_t)BASE_KERNEL_ABI32);
  mpmc_shm_test_set_kernel_abi64(ch1, BASE_KERNEL_ABI64);
  const int pinned_accepted = kernel_abi_attach_accepts(name, &cfg, &err);

  mpmc_shm_test_set_kernel_abi64(ch1, BASE_KERNEL_ABI64 ^
                                          BASE_KERNEL_ABI64_HIGH_BIT);
  const int high_bit_rejected = kernel_abi_attach_rejects(name, &cfg, &err);

  mpmc_shm_test_set_kernel_abi64(ch1, BASE_KERNEL_ABI64);
  mpmc_shm_close(ch1);
  (void)mpmc_shm_remove(name, NULL);
  CHECK(abi_pair_ok);
  CHECK(abi64_pinned);
  CHECK(created);
  CHECK(base_accepted);
  CHECK(toggled_rejected);
  CHECK(pinned_accepted);
  CHECK(high_bit_rejected);
}

struct layout_case {
  uint64_t slots;
  uint64_t slot_size;
  uint64_t stride;
  uint64_t dataq_off;
  uint64_t freeq_off;
  uint64_t dataq_bytes;
  uint64_t freeq_bytes;
  uint64_t total_bytes;
};

static void check_layout_geometry(const struct layout_case *expected,
                                  const mpmc_shm_test_layout *layout) {
  CHECK(layout->slots == expected->slots);
  CHECK(layout->slot_size == expected->slot_size);
  CHECK(layout->slot_stride == expected->stride);
  CHECK(layout->data_off == UINT64_C(65536));
}

static void check_layout_queues(const struct layout_case *expected,
                                const mpmc_shm_test_layout *layout) {
  CHECK(layout->dataq_off == expected->dataq_off);
  CHECK(layout->freeq_off == expected->freeq_off);
  CHECK(layout->dataq_bytes == expected->dataq_bytes);
  CHECK(layout->freeq_bytes == expected->freeq_bytes);
  CHECK(layout->total_bytes == expected->total_bytes);
}

static void test_layout_golden(void) {
  static const struct layout_case cases[] = {
      /* Values independently evaluated from the Lean layout constants:
       * 4 KiB header, 64 KiB data offset, 2 KiB guards, 384-byte queue
       * header, 128-byte slot alignment. */
      {2, 1, 128, 67840, 70528, 640, 640, 71168},
      {4096, 64, 128, 591872, 1118592, 524672, 524672, 1643264},
      {4096, 4096, 4096, 16844800, 17371520, 524672, 524672, 17896192},
      {256, 1048576, 1048576, 268503040, 268538240, 33152, 33152, 268571392},
      {UINT64_C(16777216), 1, 128, UINT64_C(2147551232), UINT64_C(4295037312),
       UINT64_C(2147484032), UINT64_C(2147484032), UINT64_C(6442521344)},
      {2, UINT64_C(1073741824), UINT64_C(1073741824), UINT64_C(2147551232),
       UINT64_C(2147553920), 640, 640, UINT64_C(2147554560)},
  };
  enum { CASE_COUNT = sizeof(cases) / sizeof(cases[0]) };
  mpmc_shm_test_layout layouts[CASE_COUNT];
  mpmc_shm_status computed[CASE_COUNT];
  for (size_t i = 0; i < CASE_COUNT; ++i) {
    computed[i] = mpmc_shm_test_compute_layout(cases[i].slots,
                                               cases[i].slot_size, &layouts[i]);
  }
  mpmc_shm_test_layout ignored;
  const mpmc_shm_status odd_slots =
      mpmc_shm_test_compute_layout(3, 64, &ignored);
  const mpmc_shm_status zero_size =
      mpmc_shm_test_compute_layout(2, 0, &ignored);
  const mpmc_shm_status null_layout = mpmc_shm_test_compute_layout(2, 64, NULL);
  for (size_t i = 0; i < CASE_COUNT; ++i) {
    CHECK(computed[i] == MPMC_SHM_OK);
    check_layout_geometry(&cases[i], &layouts[i]);
    check_layout_queues(&cases[i], &layouts[i]);
  }
  CHECK(odd_slots == MPMC_SHM_INVALID_CONFIG);
  CHECK(zero_size == MPMC_SHM_INVALID_CONFIG);
  CHECK(null_layout == MPMC_SHM_INVALID);
}

struct status_text_case {
  mpmc_shm_status status;
  const char *text;
};

static void test_strerror_table(void) {
  static const struct status_text_case cases[] = {
      {MPMC_SHM_OK, "ok"},
      {MPMC_SHM_EMPTY, "empty"},
      {MPMC_SHM_NO_BUFFER, "no buffer"},
      {MPMC_SHM_TOO_LARGE, "message too large"},
      {MPMC_SHM_EXHAUSTED, "queue horizon exhausted"},
      {MPMC_SHM_REMOVED, "channel removed"},
      {MPMC_SHM_CORRUPT, "corrupt object or descriptor"},
      {MPMC_SHM_FORKED, "handle inherited across fork"},
      {MPMC_SHM_INVALID, "invalid handle or token"},
      {MPMC_SHM_INVALID_NAME, "invalid channel name"},
      {MPMC_SHM_INVALID_CONFIG, "invalid channel configuration"},
      {MPMC_SHM_TRUST_NOT_DECLARED, "peer trust not declared"},
      {MPMC_SHM_TIMEOUT, "lock timeout"},
      {MPMC_SHM_BUSY, "channel busy"},
      {MPMC_SHM_MISMATCH, "channel identity mismatch"},
      {MPMC_SHM_VERSION_MISMATCH, "channel version or ABI mismatch"},
      {MPMC_SHM_PERMISSION, "permission denied"},
      {MPMC_SHM_IO, "I/O error"},
      {MPMC_SHM_UNSUPPORTED, "unsupported platform or filesystem"},
      {MPMC_SHM_NO_SPACE, "no shared memory space"},
      {MPMC_SHM_NOT_FOUND, "channel not found"},
      {MPMC_SHM_NAME_COLLISION, "name collision"},
  };
  enum { CASE_COUNT = sizeof(cases) / sizeof(cases[0]) };
  const char *results[CASE_COUNT];

  /* Act */
  for (size_t i = 0; i < CASE_COUNT; ++i) {
    results[i] = mpmc_shm_strerror(cases[i].status);
  }

  /* Assert */
  for (size_t i = 0; i < CASE_COUNT; ++i) {
    CHECK(results[i] != NULL);
    CHECK(strcmp(results[i], cases[i].text) == 0);
  }
}

static mpmc_shm *open_hot_path_channel(const char *tag, char *name,
                                       size_t name_bytes) {
  mpmc_test_name(name, name_bytes, "shm-core", tag);
  const mpmc_shm_config cfg = mpmc_test_config(
      (mpmc_test_geometry){TEST_GEOMETRY_SLOTS, TEST_GEOMETRY_PAYLOAD});
  mpmc_shm_status err = MPMC_SHM_OK;
  mpmc_shm *channel = mpmc_shm_connect(name, &cfg, &err);
  CHECK(channel != NULL);
  return channel;
}

static void test_hot_path_invalid_send_reserve(void) {
  /* Arrange */
  char name[TEST_NAME_BYTES];
  mpmc_shm *channel =
      open_hot_path_channel("hot-invalid-send", name, sizeof(name));
  if (channel == NULL) {
    return;
  }
  void *buffer = NULL;
  uint64_t capacity = 0;
  mpmc_shm_ticket ticket = {0};

  /* Act */
  const mpmc_shm_status send_null_channel = mpmc_shm_send(NULL, NULL, 0);
  const mpmc_shm_status send_null_data = mpmc_shm_send(channel, NULL, 1);
  const mpmc_shm_status reserve_null_channel =
      mpmc_shm_try_reserve(NULL, &buffer, &capacity, &ticket);
  const mpmc_shm_status reserve_null_buffer =
      mpmc_shm_try_reserve(channel, NULL, &capacity, &ticket);
  const mpmc_shm_status reserve_null_capacity =
      mpmc_shm_try_reserve(channel, &buffer, NULL, &ticket);
  const mpmc_shm_status reserve_null_ticket =
      mpmc_shm_try_reserve(channel, &buffer, &capacity, NULL);

  /* Assert */
  CHECK(send_null_channel == MPMC_SHM_INVALID);
  CHECK(send_null_data == MPMC_SHM_INVALID);
  CHECK(reserve_null_channel == MPMC_SHM_INVALID);
  CHECK(reserve_null_buffer == MPMC_SHM_INVALID);
  CHECK(reserve_null_capacity == MPMC_SHM_INVALID);
  CHECK(reserve_null_ticket == MPMC_SHM_INVALID);

  mpmc_shm_close(channel);
  (void)mpmc_shm_remove(name, NULL);
}

static void test_hot_path_invalid_publish_cancel(void) {
  /* Arrange */
  char name[TEST_NAME_BYTES];
  mpmc_shm *channel =
      open_hot_path_channel("hot-invalid-publish", name, sizeof(name));
  if (channel == NULL) {
    return;
  }
  mpmc_shm_ticket ticket = {0};
  mpmc_shm_ticket foreign_ticket = {.owner = channel,
                                    .slot = TEST_GEOMETRY_SLOTS};
  mpmc_shm_ticket null_owner_ticket = {.owner = NULL, .slot = 0};

  /* Act */
  const mpmc_shm_status publish_null_ticket =
      mpmc_shm_publish(channel, NULL, 0);
  const mpmc_shm_status publish_foreign_ticket =
      mpmc_shm_publish(channel, &foreign_ticket, 0);
  const mpmc_shm_status publish_null_owner =
      mpmc_shm_publish(channel, &null_owner_ticket, 0);
  const mpmc_shm_status cancel_null_channel = mpmc_shm_cancel(NULL, &ticket);
  const mpmc_shm_status cancel_null_ticket = mpmc_shm_cancel(channel, NULL);
  const mpmc_shm_status cancel_foreign_ticket =
      mpmc_shm_cancel(channel, &foreign_ticket);

  /* Assert */
  CHECK(publish_null_ticket == MPMC_SHM_INVALID);
  CHECK(publish_foreign_ticket == MPMC_SHM_INVALID);
  CHECK(publish_null_owner == MPMC_SHM_INVALID);
  CHECK(cancel_null_channel == MPMC_SHM_INVALID);
  CHECK(cancel_null_ticket == MPMC_SHM_INVALID);
  CHECK(cancel_foreign_ticket == MPMC_SHM_INVALID);

  mpmc_shm_close(channel);
  (void)mpmc_shm_remove(name, NULL);
}

static void test_hot_path_invalid_receive_release(void) {
  /* Arrange */
  char name[TEST_NAME_BYTES];
  mpmc_shm *channel =
      open_hot_path_channel("hot-invalid-recv", name, sizeof(name));
  if (channel == NULL) {
    return;
  }
  mpmc_shm_message message = {0};
  mpmc_shm_message foreign_message = {
      .owner = channel, .slot = TEST_GEOMETRY_SLOTS, .len = 0, .data = NULL};
  mpmc_shm_message null_owner_message = {
      .owner = NULL, .slot = 0, .len = 0, .data = NULL};

  /* Act */
  const mpmc_shm_status recv_null_channel = mpmc_shm_try_recv(NULL, &message);
  const mpmc_shm_status recv_null_message = mpmc_shm_try_recv(channel, NULL);
  const mpmc_shm_status release_null_channel = mpmc_shm_release(NULL, &message);
  const mpmc_shm_status release_null_message = mpmc_shm_release(channel, NULL);
  const mpmc_shm_status release_foreign_message =
      mpmc_shm_release(channel, &foreign_message);
  const mpmc_shm_status release_null_owner =
      mpmc_shm_release(channel, &null_owner_message);

  /* Assert */
  CHECK(recv_null_channel == MPMC_SHM_INVALID);
  CHECK(recv_null_message == MPMC_SHM_INVALID);
  CHECK(release_null_channel == MPMC_SHM_INVALID);
  CHECK(release_null_message == MPMC_SHM_INVALID);
  CHECK(release_foreign_message == MPMC_SHM_INVALID);
  CHECK(release_null_owner == MPMC_SHM_INVALID);

  mpmc_shm_close(channel);
  (void)mpmc_shm_remove(name, NULL);
}

static void test_hot_path_invalid_requeue(void) {
  /* Arrange */
  char name[TEST_NAME_BYTES];
  mpmc_shm *channel =
      open_hot_path_channel("hot-invalid-requeue", name, sizeof(name));
  if (channel == NULL) {
    return;
  }
  mpmc_shm_message message = {0};
  mpmc_shm_message foreign_message = {
      .owner = channel, .slot = TEST_GEOMETRY_SLOTS, .len = 0, .data = NULL};
  mpmc_shm_message null_owner_message = {
      .owner = NULL, .slot = 0, .len = 0, .data = NULL};
  mpmc_shm_message oversize_message = {.owner = channel,
                                       .slot = 0,
                                       .len = TEST_GEOMETRY_PAYLOAD + 1,
                                       .data = NULL};

  /* Act */
  const mpmc_shm_status requeue_null_channel = mpmc_shm_requeue(NULL, &message);
  const mpmc_shm_status requeue_null_message = mpmc_shm_requeue(channel, NULL);
  const mpmc_shm_status requeue_foreign_message =
      mpmc_shm_requeue(channel, &foreign_message);
  const mpmc_shm_status requeue_null_owner =
      mpmc_shm_requeue(channel, &null_owner_message);
  const mpmc_shm_status requeue_oversize =
      mpmc_shm_requeue(channel, &oversize_message);

  /* Assert */
  CHECK(requeue_null_channel == MPMC_SHM_INVALID);
  CHECK(requeue_null_message == MPMC_SHM_INVALID);
  CHECK(requeue_foreign_message == MPMC_SHM_INVALID);
  CHECK(requeue_null_owner == MPMC_SHM_INVALID);
  CHECK(requeue_oversize == MPMC_SHM_CORRUPT);

  mpmc_shm_close(channel);
  (void)mpmc_shm_remove(name, NULL);
}

static void test_hot_path_null_accessors(void) {
  /* Act */
  const uint64_t null_capacity = mpmc_shm_capacity(NULL);
  const uint64_t null_slot_size = mpmc_shm_slot_size(NULL);
  const mpmc_shm_nonce null_generation = mpmc_shm_generation(NULL);

  /* Assert */
  CHECK(null_capacity == 0);
  CHECK(null_slot_size == 0);
  CHECK(null_generation.lo == 0);
  CHECK(null_generation.hi == 0);
}

static void test_hot_path_exhausted_producer(void) {
  /* Arrange */
  char name[TEST_NAME_BYTES];
  mpmc_shm *channel =
      open_hot_path_channel("hot-exhausted-send", name, sizeof(name));
  if (channel == NULL) {
    return;
  }
  void *buffer = NULL;
  uint64_t capacity = 0;
  mpmc_shm_ticket reserve_ticket = {0};
  mpmc_shm_ticket publish_ticket = {.owner = channel, .slot = 0};
  mpmc_shm_ticket cancel_ticket = {.owner = channel, .slot = 0};
  char payload[TEST_GEOMETRY_PAYLOAD];

  /* Act */
  mpmc_shm_test_exhaust_data_queue(channel);
  const mpmc_shm_status reserve_status =
      mpmc_shm_try_reserve(channel, &buffer, &capacity, &reserve_ticket);
  const mpmc_shm_status send_status =
      mpmc_shm_send(channel, payload, sizeof(payload));
  const mpmc_shm_status publish_status =
      mpmc_shm_publish(channel, &publish_ticket, 0);
  const mpmc_shm_status cancel_status =
      mpmc_shm_cancel(channel, &cancel_ticket);

  /* Assert */
  CHECK(reserve_status == MPMC_SHM_EXHAUSTED);
  CHECK(send_status == MPMC_SHM_EXHAUSTED);
  CHECK(publish_status == MPMC_SHM_EXHAUSTED);
  CHECK(cancel_status == MPMC_SHM_EXHAUSTED);

  mpmc_shm_close(channel);
  (void)mpmc_shm_remove(name, NULL);
}

static void test_hot_path_exhausted_consumer(void) {
  /* Arrange */
  char name[TEST_NAME_BYTES];
  mpmc_shm *channel =
      open_hot_path_channel("hot-exhausted-recv", name, sizeof(name));
  if (channel == NULL) {
    return;
  }
  mpmc_shm_message message = {0};
  mpmc_shm_message requeue_message = {
      .owner = channel, .slot = 0, .len = 0, .data = NULL};
  char payload[TEST_GEOMETRY_PAYLOAD];

  /* Act */
  mpmc_shm_test_exhaust_data_queue(channel);
  const mpmc_shm_status recv_status = mpmc_shm_try_recv(channel, &message);
  const mpmc_shm_status requeue_status =
      mpmc_shm_requeue(channel, &requeue_message);
  mpmc_shm_test_restore_limits(channel);
  const mpmc_shm_status restored_send =
      mpmc_shm_send(channel, payload, sizeof(payload));
  mpmc_shm_message restored_message = {0};
  const mpmc_shm_status restored_recv =
      mpmc_shm_try_recv(channel, &restored_message);

  /* Assert */
  CHECK(recv_status == MPMC_SHM_EXHAUSTED);
  CHECK(requeue_status == MPMC_SHM_EXHAUSTED);
  CHECK(restored_send == MPMC_SHM_OK);
  CHECK(restored_recv == MPMC_SHM_OK);

  if (restored_recv == MPMC_SHM_OK) {
    (void)mpmc_shm_release(channel, &restored_message);
  }
  mpmc_shm_close(channel);
  (void)mpmc_shm_remove(name, NULL);
}

static int probe_forked_hot_path(mpmc_shm *channel) {
  mpmc_shm_ticket ticket = {.owner = channel, .slot = 0};
  mpmc_shm_message message = {
      .owner = channel, .slot = 0, .len = 0, .data = NULL};
  void *buffer = NULL;
  uint64_t capacity = 0;
  mpmc_shm_ticket reserve_ticket = {0};
  const mpmc_shm_status send_status = mpmc_shm_send(channel, "x", 1);
  const mpmc_shm_status reserve_status =
      mpmc_shm_try_reserve(channel, &buffer, &capacity, &reserve_ticket);
  const mpmc_shm_status publish_status = mpmc_shm_publish(channel, &ticket, 0);
  const mpmc_shm_status cancel_status = mpmc_shm_cancel(channel, &ticket);
  const mpmc_shm_status recv_status = mpmc_shm_try_recv(channel, &message);
  const mpmc_shm_status release_status = mpmc_shm_release(channel, &message);
  const mpmc_shm_status requeue_status = mpmc_shm_requeue(channel, &message);
  return send_status == MPMC_SHM_FORKED && reserve_status == MPMC_SHM_FORKED &&
         publish_status == MPMC_SHM_FORKED &&
         cancel_status == MPMC_SHM_FORKED && recv_status == MPMC_SHM_FORKED &&
         release_status == MPMC_SHM_FORKED && requeue_status == MPMC_SHM_FORKED;
}

static void test_forked_hot_path_guards(void) {
  /* Arrange */
  char name[TEST_NAME_BYTES];
  mpmc_test_name(name, sizeof(name), "shm-core", "hot-forked");
  mpmc_shm_config cfg = mpmc_test_config(
      (mpmc_test_geometry){TEST_GEOMETRY_SLOTS, TEST_GEOMETRY_PAYLOAD});
  mpmc_shm_status err = MPMC_SHM_OK;
  mpmc_shm *channel = mpmc_shm_connect(name, &cfg, &err);
  if (channel == NULL) {
    CHECK(channel != NULL);
    return;
  }

  /* Act */
  // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <sys/types.h> to pid_t
  const pid_t pid = fork();
  const int forked = pid >= 0;
  if (forked && pid == 0) {
    /* A normal exit flushes the child's profile so the covered FORKED arms
     * are visible to the coverage lane; only the crash tests use _exit. */
    // NOLINTNEXTLINE(concurrency-mt-unsafe): the forked child is single-threaded and must run normal exit to flush its coverage profile
    exit(probe_forked_hot_path(channel) ? 0 : 1);
  }
  int child_status = 0;
  // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <sys/types.h> to pid_t
  const pid_t waited = forked ? waitpid(pid, &child_status, 0) : -1;
  const int child_ok =
      forked &&
      // NOLINTNEXTLINE(misc-include-cleaner): Linux 18.1.8 glibc header model does not map <sys/wait.h> to WIFEXITED or WEXITSTATUS
      WIFEXITED(child_status) && WEXITSTATUS(child_status) == 0;

  /* Assert */
  CHECK(forked);
  CHECK(waited == pid);
  CHECK(child_ok);

  mpmc_shm_close(channel);
  (void)mpmc_shm_remove(name, NULL);
}

static void test_hook_guard_null_channel(void) {
  /* Arrange */
  char name[TEST_NAME_BYTES];
  mpmc_shm *channel =
      open_hot_path_channel("hook-guard-null", name, sizeof(name));
  if (channel == NULL) {
    return;
  }
  char internal[TEST_INTERNAL_BYTES];

  /* Act */
  const uint64_t null_base = mpmc_shm_test_mapping_base(NULL);
  const uint64_t null_bytes = mpmc_shm_test_mapping_bytes(NULL);
  const int null_inject = mpmc_shm_test_inject_descriptor(NULL, 0);
  const mpmc_shm_status null_name =
      mpmc_shm_test_internal_name(NULL, internal, sizeof(internal));
  mpmc_shm_test_corrupt_prefix(NULL);
  mpmc_shm_test_set_kernel_abi(NULL, 0);
  mpmc_shm_test_set_kernel_abi64(NULL, 0);
  mpmc_shm_test_set_crash_point(MPMC_SHM_TEST_CRASH_NONE);
  mpmc_shm_test_exhaust_data_queue(NULL);
  mpmc_shm_test_restore_limits(NULL);
  mpmc_shm_test_reset_release_attempts();
  const uint64_t reset_attempts = mpmc_shm_test_release_attempts();

  /* Assert */
  CHECK(null_base == 0);
  CHECK(null_bytes == 0);
  CHECK(null_inject == -1);
  CHECK(null_name == MPMC_SHM_INVALID_NAME);
  CHECK(reset_attempts == 0);

  mpmc_shm_close(channel);
  (void)mpmc_shm_remove(name, NULL);
}

static void test_hook_guard_name_edges(void) {
  /* Arrange */
  char name[TEST_NAME_BYTES];
  mpmc_test_name(name, sizeof(name), "shm-core", "hook-name");
  char internal[TEST_INTERNAL_BYTES];

  /* Act */
  const mpmc_shm_status bad_name =
      mpmc_shm_test_internal_name("bad/name", internal, sizeof(internal));
  const mpmc_shm_status null_out =
      mpmc_shm_test_internal_name(name, NULL, sizeof(internal));
  const mpmc_shm_status small_out =
      mpmc_shm_test_internal_name(name, internal, sizeof(internal) - 1);
  const mpmc_shm_status valid_name = mpmc_shm_test_validate_name(name);
  const mpmc_shm_status invalid_name = mpmc_shm_test_validate_name("bad/name");

  /* Assert */
  CHECK(bad_name == MPMC_SHM_INVALID_NAME);
  CHECK(null_out == MPMC_SHM_INVALID);
  CHECK(small_out == MPMC_SHM_INVALID);
  CHECK(valid_name == MPMC_SHM_OK);
  CHECK(invalid_name == MPMC_SHM_INVALID_NAME);
}

static void test_hook_guard_sidecar_paths(void) {
  /* Arrange */
  char name[TEST_NAME_BYTES];
  mpmc_shm *channel =
      open_hot_path_channel("hook-guard-sidecar", name, sizeof(name));
  if (channel == NULL) {
    return;
  }
  char sidecar_dir[TEST_PATH_BYTES];
  char sidecar_lock[TEST_NAME_BYTES];
  char sidecar_live[TEST_NAME_BYTES];
  const size_t dir_bytes = sizeof(sidecar_dir);
  const size_t lock_bytes = sizeof(sidecar_lock);
  const size_t live_bytes = sizeof(sidecar_live);

  /* Act */
  const mpmc_shm_status null_channel =
      mpmc_shm_test_sidecar_paths(NULL, sidecar_dir, dir_bytes, sidecar_lock,
                                  lock_bytes, sidecar_live, live_bytes);
  const mpmc_shm_status null_dir =
      mpmc_shm_test_sidecar_paths(channel, NULL, dir_bytes, sidecar_lock,
                                  lock_bytes, sidecar_live, live_bytes);
  const mpmc_shm_status null_lock =
      mpmc_shm_test_sidecar_paths(channel, sidecar_dir, dir_bytes, NULL,
                                  lock_bytes, sidecar_live, live_bytes);
  const mpmc_shm_status null_live =
      mpmc_shm_test_sidecar_paths(channel, sidecar_dir, dir_bytes, sidecar_lock,
                                  lock_bytes, NULL, live_bytes);
  const mpmc_shm_status small_dir =
      mpmc_shm_test_sidecar_paths(channel, sidecar_dir, 0, sidecar_lock,
                                  lock_bytes, sidecar_live, live_bytes);
  const mpmc_shm_status small_lock =
      mpmc_shm_test_sidecar_paths(channel, sidecar_dir, dir_bytes, sidecar_lock,
                                  0, sidecar_live, live_bytes);
  const mpmc_shm_status small_live =
      mpmc_shm_test_sidecar_paths(channel, sidecar_dir, dir_bytes, sidecar_lock,
                                  lock_bytes, sidecar_live, 0);

  /* Assert */
  CHECK(null_channel == MPMC_SHM_INVALID);
  CHECK(null_dir == MPMC_SHM_INVALID);
  CHECK(null_lock == MPMC_SHM_INVALID);
  CHECK(null_live == MPMC_SHM_INVALID);
  CHECK(small_dir == MPMC_SHM_INVALID);
  CHECK(small_lock == MPMC_SHM_INVALID);
  CHECK(small_live == MPMC_SHM_INVALID);

  mpmc_shm_close(channel);
  (void)mpmc_shm_remove(name, NULL);
}

static void test_release_attempt_counter(void) {
  /* Arrange */
  char name[TEST_NAME_BYTES];
  mpmc_test_name(name, sizeof(name), "shm-core", "release-count");
  mpmc_shm_config cfg = mpmc_test_config(
      (mpmc_test_geometry){TEST_GEOMETRY_SLOTS, TEST_GEOMETRY_PAYLOAD});
  mpmc_shm_status err = MPMC_SHM_OK;
  mpmc_shm *channel = mpmc_shm_connect(name, &cfg, &err);
  CHECK(channel != NULL);
  if (channel == NULL) {
    return;
  }
  char payload[TEST_GEOMETRY_PAYLOAD] = {0};
  mpmc_shm_message message = {0};
  mpmc_shm_test_reset_release_attempts();
  const mpmc_shm_status sent = mpmc_shm_send(channel, payload, sizeof(payload));
  const mpmc_shm_status received = mpmc_shm_try_recv(channel, &message);
  const uint64_t before_release = mpmc_shm_test_release_attempts();

  /* Act */
  const mpmc_shm_status released = mpmc_shm_release(channel, &message);
  const uint64_t after_release = mpmc_shm_test_release_attempts();

  /* Assert */
  CHECK(sent == MPMC_SHM_OK);
  CHECK(received == MPMC_SHM_OK);
  CHECK(before_release == 0);
  CHECK(released == MPMC_SHM_OK);
  CHECK(after_release == 1);

  mpmc_shm_test_reset_release_attempts();
  mpmc_shm_close(channel);
  (void)mpmc_shm_remove(name, NULL);
}

int main(void) {
  test_layout_golden();
  test_two_mappings();
  test_corrupt_descriptor();
  test_manual_recovery_prefix();
  test_excl_collision();
  test_crash_reclaim_and_remove();
  test_sidecar_lifecycle();
  test_live_record_replacement();
  test_creator_crash_points();
  test_recovery_requires_bound_witness();
  test_live_replaced_new_generation();
  test_excl_eexist_hook();
  test_allocation_rollback();
  test_abi_gate();
  test_kernel_abi_compatibility_vector();
  test_strerror_table();
  test_hot_path_invalid_send_reserve();
  test_hot_path_invalid_publish_cancel();
  test_hot_path_invalid_receive_release();
  test_hot_path_invalid_requeue();
  test_hot_path_null_accessors();
  test_hot_path_exhausted_producer();
  test_hot_path_exhausted_consumer();
  test_forked_hot_path_guards();
  test_hook_guard_null_channel();
  test_hook_guard_name_edges();
  test_hook_guard_sidecar_paths();
  test_release_attempt_counter();
  if (failures != 0) {
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): writes one fixed-format diagnostic to a stdio stream, not a caller buffer; Annex-K fprintf_s is unavailable on Linux and macOS
    (void)fprintf(stderr, "%d shm core failure(s)\n", failures);
    return 1;
  }
  puts("shm_core: ok");
  return 0;
}
