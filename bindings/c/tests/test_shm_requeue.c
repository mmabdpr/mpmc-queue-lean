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

#include "test_shm_util.h"
#include "test_util.h"

#include <stdio.h>
#include <string.h>
// NOLINTNEXTLINE(misc-include-cleaner): macOS SDK model: <sys/types.h> provides pid_t/ssize_t/off_t it cannot map
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

enum {
  NAME_BYTES = 64,
  SLOTS = 4,
  SLOT_BYTES = 64,
  TICKET_COUNT = 8,
  CHILD_CONNECT_FAILED = 90,
  CHILD_RECV_FAILED = 91,
  CHILD_CRASH_POINT = 92,
};

static void cleanup_name(const char *name) {
  (void)mpmc_shm_remove(name, NULL);
}

static void send_text(mpmc_shm *channel, const char *text) {
  CHECK_STATUS(mpmc_shm_send(channel, text, strlen(text)), MPMC_SHM_OK);
}

static void receive_text(mpmc_shm *channel, const char *expected) {
  mpmc_shm_message message;
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
  memset(&message, 0, sizeof(message));
  const mpmc_shm_status received = mpmc_shm_try_recv(channel, &message);
  const int length_ok = message.len == strlen(expected);
  const int payload_ok =
      message.len == 0 || memcmp(message.data, expected, message.len) == 0;
  const mpmc_shm_status released = mpmc_shm_release(channel, &message);
  CHECK_STATUS(received, MPMC_SHM_OK);
  CHECK(length_ok);
  CHECK(payload_ok);
  CHECK_STATUS(released, MPMC_SHM_OK);
}

static void requeue_alpha(mpmc_shm *channel, uint64_t *original_slot,
                          const uint8_t **original) {
  send_text(channel, "alpha");
  send_text(channel, "beta");

  mpmc_shm_message alpha;
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
  memset(&alpha, 0, sizeof(alpha));
  const mpmc_shm_status received = mpmc_shm_try_recv(channel, &alpha);
  const int length_ok = alpha.len == 5;
  *original_slot = alpha.slot;
  *original = alpha.data;
  const int payload_ok = memcmp(alpha.data, "alpha", 5) == 0;
  const mpmc_shm_status requeued = mpmc_shm_requeue(channel, &alpha);
  const int owner_cleared = alpha.owner == NULL;
  const int data_cleared = alpha.data == NULL;
  CHECK_STATUS(received, MPMC_SHM_OK);
  CHECK(length_ok);
  CHECK(payload_ok);
  CHECK_STATUS(requeued, MPMC_SHM_OK);
  CHECK(owner_cleared);
  CHECK(data_cleared);
}

static void check_beta_first(mpmc_shm *channel) {
  mpmc_shm_message beta;
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
  memset(&beta, 0, sizeof(beta));
  const mpmc_shm_status received = mpmc_shm_try_recv(channel, &beta);
  const int length_ok = beta.len == 4;
  const int payload_ok = memcmp(beta.data, "beta", 4) == 0;
  const mpmc_shm_status released = mpmc_shm_release(channel, &beta);
  CHECK_STATUS(received, MPMC_SHM_OK);
  CHECK(length_ok);
  CHECK(payload_ok);
  CHECK_STATUS(released, MPMC_SHM_OK);
}

static void check_alpha_after_requeue(mpmc_shm *channel, uint64_t original_slot,
                                      const uint8_t *original) {
  mpmc_shm_message again;
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
  memset(&again, 0, sizeof(again));
  const mpmc_shm_status received = mpmc_shm_try_recv(channel, &again);
  const int length_ok = again.len == 5;
  const int slot_ok = again.slot == original_slot;
  const int data_ok = again.data == original;
  const int payload_ok = memcmp(again.data, "alpha", 5) == 0;
  const mpmc_shm_status released = mpmc_shm_release(channel, &again);
  CHECK_STATUS(received, MPMC_SHM_OK);
  CHECK(length_ok);
  CHECK(slot_ok);
  CHECK(data_ok);
  CHECK(payload_ok);
  CHECK_STATUS(released, MPMC_SHM_OK);
}

