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
 * Public C shared-memory coverage for the 0.3.0 disposition additions:
 * zero-copy requeue, requeue after retirement, wrong-owner rejection,
 * generation-fenced removal, and abrupt owner death immediately after a
 * successful requeue push.
 */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE 1
#endif

#include "mpmc/shm.h"

#include "shm_test_hooks.h"
#include <stdint.h>
// NOLINTNEXTLINE(misc-include-cleaner): macOS SDK model: <sys/types.h> provides pid_t/ssize_t/off_t it cannot map
#include <sys/types.h>
#include "test_shm_util.h"
#include "test_util.h"

#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

static void cleanup_name(const char *name) {
  (void)mpmc_shm_remove(name, NULL);
}

static void send_text(mpmc_shm *channel, const char *text) {
  CHECK_STATUS(mpmc_shm_send(channel, text, strlen(text)), MPMC_SHM_OK);
}

static void receive_text(mpmc_shm *channel, const char *expected) {
  mpmc_shm_message message;
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): C11 Annex-K `_s` variants are unavailable on Linux and macOS
  memset(&message, 0, sizeof(message));
  CHECK_STATUS(mpmc_shm_try_recv(channel, &message), MPMC_SHM_OK);
  CHECK(message.len == strlen(expected));
  CHECK(message.len == 0 || memcmp(message.data, expected, message.len) == 0);
  CHECK_STATUS(mpmc_shm_release(channel, &message), MPMC_SHM_OK);
}

static void test_requeue_order_and_payload(void) {
  char name[64];
  mpmc_test_name(name, sizeof(name), "shm-requeue", "order");
  mpmc_shm_config cfg = mpmc_test_config((mpmc_test_geometry){4, 64});
  mpmc_shm_status err = MPMC_SHM_OK;
  mpmc_shm *channel = mpmc_shm_connect(name, &cfg, &err);
  CHECK(channel != NULL);
  if (channel == NULL) {
    return;
  }
  CHECK(err == MPMC_SHM_OK);

  send_text(channel, "alpha");
  send_text(channel, "beta");

  mpmc_shm_message alpha;
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): C11 Annex-K `_s` variants are unavailable on Linux and macOS
  memset(&alpha, 0, sizeof(alpha));
  CHECK_STATUS(mpmc_shm_try_recv(channel, &alpha), MPMC_SHM_OK);
  CHECK(alpha.len == 5);
  const uint64_t original_slot = alpha.slot;
  const uint8_t *const original = alpha.data;
  CHECK(memcmp(alpha.data, "alpha", 5) == 0);
  CHECK_STATUS(mpmc_shm_requeue(channel, &alpha), MPMC_SHM_OK);
  CHECK(alpha.owner == NULL);
  CHECK(alpha.data == NULL);

  /* Requeue is a new publication event: beta is now first, alpha is last,
   * and the payload bytes were not copied or rewritten. */
  mpmc_shm_message beta;
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): C11 Annex-K `_s` variants are unavailable on Linux and macOS
  memset(&beta, 0, sizeof(beta));
  CHECK_STATUS(mpmc_shm_try_recv(channel, &beta), MPMC_SHM_OK);
  CHECK(beta.len == 4);
  CHECK(memcmp(beta.data, "beta", 4) == 0);
  CHECK_STATUS(mpmc_shm_release(channel, &beta), MPMC_SHM_OK);

  mpmc_shm_message again;
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): C11 Annex-K `_s` variants are unavailable on Linux and macOS
  memset(&again, 0, sizeof(again));
  CHECK_STATUS(mpmc_shm_try_recv(channel, &again), MPMC_SHM_OK);
  CHECK(again.len == 5);
  CHECK(again.slot == original_slot);
  CHECK(again.data == original);
  CHECK(memcmp(again.data, "alpha", 5) == 0);
  CHECK_STATUS(mpmc_shm_release(channel, &again), MPMC_SHM_OK);

  mpmc_shm_message empty;
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): C11 Annex-K `_s` variants are unavailable on Linux and macOS
  memset(&empty, 0, sizeof(empty));
  send_text(channel, "");
  CHECK_STATUS(mpmc_shm_try_recv(channel, &empty), MPMC_SHM_OK);
  CHECK(empty.len == 0);
  CHECK_STATUS(mpmc_shm_requeue(channel, &empty), MPMC_SHM_OK);
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): C11 Annex-K `_s` variants are unavailable on Linux and macOS
  memset(&empty, 0, sizeof(empty));
  CHECK_STATUS(mpmc_shm_try_recv(channel, &empty), MPMC_SHM_OK);
  CHECK(empty.len == 0);
  CHECK_STATUS(mpmc_shm_release(channel, &empty), MPMC_SHM_OK);

  mpmc_shm_close(channel);
  cleanup_name(name);
}

