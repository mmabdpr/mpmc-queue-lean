/*
 * Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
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
 */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE 1
#endif

#include "mpmc/shm.h"

#include "shm_test_hooks.h"

#include <fcntl.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static int failures = 0;

#define CHECK(cond)                                                          \
  do {                                                                       \
    if (!(cond)) {                                                           \
      fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);        \
      ++failures;                                                            \
    }                                                                        \
  } while (0)

static void make_name(char *out, size_t cap, const char *suffix) {
  (void)snprintf(out, cap, "shm-core-%ld-%s", (long)getpid(), suffix);
}

static mpmc_shm_config make_config(uint64_t slots, uint64_t slot_size) {
  mpmc_shm_config cfg;
  memset(&cfg, 0, sizeof(cfg));
  cfg.size = (uint32_t)sizeof(cfg);
  cfg.peers = MPMC_SHM_PEERS_SAME_UID;
  cfg.slots = slots;
  cfg.slot_size = slot_size;
  return cfg;
}

static void test_two_mappings(void) {
  char name[64];
  make_name(name, sizeof(name), "mappings");
  mpmc_shm_config cfg = make_config(8, 64);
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
  uint64_t base1 = mpmc_shm_test_mapping_base(ch1);
  uint64_t base2 = mpmc_shm_test_mapping_base(ch2);
  uint64_t bytes1 = mpmc_shm_test_mapping_bytes(ch1);
  uint64_t bytes2 = mpmc_shm_test_mapping_bytes(ch2);
  CHECK(base1 != 0 && base2 != 0);
  CHECK(bytes1 != 0 && bytes1 == bytes2);
  CHECK(base1 != base2);

  CHECK(mpmc_shm_send(ch1, "from-one", 8) == MPMC_SHM_OK);
  {
    mpmc_shm_message msg;
    memset(&msg, 0, sizeof(msg));
    CHECK(mpmc_shm_try_recv(ch2, &msg) == MPMC_SHM_OK);
    uintptr_t data = (uintptr_t)msg.data;
    CHECK(data >= (uintptr_t)base2 && data < (uintptr_t)(base2 + bytes2));
    CHECK(msg.len == 8 && memcmp(msg.data, "from-one", 8) == 0);
    CHECK(mpmc_shm_release(ch2, &msg) == MPMC_SHM_OK);
  }
  CHECK(mpmc_shm_send(ch2, "from-two", 8) == MPMC_SHM_OK);
  {
    mpmc_shm_message msg;
    memset(&msg, 0, sizeof(msg));
    CHECK(mpmc_shm_try_recv(ch1, &msg) == MPMC_SHM_OK);
    uintptr_t data = (uintptr_t)msg.data;
    CHECK(data >= (uintptr_t)base1 && data < (uintptr_t)(base1 + bytes1));
    CHECK(msg.len == 8 && memcmp(msg.data, "from-two", 8) == 0);
    CHECK(mpmc_shm_release(ch1, &msg) == MPMC_SHM_OK);
  }

  mpmc_shm_close(ch2);
  mpmc_shm_close(ch1);
  (void)mpmc_shm_remove(name, NULL);
}

static void test_corrupt_descriptor(void) {
  char name[64];
  make_name(name, sizeof(name), "descriptor");
  mpmc_shm_config cfg = make_config(8, 32);
  mpmc_shm_status err = MPMC_SHM_OK;
  mpmc_shm *ch = mpmc_shm_connect(name, &cfg, &err);
  CHECK(ch != NULL);
  if (ch == NULL) {
    return;
  }

  /* A valid slot id with an over-large length. */
  CHECK(mpmc_shm_test_inject_descriptor(
            ch, (UINT64_C(1000) << 24) | UINT64_C(0)) == 0);
  {
    mpmc_shm_message msg;
    memset(&msg, 0, sizeof(msg));
    CHECK(mpmc_shm_try_recv(ch, &msg) == MPMC_SHM_CORRUPT);
    CHECK(msg.owner == NULL);
    CHECK(msg.data == NULL);
  }
  /* A length that is fine but a slot id outside the 24-bit capacity. */
  CHECK(mpmc_shm_test_inject_descriptor(
            ch, (UINT64_C(0) << 24) | UINT64_C(0xFFFFFF)) == 0);
  {
    mpmc_shm_message msg;
    memset(&msg, 0, sizeof(msg));
    CHECK(mpmc_shm_try_recv(ch, &msg) == MPMC_SHM_CORRUPT);
  }
  CHECK(mpmc_shm_test_inject_descriptor(NULL, 0) == -1);

  /* The queue kernel itself is still healthy. */
  {
    char payload[32];
    memset(payload, 0x5a, sizeof(payload));
    CHECK(mpmc_shm_send(ch, payload, sizeof(payload)) == MPMC_SHM_OK);
    mpmc_shm_message msg;
    memset(&msg, 0, sizeof(msg));
    CHECK(mpmc_shm_try_recv(ch, &msg) == MPMC_SHM_OK);
    CHECK(msg.len == sizeof(payload));
    CHECK(msg.data[0] == 0x5a && msg.data[31] == 0x5a);
    CHECK(mpmc_shm_release(ch, &msg) == MPMC_SHM_OK);
  }
  mpmc_shm_close(ch);
  (void)mpmc_shm_remove(name, NULL);
}

