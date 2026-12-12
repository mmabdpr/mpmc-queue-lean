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
 * Lifecycle stress: concurrent attach/close/remove plus the creator cold path.
 *
 * MPMC_SHM_STRESS_ITERS selects the number of lifecycle rounds (default 8, so
 * the ordinary CTest run stays fast; set it to 10000 for a soak).  Every round
 * forks 32 attachers, waits until all of them hold the channel, optionally
 * removes with holders present, closes the creator, then releases the
 * attachers.  The test also checks that the parent's descriptor count returns
 * to its starting value and that each round removes its channel and sidecars.
 *
 * This translation unit links a MPMC_SHM_TESTING copy of src/mpmc_shm.c so it
 * can recover the exact sidecar paths for cleanup; it is not part of the
 * shipped library.
 *
 * AAA exception: this is a stress/protocol test. Each round arranges the
 * children and pipes, performs the lifecycle operations, and then asserts the
 * accumulated observations. Per-child pipe protocol checks stay beside their
 * read or write because they gate the next protocol step.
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

#include <dirent.h>
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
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
  STRESS_CHILDREN = 32,
  STRESS_DEFAULT_ITERS = 8,
  MAP_RETRY_ATTEMPTS = 128,
  SEND_RETRY_ATTEMPTS = 16,
  DECIMAL_BASE = 10,
  MAX_ITERATIONS = 100000,
  PATH_BYTES = 4096,
  LONG_PATH_BYTES = 4200,
  INTERNAL_BYTES = 40,
  NAME_BYTES = 64,
  LONG_NAME_BYTES = 96,
  GEOMETRY_SLOTS = 8,
  GEOMETRY_SLOT_BYTES = 64,
  EXIT_START_READ = 11,
  EXIT_CONNECT = 12,
  EXIT_ATTACH_REPORT = 13,
  EXIT_RELEASE = 14,
  EXIT_REPORT = 15,
};

static int stress_iterations(void) {
  /* Read during single-threaded startup: `main` calls this before any
   * attacher process or worker thread exists, and the environment is never
   * modified afterwards. */
  // NOLINTNEXTLINE(concurrency-mt-unsafe): startup-fixed environment
  const char *value = getenv("MPMC_SHM_STRESS_ITERS");
  if (value == NULL || *value == '\0') {
    return STRESS_DEFAULT_ITERS;
  }
  char *end = NULL;
  long parsed = strtol(value, &end, DECIMAL_BASE);
  if (end == value || *end != '\0' || parsed < 0) {
    return STRESS_DEFAULT_ITERS;
  }
  if (parsed > MAX_ITERATIONS) {
    parsed = MAX_ITERATIONS;
  }
  return (int)parsed;
}

static int count_open_fds(void) {
#if defined(__APPLE__)
  const char *path = "/dev/fd";
#else
  const char *path = "/proc/self/fd";
#endif
  DIR *dir = opendir(path);
  if (dir == NULL) {
    return -1;
  }
  int count = 0;
  // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <dirent.h> to dirent
  struct dirent *entry = NULL;
  /* Parent-only descriptor census: each call opens a private DIR stream and
   * no other thread or process iteration shares it. */
  // NOLINTNEXTLINE(concurrency-mt-unsafe): private DIR stream, parent-only
  while ((entry = readdir(dir)) != NULL) {
    if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) {
      continue;
    }
    ++count;
  }
  closedir(dir);
  return count;
}

static mpmc_shm *connect_retry(const char *name, const mpmc_shm_config *cfg,
                               mpmc_shm_status *status) {
  for (unsigned attempt = 0; attempt < MAP_RETRY_ATTEMPTS; ++attempt) {
    mpmc_shm *channel = mpmc_shm_connect(name, cfg, status);
    if (channel != NULL) {
      return channel;
    }
    if (*status != MPMC_SHM_BUSY && *status != MPMC_SHM_TIMEOUT) {
      return NULL;
    }
    sched_yield();
  }
  return NULL;
}