static void test_requeue_wrong_owner_and_retired(void) {
  char name[64];
  char other_name[64];
  mpmc_test_name(name, sizeof(name), "shm-requeue", "owner");
  mpmc_test_name(other_name, sizeof(other_name), "shm-requeue", "other");
  mpmc_shm_config cfg = mpmc_test_config((mpmc_test_geometry){4, 64});
  mpmc_shm_status err = MPMC_SHM_OK;
  mpmc_shm *channel = mpmc_shm_connect(name, &cfg, &err);
  mpmc_shm *other = mpmc_shm_connect(other_name, &cfg, &err);
  CHECK(channel != NULL);
  CHECK(other != NULL);
  if (channel == NULL || other == NULL) {
    if (channel != NULL) {
      mpmc_shm_close(channel);
    }
    if (other != NULL) {
      mpmc_shm_close(other);
    }
    return;
  }

  send_text(channel, "owned");
  mpmc_shm_message message;
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): C11 Annex-K `_s` variants are unavailable on Linux and macOS
  memset(&message, 0, sizeof(message));
  CHECK_STATUS(mpmc_shm_try_recv(channel, &message), MPMC_SHM_OK);
  CHECK_STATUS(mpmc_shm_requeue(other, &message), MPMC_SHM_INVALID);
  /* A rejected disposition leaves the legitimate token intact. */
  CHECK(message.owner == channel);
  CHECK(message.len == 5);
  CHECK(memcmp(message.data, "owned", 5) == 0);
  CHECK_STATUS(mpmc_shm_requeue(channel, &message), MPMC_SHM_OK);

  /* Requeue is a disposition, not a new send: retirement does not revoke an
   * already-issued read token. */
  CHECK_STATUS(mpmc_shm_remove(name, NULL), MPMC_SHM_OK);
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): C11 Annex-K `_s` variants are unavailable on Linux and macOS
  memset(&message, 0, sizeof(message));
  CHECK_STATUS(mpmc_shm_try_recv(channel, &message), MPMC_SHM_OK);
  CHECK(memcmp(message.data, "owned", 5) == 0);
  CHECK_STATUS(mpmc_shm_requeue(channel, &message), MPMC_SHM_OK);
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): C11 Annex-K `_s` variants are unavailable on Linux and macOS
  memset(&message, 0, sizeof(message));
  CHECK_STATUS(mpmc_shm_try_recv(channel, &message), MPMC_SHM_OK);
  CHECK(memcmp(message.data, "owned", 5) == 0);
  CHECK_STATUS(mpmc_shm_release(channel, &message), MPMC_SHM_OK);
  CHECK_STATUS(mpmc_shm_try_recv(channel, &message), MPMC_SHM_REMOVED);

  mpmc_shm_close(channel);
  mpmc_shm_close(other);
  cleanup_name(name);
  cleanup_name(other_name);
}