static void check_empty_requeue(mpmc_shm *channel) {
  mpmc_shm_message empty;
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
  memset(&empty, 0, sizeof(empty));
  send_text(channel, "");
  const mpmc_shm_status received = mpmc_shm_try_recv(channel, &empty);
  const int received_length_ok = empty.len == 0;
  const mpmc_shm_status requeued = mpmc_shm_requeue(channel, &empty);
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
  memset(&empty, 0, sizeof(empty));
  const mpmc_shm_status received_again = mpmc_shm_try_recv(channel, &empty);
  const int requeued_length_ok = empty.len == 0;
  const mpmc_shm_status released = mpmc_shm_release(channel, &empty);
  CHECK_STATUS(received, MPMC_SHM_OK);
  CHECK(received_length_ok);
  CHECK_STATUS(requeued, MPMC_SHM_OK);
  CHECK_STATUS(received_again, MPMC_SHM_OK);
  CHECK(requeued_length_ok);
  CHECK_STATUS(released, MPMC_SHM_OK);
}

static void test_requeue_order_and_payload(void) {
  char name[NAME_BYTES];
  mpmc_test_name(name, sizeof(name), "shm-requeue", "order");
  mpmc_shm_config cfg =
      mpmc_test_config((mpmc_test_geometry){SLOTS, SLOT_BYTES});
  mpmc_shm_status err = MPMC_SHM_OK;
  mpmc_shm *channel = mpmc_shm_connect(name, &cfg, &err);
  CHECK(channel != NULL);
  if (channel == NULL) {
    return;
  }
  CHECK(err == MPMC_SHM_OK);

  uint64_t original_slot = 0;
  const uint8_t *original = NULL;
  requeue_alpha(channel, &original_slot, &original);
  /* Requeue is a new publication event: beta is now first, alpha is last,
   * and the payload bytes were not copied or rewritten. */
  check_beta_first(channel);
  check_alpha_after_requeue(channel, original_slot, original);
  check_empty_requeue(channel);

  mpmc_shm_close(channel);
  cleanup_name(name);
}

static void check_wrong_owner_rejected(mpmc_shm *channel, mpmc_shm *other) {
  send_text(channel, "owned");
  mpmc_shm_message message;
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
  memset(&message, 0, sizeof(message));
  const mpmc_shm_status received = mpmc_shm_try_recv(channel, &message);
  const mpmc_shm_status rejected = mpmc_shm_requeue(other, &message);
  /* A rejected disposition leaves the legitimate token intact. */
  const int owner_ok = message.owner == channel;
  const int length_ok = message.len == 5;
  const int payload_ok = memcmp(message.data, "owned", 5) == 0;
  const mpmc_shm_status requeued = mpmc_shm_requeue(channel, &message);
  CHECK_STATUS(received, MPMC_SHM_OK);
  CHECK_STATUS(rejected, MPMC_SHM_INVALID);
  CHECK(owner_ok);
  CHECK(length_ok);
  CHECK(payload_ok);
  CHECK_STATUS(requeued, MPMC_SHM_OK);
}