static int child_attach(const char *name, const mpmc_shm_config *cfg,
                        int start_fd, int attached_fd, int release_fd) {
  char signal = 0;
  if (read(start_fd, &signal, 1) != 1) {
    _exit(EXIT_START_READ);
  }
  close(start_fd);
  mpmc_shm_status status = MPMC_SHM_OK;
  mpmc_shm *channel = connect_retry(name, cfg, &status);
  if (channel == NULL) {
    char failed = 0;
    if (write(attached_fd, &failed, 1) != 1) {
      /* The parent reads one byte per child; a failed report is an EOF and
       * therefore a test failure, not a protocol failure. */
      close(attached_fd);
      close(release_fd);
      _exit(EXIT_REPORT);
    }
    close(attached_fd);
    close(release_fd);
    _exit(EXIT_CONNECT);
  }
  uint64_t value = (uint64_t)getpid();
  for (unsigned attempt = 0; attempt < SEND_RETRY_ATTEMPTS; ++attempt) {
    mpmc_shm_status send = mpmc_shm_send(channel, &value, sizeof(value));
    if (send == MPMC_SHM_OK || send == MPMC_SHM_REMOVED) {
      break;
    }
    sched_yield();
  }
  if (write(attached_fd, &signal, 1) != 1) {
    mpmc_shm_close(channel);
    _exit(EXIT_ATTACH_REPORT);
  }
  close(attached_fd);
  if (read(release_fd, &signal, 1) != 1) {
    mpmc_shm_close(channel);
    _exit(EXIT_RELEASE);
  }
  close(release_fd);
  mpmc_shm_close(channel);
  return 0;
}

struct iteration_paths {
  char sidecar_dir[PATH_BYTES];
  char lock_path[LONG_PATH_BYTES];
  char live_path[LONG_PATH_BYTES];
  char internal[INTERNAL_BYTES];
};

struct attach_pipes {
  int start[2];
  int attached[2];
  int release[2];
};

static void prepare_paths(const char *name, mpmc_shm *creator,
                          struct iteration_paths *paths) {
  char lock_name[NAME_BYTES];
  char live_name[NAME_BYTES];
  const mpmc_shm_status internal_status = mpmc_shm_test_internal_name(
      name, paths->internal, sizeof(paths->internal));
  const mpmc_shm_status sidecar_status = mpmc_shm_test_sidecar_paths(
      creator, paths->sidecar_dir, sizeof(paths->sidecar_dir), lock_name,
      sizeof(lock_name), live_name, sizeof(live_name));
  mpmc_test_format(paths->lock_path, sizeof(paths->lock_path), "%s/%s",
                   paths->sidecar_dir, lock_name);
  mpmc_test_format(paths->live_path, sizeof(paths->live_path), "%s/%s",
                   paths->sidecar_dir, live_name);
  CHECK(internal_status == MPMC_SHM_OK);
  CHECK(sidecar_status == MPMC_SHM_OK);
}

static void spawn_attachers(
    const char *name, const mpmc_shm_config *cfg, struct attach_pipes *pipes,
    // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <sys/types.h> to pid_t
    pid_t children[STRESS_CHILDREN], int *spawned) {
  *spawned = 0;
  for (int i = 0; i < STRESS_CHILDREN; ++i) {
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (pid < 0) {
      break;
    }
    if (pid == 0) {
      close(pipes->start[1]);
      close(pipes->attached[0]);
      close(pipes->release[1]);
      int result = child_attach(name, cfg, pipes->start[0], pipes->attached[1],
                                pipes->release[0]);
      _exit(result);
    }
    children[(*spawned)++] = pid;
  }
  close(pipes->start[0]);
  close(pipes->attached[1]);
  close(pipes->release[0]);
}

struct signal_spec {
  unsigned count;
  char value;
};

static void write_signal(int descriptor, struct signal_spec spec) {
  for (unsigned i = 0; i < spec.count; ++i) {
    CHECK(write(descriptor, &spec.value, 1) == 1);
  }
}

struct attached_reader {
  int descriptor;
  unsigned expected;
};

static int count_attached(struct attached_reader reader) {
  int attached = 0;
  for (unsigned i = 0; i < reader.expected; ++i) {
    char byte = 0;
    CHECK(read(reader.descriptor, &byte, 1) == 1);
    if (byte == 'x') {
      ++attached;
    }
  }
  return attached;
}

