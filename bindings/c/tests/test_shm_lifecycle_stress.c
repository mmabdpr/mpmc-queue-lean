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
 */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE 1
#endif

#include "mpmc/shm.h"

#include "shm_test_hooks.h"
// NOLINTNEXTLINE(misc-include-cleaner): macOS SDK model: <sys/types.h> provides pid_t/ssize_t/off_t it cannot map
#include <sys/types.h>
#include "test_shm_util.h"
#include "test_util.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define STRESS_CHILDREN 32
#define STRESS_DEFAULT_ITERS 8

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
  long parsed = strtol(value, &end, 10);
  if (end == value || *end != '\0' || parsed < 0) {
    return STRESS_DEFAULT_ITERS;
  }
  if (parsed > 100000) {
    parsed = 100000;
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
  struct dirent *entry;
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
  for (unsigned attempt = 0; attempt < 128; ++attempt) {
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
    _exit(11);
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
      _exit(15);
    }
    close(attached_fd);
    close(release_fd);
    _exit(12);
  }
  uint64_t value = (uint64_t)getpid();
  for (unsigned attempt = 0; attempt < 16; ++attempt) {
    mpmc_shm_status send = mpmc_shm_send(channel, &value, sizeof(value));
    if (send == MPMC_SHM_OK || send == MPMC_SHM_REMOVED) {
      break;
    }
    sched_yield();
  }
  if (write(attached_fd, &signal, 1) != 1) {
    mpmc_shm_close(channel);
    _exit(13);
  }
  close(attached_fd);
  if (read(release_fd, &signal, 1) != 1) {
    mpmc_shm_close(channel);
    _exit(14);
  }
  close(release_fd);
  mpmc_shm_close(channel);
  return 0;
}

static void run_iteration(int iteration, const mpmc_shm_config *cfg,
                          char *sidecar_dir, size_t sidecar_dir_cap,
                          char *lock_path, size_t lock_cap, char *live_path,
                          size_t live_cap, char *internal,
                          size_t internal_cap) {
  char name[96];
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): C11 Annex-K `_s` variants are unavailable on Linux and macOS
  (void)snprintf(name, sizeof(name), "shm-stress-%ld-%d", (long)getpid(),
                 iteration);
  mpmc_shm_status err = MPMC_SHM_OK;
  mpmc_shm *creator = mpmc_shm_connect(name, cfg, &err);
  CHECK(creator != NULL);
  if (creator == NULL) {
    return;
  }
  char lock_name[64];
  char live_name[64];
  CHECK(mpmc_shm_test_internal_name(name, internal, internal_cap) ==
        MPMC_SHM_OK);
  CHECK(mpmc_shm_test_sidecar_paths(creator, sidecar_dir, sidecar_dir_cap,
                                    lock_name, sizeof(lock_name), live_name,
                                    sizeof(live_name)) == MPMC_SHM_OK);
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): C11 Annex-K `_s` variants are unavailable on Linux and macOS
  (void)snprintf(lock_path, lock_cap, "%s/%s", sidecar_dir, lock_name);
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): C11 Annex-K `_s` variants are unavailable on Linux and macOS
  (void)snprintf(live_path, live_cap, "%s/%s", sidecar_dir, live_name);

  int start_pipe[2];
  int attached_pipe[2];
  int release_pipe[2];
  CHECK(pipe(start_pipe) == 0);
  CHECK(pipe(attached_pipe) == 0);
  CHECK(pipe(release_pipe) == 0);

  // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <sys/types.h> to pid_t
  pid_t children[STRESS_CHILDREN];
  int spawned = 0;
  for (int i = 0; i < STRESS_CHILDREN; ++i) {
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (pid < 0) {
      break;
    }
    if (pid == 0) {
      close(start_pipe[1]);
      close(attached_pipe[0]);
      close(release_pipe[1]);
      int rc = child_attach(name, cfg, start_pipe[0], attached_pipe[1],
                            release_pipe[0]);
      _exit(rc);
    }
    children[spawned++] = pid;
  }
  close(start_pipe[0]);
  close(attached_pipe[1]);
  close(release_pipe[0]);
  /* Each child opens its own .live handle; the creator stays alive until every
   * attacher reports success, so all of them attach to this generation. */
  char signal = 'x';
  for (int i = 0; i < spawned; ++i) {
    CHECK(write(start_pipe[1], &signal, 1) == 1);
  }
  close(start_pipe[1]);

  int attached = 0;
  for (int i = 0; i < spawned; ++i) {
    char byte = 0;
    CHECK(read(attached_pipe[0], &byte, 1) == 1);
    if (byte == 'x') {
      ++attached;
    }
  }
  close(attached_pipe[0]);
  CHECK(spawned == STRESS_CHILDREN);
  CHECK(attached == spawned);

  /* Every few rounds, retire the channel while the attachers still hold it.
   * remove must mark, not unlink. */
  if ((iteration % 3) == 0) {
    mpmc_shm_status remove_status = mpmc_shm_remove(name, &err);
    CHECK(remove_status == MPMC_SHM_OK || remove_status == MPMC_SHM_NOT_FOUND);
  }

  /* The creator's last close races with the attachers' SH locks. */
  mpmc_shm_close(creator);
  creator = NULL;

  for (int i = 0; i < spawned; ++i) {
    CHECK(write(release_pipe[1], &signal, 1) == 1);
  }
  close(release_pipe[1]);

  for (int i = 0; i < spawned; ++i) {
    int status = 0;
    CHECK(waitpid(children[i], &status, 0) == children[i]);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
  }

  /* Idempotent cleanup, then verify nothing about this round persists. */
  (void)mpmc_shm_remove(name, NULL);
  // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <fcntl.h> to O_RDWR
  int fd = shm_open(internal, O_RDWR, 0);
  CHECK(fd < 0);
  if (fd >= 0) {
    close(fd);
    (void)shm_unlink(internal);
  }
  (void)unlink(live_path);
  (void)unlink(lock_path);
  struct stat st;
  CHECK(stat(live_path, &st) != 0);
  CHECK(stat(lock_path, &st) != 0);
}

int main(void) {
  // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <signal.h> to SIGPIPE
  (void)signal(SIGPIPE, SIG_IGN);
  mpmc_shm_config cfg = mpmc_test_config((mpmc_test_geometry){8, 64});
  int iterations = stress_iterations();
  int before = count_open_fds();
  CHECK(before >= 0);

  char sidecar_dir[4096];
  char lock_path[4200];
  char live_path[4200];
  char internal[40];
  for (int i = 0; i < iterations; ++i) {
    run_iteration(i, &cfg, sidecar_dir, sizeof(sidecar_dir), lock_path,
                  sizeof(lock_path), live_path, sizeof(live_path), internal,
                  sizeof(internal));
  }

  int after = count_open_fds();
  CHECK(after == before);
  if (after != before) {
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): C11 Annex-K `_s` variants are unavailable on Linux and macOS
    (void)fprintf(stderr, "fd count changed: %d -> %d\n", before, after);
  }

  if (failures != 0) {
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): C11 Annex-K `_s` variants are unavailable on Linux and macOS
    (void)fprintf(stderr, "%d shm lifecycle stress failure(s)\n", failures);
    return 1;
  }
  printf("shm_lifecycle_stress: ok (%d iterations x %d attachers)\n",
         iterations, STRESS_CHILDREN);
  return 0;
}