static void check_retired_requeue(mpmc_shm *channel, const char *name) {
  /* Requeue is a disposition, not a new send: retirement does not revoke an
   * already-issued read token. */
  const mpmc_shm_status removed = mpmc_shm_remove(name, NULL);
  mpmc_shm_message message;
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
  memset(&message, 0, sizeof(message));
  const mpmc_shm_status received = mpmc_shm_try_recv(channel, &message);
  const int first_payload_ok = memcmp(message.data, "owned", 5) == 0;
  const mpmc_shm_status requeued = mpmc_shm_requeue(channel, &message);
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
  memset(&message, 0, sizeof(message));
  const mpmc_shm_status received_again = mpmc_shm_try_recv(channel, &message);
  const int second_payload_ok = memcmp(message.data, "owned", 5) == 0;
  const mpmc_shm_status released = mpmc_shm_release(channel, &message);
  const mpmc_shm_status received_removed = mpmc_shm_try_recv(channel, &message);
  CHECK_STATUS(removed, MPMC_SHM_OK);
  CHECK_STATUS(received, MPMC_SHM_OK);
  CHECK(first_payload_ok);
  CHECK_STATUS(requeued, MPMC_SHM_OK);
  CHECK_STATUS(received_again, MPMC_SHM_OK);
  CHECK(second_payload_ok);
  CHECK_STATUS(released, MPMC_SHM_OK);
  CHECK_STATUS(received_removed, MPMC_SHM_REMOVED);
}

static void test_requeue_wrong_owner_and_retired(void) {
  char name[NAME_BYTES];
  char other_name[NAME_BYTES];
  mpmc_test_name(name, sizeof(name), "shm-requeue", "owner");
  mpmc_test_name(other_name, sizeof(other_name), "shm-requeue", "other");
  mpmc_shm_config cfg =
      mpmc_test_config((mpmc_test_geometry){SLOTS, SLOT_BYTES});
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

  check_wrong_owner_rejected(channel, other);
  check_retired_requeue(channel, name);

  mpmc_shm_close(channel);
  mpmc_shm_close(other);
  cleanup_name(name);
  cleanup_name(other_name);
}

static void check_stale_generation_remove(const char *name,
                                          mpmc_shm_nonce old_generation,
                                          mpmc_shm *replacement,
                                          mpmc_shm_status *err) {
  /* A stale supervisor must not retire the replacement. */
  const mpmc_shm_status stale =
      mpmc_shm_remove_if_generation(name, old_generation, err);
  send_text(replacement, "alive");
  receive_text(replacement, "alive");
  CHECK_STATUS(stale, MPMC_SHM_MISMATCH);
}

static void check_abi_mismatch_remove(const char *name,
                                      mpmc_shm_nonce generation,
                                      mpmc_shm *channel, mpmc_shm_status *err) {
  /* A matching but ABI-incompatible object fails closed and remains named. */
  const uint32_t saved_abi = mpmc_shm_kernel_abi();
  mpmc_shm_test_set_kernel_abi(channel, saved_abi ^ UINT32_C(1));
  const mpmc_shm_status mismatch =
      mpmc_shm_remove_if_generation(name, generation, err);
  mpmc_shm_test_set_kernel_abi(channel, saved_abi);
  send_text(channel, "still-alive");
  receive_text(channel, "still-alive");
  CHECK_STATUS(mismatch, MPMC_SHM_VERSION_MISMATCH);
}

static void test_generation_fenced_remove(void) {
  char name[NAME_BYTES];
  mpmc_test_name(name, sizeof(name), "shm-generation", "remove");
  mpmc_shm_config cfg =
      mpmc_test_config((mpmc_test_geometry){SLOTS, SLOT_BYTES});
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

  check_stale_generation_remove(name, old_generation, replacement, &err);
  check_abi_mismatch_remove(name, new_generation, replacement, &err);

  CHECK_STATUS(mpmc_shm_remove_if_generation(name, new_generation, &err),
               MPMC_SHM_OK);
  mpmc_shm_close(replacement);
  cleanup_name(name);
}

static void run_requeue_crash_child(const char *name,
                                    const mpmc_shm_config *cfg) {
  mpmc_shm_status err = MPMC_SHM_OK;
  mpmc_shm *inherited = mpmc_shm_connect(name, cfg, &err);
  if (inherited == NULL) {
    _exit(CHILD_CONNECT_FAILED);
  }
  mpmc_shm_message message;
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
  memset(&message, 0, sizeof(message));
  if (mpmc_shm_try_recv(inherited, &message) != MPMC_SHM_OK) {
    _exit(CHILD_RECV_FAILED);
  }
  mpmc_shm_test_set_crash_point(MPMC_SHM_TEST_CRASH_AFTER_REQUEUE);
  (void)mpmc_shm_requeue(inherited, &message);
  _exit(CHILD_CRASH_POINT);
}

// NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <sys/types.h> to pid_t
static void check_requeue_crash_status(pid_t child) {
  int status = 0;
  CHECK(waitpid(child, &status, 0) == child);
  // NOLINTNEXTLINE(misc-include-cleaner): Linux 18.1.8 glibc header model does not map <sys/wait.h> to WIFEXITED
  CHECK(WIFEXITED(status));
  // NOLINTNEXTLINE(misc-include-cleaner): Linux 18.1.8 glibc header model does not map <sys/wait.h> to WEXITSTATUS
  CHECK(WEXITSTATUS(status) ==
        MPMC_SHM_TEST_CRASH_EXIT_BASE + MPMC_SHM_TEST_CRASH_AFTER_REQUEUE);
}

static void test_crash_after_requeue(void) {
  char name[NAME_BYTES];
  mpmc_test_name(name, sizeof(name), "shm-requeue", "crash");
  mpmc_shm_config cfg =
      mpmc_test_config((mpmc_test_geometry){SLOTS, SLOT_BYTES});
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
    run_requeue_crash_child(name, &cfg);
  }
  if (child > 0) {
    check_requeue_crash_status(child);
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
  mpmc_shm_ticket tickets[TICKET_COUNT];
  mpmc_shm_status cancelled[TICKET_COUNT];
  uint64_t count = 0;
  if (limit > sizeof(tickets) / sizeof(tickets[0])) {
    return 0;
  }
  while (count < limit) {
    void *buffer = NULL;
    uint64_t capacity = 0;
    mpmc_shm_ticket ticket;
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
    memset(&ticket, 0, sizeof(ticket));
    if (mpmc_shm_try_reserve(channel, &buffer, &capacity, &ticket) !=
        MPMC_SHM_OK) {
      break;
    }
    tickets[count++] = ticket;
  }
  for (uint64_t i = 0; i < count; ++i) {
    cancelled[i] = mpmc_shm_cancel(channel, &tickets[i]);
  }
  for (uint64_t i = 0; i < count; ++i) {
    CHECK_STATUS(cancelled[i], MPMC_SHM_OK);
  }
  return count;
}

static void check_exhausted_requeue(const char *name,
                                    const mpmc_shm_config *cfg) {
  mpmc_shm_status err = MPMC_SHM_OK;
  mpmc_shm *channel = mpmc_shm_connect(name, cfg, &err);
  CHECK(channel != NULL);
  if (channel == NULL) {
    return;
  }
  send_text(channel, "exhaust");
  mpmc_shm_message message;
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
  memset(&message, 0, sizeof(message));
  const mpmc_shm_status received = mpmc_shm_try_recv(channel, &message);
  mpmc_shm_test_exhaust_data_queue(channel);
  const mpmc_shm_status exhausted = mpmc_shm_requeue(channel, &message);
  const int owner_cleared = message.owner == NULL;
  const mpmc_shm_status repeated = mpmc_shm_requeue(channel, &message);
  /* The accepted EXHAUSTED path abandons the slot; it must not be recycled
   * or released a second time.  Restore the production horizons before
   * counting free slots. */
  mpmc_shm_test_restore_limits(channel);
  const uint64_t free_slots = count_free_slots(channel, 4);
  mpmc_shm_close(channel);
  cleanup_name(name);
  CHECK_STATUS(received, MPMC_SHM_OK);
  CHECK_STATUS(exhausted, MPMC_SHM_EXHAUSTED);
  CHECK(owner_cleared);
  CHECK_STATUS(repeated, MPMC_SHM_INVALID);
  CHECK(free_slots == 3);
}