static void test_manual_recovery_prefix(void) {
  char name[64];
  make_name(name, sizeof(name), "prefix");
  mpmc_shm_config cfg = make_config(4, 16);
  pid_t pid = fork();
  CHECK(pid >= 0);
  if (pid == 0) {
    mpmc_shm_status err = MPMC_SHM_OK;
    mpmc_shm *ch = mpmc_shm_connect(name, &cfg, &err);
    if (ch == NULL) {
      _exit(2);
    }
    mpmc_shm_test_corrupt_prefix(ch);
    /* Simulate a crash: do not close, unlink, or release anything. */
    _exit(0);
  }
  int child_status = 0;
  CHECK(waitpid(pid, &child_status, 0) == pid);
  CHECK(WIFEXITED(child_status) && WEXITSTATUS(child_status) == 0);

  mpmc_shm_status err = MPMC_SHM_OK;
  CHECK(mpmc_shm_connect(name, &cfg, &err) == NULL);
  CHECK(err == MPMC_SHM_CORRUPT);

  /* The unauthenticated object must still exist; clean it up explicitly. */
  char internal[40];
  CHECK(mpmc_shm_test_internal_name(name, internal, sizeof(internal)) ==
        MPMC_SHM_OK);
  CHECK(internal[0] == '/');
  {
    int fd = shm_open(internal, O_RDWR, 0);
    CHECK(fd >= 0);
    if (fd >= 0) {
      close(fd);
    }
  }
  CHECK(shm_unlink(internal) == 0);

  mpmc_shm *ch = mpmc_shm_connect(name, &cfg, &err);
  CHECK(ch != NULL);
  if (ch != NULL) {
    CHECK(mpmc_shm_send(ch, "recovered", 9) == MPMC_SHM_OK);
    mpmc_shm_message msg;
    memset(&msg, 0, sizeof(msg));
    CHECK(mpmc_shm_try_recv(ch, &msg) == MPMC_SHM_OK);
    CHECK(msg.len == 9 && memcmp(msg.data, "recovered", 9) == 0);
    CHECK(mpmc_shm_release(ch, &msg) == MPMC_SHM_OK);
    mpmc_shm_close(ch);
  }
  (void)mpmc_shm_remove(name, NULL);
}

static void test_excl_collision(void) {
  char name[64];
  make_name(name, sizeof(name), "collision");
  mpmc_shm_config cfg = make_config(4, 16);
  char internal[40];
  CHECK(mpmc_shm_test_internal_name(name, internal, sizeof(internal)) ==
        MPMC_SHM_OK);

  int fd = shm_open(internal, O_RDWR | O_CREAT | O_EXCL, 0600);
  CHECK(fd >= 0);
  if (fd < 0) {
    return;
  }
  CHECK(ftruncate(fd, 4096) == 0);
  close(fd);

  /* A pre-existing object without our authenticated prefix is manual
   * recovery: connect and remove must fail closed and leave it in place. */
  mpmc_shm_status err = MPMC_SHM_OK;
  CHECK(mpmc_shm_connect(name, &cfg, &err) == NULL);
  CHECK(err == MPMC_SHM_CORRUPT);
  CHECK(mpmc_shm_remove(name, &err) == MPMC_SHM_CORRUPT);
  CHECK(err == MPMC_SHM_CORRUPT);
  {
    int still_there = shm_open(internal, O_RDWR, 0);
    CHECK(still_there >= 0);
    if (still_there >= 0) {
      close(still_there);
    }
  }
  CHECK(shm_unlink(internal) == 0);

  mpmc_shm *ch = mpmc_shm_connect(name, &cfg, &err);
  CHECK(ch != NULL);
  if (ch != NULL) {
    mpmc_shm_close(ch);
  }
  (void)mpmc_shm_remove(name, NULL);
}