static void test_generation_fenced_remove(void) {
  char name[64];
  mpmc_test_name(name, sizeof(name), "shm-generation", "remove");
  mpmc_shm_config cfg = mpmc_test_config((mpmc_test_geometry){4, 64});
  mpmc_shm_status err = MPMC_SHM_OK;
  mpmc_shm *first = mpmc_shm_connect(name, &cfg, &err);
  mpmc_shm *peer = mpmc_shm_connect(name, &cfg, &err);
  CHECK(first != NULL);
  CHECK(peer != NULL);
  if (first == NULL || peer == NULL) {
    if (first != NULL) {
      mpmc_shm_close(first);
    }
    if (peer != NULL) {
      mpmc_shm_close(peer);
    }
    return;
  }

  const mpmc_shm_nonce old_generation = mpmc_shm_generation(first);
  CHECK_STATUS(mpmc_shm_remove_if_generation(name, old_generation, &err),
               MPMC_SHM_OK);
  mpmc_shm_close(first);
  mpmc_shm_close(peer);

  mpmc_shm *replacement = mpmc_shm_connect(name, &cfg, &err);
  CHECK(replacement != NULL);
  if (replacement == NULL) {
    cleanup_name(name);
    return;
  }
  const mpmc_shm_nonce new_generation = mpmc_shm_generation(replacement);
  CHECK(memcmp(&old_generation, &new_generation, sizeof(old_generation)) != 0);

  /* A stale supervisor must not retire the replacement. */
  CHECK_STATUS(mpmc_shm_remove_if_generation(name, old_generation, &err),
               MPMC_SHM_MISMATCH);
  send_text(replacement, "alive");
  receive_text(replacement, "alive");

  /* A matching but ABI-incompatible object fails closed and remains named. */
  const uint32_t saved_abi = mpmc_shm_kernel_abi();
  mpmc_shm_test_set_kernel_abi(replacement, saved_abi ^ UINT32_C(1));
  CHECK_STATUS(mpmc_shm_remove_if_generation(name, new_generation, &err),
               MPMC_SHM_VERSION_MISMATCH);
  mpmc_shm_test_set_kernel_abi(replacement, saved_abi);
  send_text(replacement, "still-alive");
  receive_text(replacement, "still-alive");

  CHECK_STATUS(mpmc_shm_remove_if_generation(name, new_generation, &err),
               MPMC_SHM_OK);
  mpmc_shm_close(replacement);
  cleanup_name(name);
}

static void test_crash_after_requeue(void) {
  char name[64];
  mpmc_test_name(name, sizeof(name), "shm-requeue", "crash");
  mpmc_shm_config cfg = mpmc_test_config((mpmc_test_geometry){4, 64});
  mpmc_shm_status err = MPMC_SHM_OK;
  mpmc_shm *parent = mpmc_shm_connect(name, &cfg, &err);
  CHECK(parent != NULL);
  if (parent == NULL) {
    return;
  }
  send_text(parent, "first");
  send_text(parent, "second");

  // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <sys/types.h> to pid_t
  pid_t child = fork();
  CHECK(child >= 0);
  if (child == 0) {
    mpmc_shm *inherited = mpmc_shm_connect(name, &cfg, &err);
    if (inherited == NULL) {
      _exit(90);
    }
    mpmc_shm_message message;
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): C11 Annex-K `_s` variants are unavailable on Linux and macOS
    memset(&message, 0, sizeof(message));
    if (mpmc_shm_try_recv(inherited, &message) != MPMC_SHM_OK) {
      _exit(91);
    }
    mpmc_shm_test_set_crash_point(MPMC_SHM_TEST_CRASH_AFTER_REQUEUE);
    (void)mpmc_shm_requeue(inherited, &message);
    _exit(92);
  }
  if (child > 0) {
    int status = 0;
    CHECK(waitpid(child, &status, 0) == child);
    CHECK(WIFEXITED(status));
    CHECK(WEXITSTATUS(status) ==
          MPMC_SHM_TEST_CRASH_EXIT_BASE + MPMC_SHM_TEST_CRASH_AFTER_REQUEUE);
  }

  /* The second message was already queued; first must survive the owner's
   * death because the requeue push completed before the process exited. */
  receive_text(parent, "second");
  send_text(parent, "third");
  receive_text(parent, "first");
  receive_text(parent, "third");

  mpmc_shm_close(parent);
  cleanup_name(name);
}