static void check_corrupt_requeue(const char *name,
                                  const mpmc_shm_config *cfg) {
  mpmc_shm_status err = MPMC_SHM_OK;
  mpmc_shm *channel = mpmc_shm_connect(name, cfg, &err);
  CHECK(channel != NULL);
  if (channel == NULL) {
    return;
  }
  send_text(channel, "corrupt");
  mpmc_shm_message message;
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
  memset(&message, 0, sizeof(message));
  const mpmc_shm_status received = mpmc_shm_try_recv(channel, &message);
  message.len = SLOT_BYTES + 1U; /* defensive corruption after a real receive */
  const mpmc_shm_status corrupted = mpmc_shm_requeue(channel, &message);
  const int owner_cleared = message.owner == NULL;
  const mpmc_shm_status repeated = mpmc_shm_requeue(channel, &message);
  const uint64_t free_slots = count_free_slots(channel, 4);
  mpmc_shm_close(channel);
  cleanup_name(name);
  CHECK_STATUS(received, MPMC_SHM_OK);
  CHECK_STATUS(corrupted, MPMC_SHM_CORRUPT);
  CHECK(owner_cleared);
  CHECK_STATUS(repeated, MPMC_SHM_INVALID);
  CHECK(free_slots == 3);
}

static void publish_after_retired_probe(mpmc_shm *channel) {
  /* Publish one descriptor between the two empty probes, as a racing
   * producer would just before retirement. */
  CHECK(mpmc_shm_test_inject_descriptor(channel, 0) == 0);
}

static void test_retired_reprobe_sees_published_descriptor(void) {
  char name[NAME_BYTES];
  mpmc_test_name(name, sizeof(name), "shm-requeue", "reprobe");
  mpmc_shm_config cfg =
      mpmc_test_config((mpmc_test_geometry){SLOTS, SLOT_BYTES});
  mpmc_shm_status err = MPMC_SHM_OK;
  mpmc_shm *channel = mpmc_shm_connect(name, &cfg, &err);
  CHECK(channel != NULL);
  if (channel == NULL) {
    return;
  }

  mpmc_shm_test_set_retired_reprobe_hook(publish_after_retired_probe);
  const mpmc_shm_status removed = mpmc_shm_remove(name, NULL);
  mpmc_shm_message message;
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
  memset(&message, 0, sizeof(message));
  const mpmc_shm_status received = mpmc_shm_try_recv(channel, &message);
  mpmc_shm_test_set_retired_reprobe_hook(NULL);
  const int slot_ok = message.slot == 0;
  const int length_ok = message.len == 0;
  /* The injected descriptor has no real published slot, so this test checks
   * only that the re-probe observes it; close tears the mapping down. */
  mpmc_shm_close(channel);
  cleanup_name(name);
  CHECK_STATUS(removed, MPMC_SHM_OK);
  CHECK_STATUS(received, MPMC_SHM_OK);
  CHECK(slot_ok);
  CHECK(length_ok);
}

static void test_requeue_accepted_failures(void) {
  char name[NAME_BYTES];
  mpmc_shm_config cfg =
      mpmc_test_config((mpmc_test_geometry){SLOTS, SLOT_BYTES});
  mpmc_test_name(name, sizeof(name), "shm-requeue", "exhausted");
  check_exhausted_requeue(name, &cfg);
  mpmc_test_name(name, sizeof(name), "shm-requeue", "corrupt");
  check_corrupt_requeue(name, &cfg);
}

static void test_atomic_backend_observation(void) {
  const mpmc_shm_atomic_backend backend = mpmc_shm_atomic_backend_class();
  CHECK(backend != MPMC_SHM_ATOMIC_BACKEND_UNAVAILABLE);
  CHECK(mpmc_shm_atomic_abi() != 0);
}

int main(void) {
  test_requeue_order_and_payload();
  test_requeue_wrong_owner_and_retired();
  test_retired_reprobe_sees_published_descriptor();
  test_generation_fenced_remove();
  test_crash_after_requeue();
  test_requeue_accepted_failures();
  test_atomic_backend_observation();
  return failures == 0 ? 0 : 1;
}