static void test_sidecar_lifecycle(void) {
  char name[64];
  make_name(name, sizeof(name), "sidecar");
  mpmc_shm_config cfg = make_config(4, 16);
  mpmc_shm_status err = MPMC_SHM_OK;
  mpmc_shm *ch = mpmc_shm_connect(name, &cfg, &err);
  CHECK(ch != NULL);
  if (ch == NULL) {
    return;
  }
  char dir[4096];
  char lock_name[64];
  char live_name[64];
  CHECK(mpmc_shm_test_sidecar_paths(ch, dir, sizeof(dir), lock_name,
                                    sizeof(lock_name), live_name,
                                    sizeof(live_name)) == MPMC_SHM_OK);
  char lock_path[4200];
  char live_path[4200];
  (void)snprintf(lock_path, sizeof(lock_path), "%s/%s", dir, lock_name);
  (void)snprintf(live_path, sizeof(live_path), "%s/%s", dir, live_name);

  struct stat st;
  CHECK(stat(lock_path, &st) == 0 && S_ISREG(st.st_mode));
  CHECK(stat(live_path, &st) == 0 && S_ISREG(st.st_mode));
  CHECK(st.st_size == 64);

  mpmc_shm_nonce gen1 = mpmc_shm_generation(ch);
  mpmc_shm_close(ch);
  CHECK(stat(live_path, &st) == 0 && S_ISREG(st.st_mode));
  CHECK(st.st_size == 64);
  CHECK(mpmc_shm_remove(name, &err) == MPMC_SHM_NOT_FOUND);

  ch = mpmc_shm_connect(name, &cfg, &err);
  CHECK(ch != NULL);
  if (ch != NULL) {
    mpmc_shm_nonce gen2 = mpmc_shm_generation(ch);
    CHECK(gen1.lo != gen2.lo || gen1.hi != gen2.hi);
    mpmc_shm_close(ch);
  }
  (void)mpmc_shm_remove(name, NULL);
  (void)unlink(live_path);
  (void)unlink(lock_path);
}

static void test_crash_reclaim_and_remove(void) {
  char reclaim_name[64];
  char remove_name[64];
  make_name(reclaim_name, sizeof(reclaim_name), "crash-reclaim");
  make_name(remove_name, sizeof(remove_name), "crash-remove");
  mpmc_shm_config cfg = make_config(4, 16);

  for (unsigned phase = 0; phase < 2; ++phase) {
    const char *name = phase == 0 ? reclaim_name : remove_name;
    int generation_pipe[2];
    CHECK(pipe(generation_pipe) == 0);
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (pid == 0) {
      close(generation_pipe[0]);
      mpmc_shm_status err = MPMC_SHM_OK;
      mpmc_shm *ch = mpmc_shm_connect(name, &cfg, &err);
      if (ch == NULL) {
        _exit(2);
      }
      mpmc_shm_nonce generation = mpmc_shm_generation(ch);
      if (write(generation_pipe[1], &generation, sizeof(generation)) !=
          (ssize_t)sizeof(generation)) {
        _exit(2);
      }
      /* Simulate a crash after commit: no close, no unlink. */
      _exit(0);
    }
    close(generation_pipe[1]);
    mpmc_shm_nonce child_generation;
    memset(&child_generation, 0, sizeof(child_generation));
    CHECK(read(generation_pipe[0], &child_generation,
               sizeof(child_generation)) == (ssize_t)sizeof(child_generation));
    close(generation_pipe[0]);
    int child_status = 0;
    CHECK(waitpid(pid, &child_status, 0) == pid);
    CHECK(WIFEXITED(child_status) && WEXITSTATUS(child_status) == 0);

    if (phase == 0) {
      mpmc_shm_status err = MPMC_SHM_OK;
      mpmc_shm *ch = mpmc_shm_connect(name, &cfg, &err);
      CHECK(ch != NULL);
      if (ch != NULL) {
        mpmc_shm_nonce generation = mpmc_shm_generation(ch);
        CHECK(generation.lo != child_generation.lo ||
              generation.hi != child_generation.hi);
        CHECK(mpmc_shm_send(ch, "ok", 2) == MPMC_SHM_OK);
        mpmc_shm_message msg;
        memset(&msg, 0, sizeof(msg));
        CHECK(mpmc_shm_try_recv(ch, &msg) == MPMC_SHM_OK);
        CHECK(msg.len == 2 && memcmp(msg.data, "ok", 2) == 0);
        CHECK(mpmc_shm_release(ch, &msg) == MPMC_SHM_OK);
        mpmc_shm_close(ch);
      }
      (void)mpmc_shm_remove(name, NULL);
    } else {
      /* remove of a holder-free authenticated object unlinks it directly. */
      mpmc_shm_status err = MPMC_SHM_OK;
      CHECK(mpmc_shm_remove(name, &err) == MPMC_SHM_OK);
      CHECK(err == MPMC_SHM_OK);
      CHECK(mpmc_shm_remove(name, &err) == MPMC_SHM_NOT_FOUND);
    }
  }
}