static uint64_t count_free_slots(mpmc_shm *channel, uint64_t limit) {
  mpmc_shm_ticket tickets[8];
  uint64_t count = 0;
  if (limit > sizeof(tickets) / sizeof(tickets[0])) {
    return 0;
  }
  while (count < limit) {
    void *buffer = NULL;
    uint64_t capacity = 0;
    mpmc_shm_ticket ticket;
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): C11 Annex-K `_s` variants are unavailable on Linux and macOS
    memset(&ticket, 0, sizeof(ticket));
    if (mpmc_shm_try_reserve(channel, &buffer, &capacity, &ticket) !=
        MPMC_SHM_OK) {
      break;
    }
    tickets[count++] = ticket;
  }
  for (uint64_t i = 0; i < count; ++i) {
    CHECK_STATUS(mpmc_shm_cancel(channel, &tickets[i]), MPMC_SHM_OK);
  }
  return count;
}

static void test_requeue_accepted_failures(void) {
  char name[64];
  mpmc_test_name(name, sizeof(name), "shm-requeue", "exhausted");
  mpmc_shm_config cfg = mpmc_test_config((mpmc_test_geometry){4, 64});
  mpmc_shm_status err = MPMC_SHM_OK;
  mpmc_shm *channel = mpmc_shm_connect(name, &cfg, &err);
  CHECK(channel != NULL);
  if (channel == NULL) {
    return;
  }
  send_text(channel, "exhaust");
  mpmc_shm_message message;
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): C11 Annex-K `_s` variants are unavailable on Linux and macOS
  memset(&message, 0, sizeof(message));
  CHECK_STATUS(mpmc_shm_try_recv(channel, &message), MPMC_SHM_OK);
  mpmc_shm_test_exhaust_data_queue(channel);
  CHECK_STATUS(mpmc_shm_requeue(channel, &message), MPMC_SHM_EXHAUSTED);
  CHECK(message.owner == NULL);
  CHECK_STATUS(mpmc_shm_requeue(channel, &message), MPMC_SHM_INVALID);
  /* The accepted EXHAUSTED path abandons the slot; it must not be recycled
   * or released a second time.  Restore the production horizons before
   * counting free slots. */
  mpmc_shm_test_restore_limits(channel);
  CHECK(count_free_slots(channel, 4) == 3);
  mpmc_shm_close(channel);
  cleanup_name(name);

  mpmc_test_name(name, sizeof(name), "shm-requeue", "corrupt");
  channel = mpmc_shm_connect(name, &cfg, &err);
  CHECK(channel != NULL);
  if (channel == NULL) {
    return;
  }
  send_text(channel, "corrupt");
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): C11 Annex-K `_s` variants are unavailable on Linux and macOS
  memset(&message, 0, sizeof(message));
  CHECK_STATUS(mpmc_shm_try_recv(channel, &message), MPMC_SHM_OK);
  message.len = 65; /* defensive corruption after a real receive */
  CHECK_STATUS(mpmc_shm_requeue(channel, &message), MPMC_SHM_CORRUPT);
  CHECK(message.owner == NULL);
  CHECK_STATUS(mpmc_shm_requeue(channel, &message), MPMC_SHM_INVALID);
  CHECK(count_free_slots(channel, 4) == 3);
  mpmc_shm_close(channel);
  cleanup_name(name);
}

static void test_atomic_backend_observation(void) {
  const mpmc_shm_atomic_backend backend = mpmc_shm_atomic_backend_class();
  CHECK(backend != MPMC_SHM_ATOMIC_BACKEND_UNAVAILABLE);
  CHECK(mpmc_shm_atomic_abi() != 0);
}

int main(void) {
  test_requeue_order_and_payload();
  test_requeue_wrong_owner_and_retired();
  test_generation_fenced_remove();
  test_crash_after_requeue();
  test_requeue_accepted_failures();
  test_atomic_backend_observation();
  return failures == 0 ? 0 : 1;
}