static void remove_if_due(int iteration, const char *name,
                          mpmc_shm_status *err) {
  /* Every few rounds, retire the channel while the attachers still hold it.
   * remove must mark, not unlink. */
  if ((iteration % 3) == 0) {
    mpmc_shm_status remove_status = mpmc_shm_remove(name, err);
    CHECK(remove_status == MPMC_SHM_OK || remove_status == MPMC_SHM_NOT_FOUND);
  }
}

static void wait_for_children(const pid_t *children, int spawned) {
  for (int i = 0; i < spawned; ++i) {
    int status = 0;
    CHECK(waitpid(children[i], &status, 0) == children[i]);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
  }
}

static void cleanup_round(const char *name,
                          const struct iteration_paths *paths) {
  /* Idempotent cleanup, then verify nothing about this round persists. */
  (void)mpmc_shm_remove(name, NULL);
  // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <fcntl.h> to O_RDWR
  int descriptor = shm_open(paths->internal, O_RDWR, 0);
  CHECK(descriptor < 0);
  if (descriptor >= 0) {
    close(descriptor);
    (void)shm_unlink(paths->internal);
  }
  (void)unlink(paths->live_path);
  (void)unlink(paths->lock_path);
  struct stat metadata;
  CHECK(stat(paths->live_path, &metadata) != 0);
  CHECK(stat(paths->lock_path, &metadata) != 0);
}

static void run_iteration(int iteration, const mpmc_shm_config *cfg,
                          struct iteration_paths *paths) {
  char name[LONG_NAME_BYTES];
  mpmc_test_format(name, sizeof(name), "shm-stress-%ld-%d", (long)getpid(),
                   iteration);
  mpmc_shm_status err = MPMC_SHM_OK;
  mpmc_shm *creator = mpmc_shm_connect(name, cfg, &err);
  CHECK(creator != NULL);
  if (creator == NULL) {
    return;
  }
  prepare_paths(name, creator, paths);

  struct attach_pipes pipes;
  CHECK(pipe(pipes.start) == 0);
  CHECK(pipe(pipes.attached) == 0);
  CHECK(pipe(pipes.release) == 0);

  // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <sys/types.h> to pid_t
  pid_t children[STRESS_CHILDREN];
  int spawned = 0;
  spawn_attachers(name, cfg, &pipes, children, &spawned);
  /* Each child opens its own .live handle; the creator stays alive until every
   * attacher reports success, so all of them attach to this generation. */
  char signal = 'x';
  write_signal(pipes.start[1], (struct signal_spec){(unsigned)spawned, signal});
  close(pipes.start[1]);

  int attached = count_attached(
      (struct attached_reader){pipes.attached[0], (unsigned)spawned});
  close(pipes.attached[0]);
  CHECK(spawned == STRESS_CHILDREN);
  CHECK(attached == spawned);

  remove_if_due(iteration, name, &err);

  /* The creator's last close races with the attachers' SH locks. */
  mpmc_shm_close(creator);

  write_signal(pipes.release[1],
               (struct signal_spec){(unsigned)spawned, signal});
  close(pipes.release[1]);
  wait_for_children(children, spawned);
  cleanup_round(name, paths);
}

int main(void) {
  // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <signal.h> to SIGPIPE
  (void)signal(SIGPIPE, SIG_IGN);
  mpmc_shm_config cfg = mpmc_test_config(
      (mpmc_test_geometry){GEOMETRY_SLOTS, GEOMETRY_SLOT_BYTES});
  int iterations = stress_iterations();
  int before = count_open_fds();
  CHECK(before >= 0);

  struct iteration_paths paths;
  for (int i = 0; i < iterations; ++i) {
    run_iteration(i, &cfg, &paths);
  }

  int after = count_open_fds();
  CHECK(after == before);
  if (after != before) {
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): writes one fixed-format diagnostic to a stdio stream, not a caller buffer; Annex-K fprintf_s is unavailable on Linux and macOS
    (void)fprintf(stderr, "fd count changed: %d -> %d\n", before, after);
  }

  if (failures != 0) {
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): writes one fixed-format diagnostic to a stdio stream, not a caller buffer; Annex-K fprintf_s is unavailable on Linux and macOS
    (void)fprintf(stderr, "%d shm lifecycle stress failure(s)\n", failures);
    return 1;
  }
  printf("shm_lifecycle_stress: ok (%d iterations x %d attachers)\n",
         iterations, STRESS_CHILDREN);
  return 0;
}