static void test_live_record_replacement(void) {
  char name[64];
  make_name(name, sizeof(name), "live-replaced");
  mpmc_shm_config cfg = make_config(4, 16);
  mpmc_shm_status err = MPMC_SHM_OK;
  mpmc_shm *ch = mpmc_shm_connect(name, &cfg, &err);
  CHECK(ch != NULL);
  if (ch == NULL) {
    return;
  }
  char dir[4096];
  char lock_name[64];
  char live_name[64];
  CHECK(mpmc_shm_test_sidecar_paths(ch, dir, sizeof(dir), lock_name,
                                    sizeof(lock_name), live_name,
                                    sizeof(live_name)) == MPMC_SHM_OK);
  char live_path[4200];
  (void)snprintf(live_path, sizeof(live_path), "%s/%s", dir, live_name);
  CHECK(truncate(live_path, 0) == 0);

  /* Last close cannot authenticate the .live record, so it must leave the
   * object for manual recovery rather than unlinking it. */
  mpmc_shm_close(ch);
  CHECK(mpmc_shm_connect(name, &cfg, &err) == NULL);
  CHECK(err == MPMC_SHM_MISMATCH);
  CHECK(mpmc_shm_remove(name, &err) == MPMC_SHM_MISMATCH);

  char internal[40];
  CHECK(mpmc_shm_test_internal_name(name, internal, sizeof(internal)) ==
        MPMC_SHM_OK);
  CHECK(shm_unlink(internal) == 0);

  ch = mpmc_shm_connect(name, &cfg, &err);
  CHECK(ch != NULL);
  if (ch != NULL) {
    mpmc_shm_close(ch);
  }
  (void)mpmc_shm_remove(name, NULL);
  (void)unlink(live_path);
  {
    char lock_path[4200];
    (void)snprintf(lock_path, sizeof(lock_path), "%s/%s", dir, lock_name);
    (void)unlink(lock_path);
  }
}

static void test_abi_gate(void) {
  char name[64];
  make_name(name, sizeof(name), "abi");
  mpmc_shm_config cfg = make_config(4, 64);
  mpmc_shm_status err = MPMC_SHM_OK;

  /* The kernel ABI is a versioned 32-bit truncation; the atomic ABI is a
   * non-zero backend bitset.  A second attach must agree on the header. */
  CHECK((mpmc_shm_kernel_abi() >> 28) == MPMC_SHM_KERNEL_ABI_SCHEME);
  CHECK(mpmc_shm_kernel_abi64() != 0);
  CHECK(mpmc_shm_atomic_abi() != 0);

  mpmc_shm *ch1 = mpmc_shm_connect(name, &cfg, &err);
  CHECK(ch1 != NULL);
  if (ch1 == NULL) {
    return;
  }
  const uint32_t expected = mpmc_shm_kernel_abi();

  mpmc_shm_test_set_kernel_abi(ch1, expected ^ UINT32_C(1));
  mpmc_shm *bad = mpmc_shm_connect(name, &cfg, &err);
  CHECK(bad == NULL);
  CHECK(err == MPMC_SHM_VERSION_MISMATCH);

  mpmc_shm_test_set_kernel_abi(ch1, expected);
  mpmc_shm *ch2 = mpmc_shm_connect(name, &cfg, &err);
  CHECK(ch2 != NULL);
  if (ch2 != NULL) {
    mpmc_shm_close(ch2);
  }
  mpmc_shm_close(ch1);
  (void)mpmc_shm_remove(name, NULL);
}

int main(void) {
  test_two_mappings();
  test_corrupt_descriptor();
  test_manual_recovery_prefix();
  test_excl_collision();
  test_crash_reclaim_and_remove();
  test_sidecar_lifecycle();
  test_live_record_replacement();
  test_abi_gate();
  if (failures != 0) {
    fprintf(stderr, "%d shm core failure(s)\n", failures);
    return 1;
  }
  puts("shm_core: ok");
  return 0;
}
