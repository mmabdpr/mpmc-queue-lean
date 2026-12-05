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
 * Public C shared-memory API tests: validation, single-process FIFO,
 * zero-length/full/empty/wraparound, config mismatch, two live handles,
 * remove drain, and basic anchor/lifecycle behavior.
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
#include <stdint.h>

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

enum {
  NAME_BYTES = 64,
  INVALID_PEERS = 99,
  SENTINEL = 99,
  SLOTS_SMALL = 4,
  SLOTS_LARGE = 8,
  SLOT_BYTES_MIN = 16,
  SLOT_BYTES_32 = 32,
  SLOT_BYTES_64 = 64,
  SLOT_BYTES_MAX = 128,
  WRAP_VALUES = 8,
  WRAP_ROUNDS = 500,
  UNKNOWN_STATUS_BYTE = 0xFF,
};

static void cleanup_name(const char *name) {
  (void)mpmc_shm_remove(name, NULL);
}

static mpmc_shm *connect_checked(const char *name, const mpmc_shm_config *cfg,
                                 mpmc_shm_status *err) {
  mpmc_shm *channel = mpmc_shm_connect(name, cfg, err);
  CHECK(channel != NULL);
  CHECK(*err == MPMC_SHM_OK);
  return channel;
}

static void check_invalid_connect_names(const mpmc_shm_config *cfg,
                                        mpmc_shm_status *err) {
  static const char *const names[] = {NULL, "", ".", "..", "a/b"};
  for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); ++i) {
    CHECK(mpmc_shm_connect(names[i], cfg, err) == NULL);
    CHECK(*err == MPMC_SHM_INVALID_NAME);
  }
  {
    char long_name[MPMC_SHM_NAME_MAX + 2];
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
    memset(long_name, 'a', sizeof(long_name));
    long_name[sizeof(long_name) - 1] = '\0';
    CHECK(mpmc_shm_connect(long_name, cfg, err) == NULL);
    CHECK(*err == MPMC_SHM_INVALID_NAME);
  }
}

static void check_max_name_accepted(const mpmc_shm_config *cfg,
                                    mpmc_shm_status *err) {
  char max_name[MPMC_SHM_NAME_MAX + 1];
  int prefix =
      snprintf(max_name, sizeof(max_name), "shm-max-%ld-", (long)getpid());
  CHECK(prefix > 0 && (size_t)prefix < sizeof(max_name));
  if (prefix <= 0 || (size_t)prefix >= sizeof(max_name)) {
    return;
  }
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
  memset(max_name + prefix, 'x', sizeof(max_name) - 1 - (size_t)prefix);
  max_name[MPMC_SHM_NAME_MAX] = '\0';
  mpmc_shm *max_ch = mpmc_shm_connect(max_name, cfg, err);
  CHECK(max_ch != NULL);
  if (max_ch == NULL) {
    return;
  }
  CHECK(*err == MPMC_SHM_OK);
  mpmc_shm_close(max_ch);
  (void)mpmc_shm_remove(max_name, NULL);
}

static void check_invalid_config_sizes(const mpmc_shm_config *base,
                                       const char *name, mpmc_shm_status *err) {
  {
    mpmc_shm_config bad = *base;
    bad.size = 0;
    CHECK(mpmc_shm_connect(name, &bad, err) == NULL);
    CHECK(*err == MPMC_SHM_INVALID_CONFIG);
  }
  {
    mpmc_shm_config bad = *base;
    bad.size = (uint32_t)sizeof(bad) - 1U;
    CHECK(mpmc_shm_connect(name, &bad, err) == NULL);
    CHECK(*err == MPMC_SHM_INVALID_CONFIG);
  }
  {
    mpmc_shm_config bad = *base;
    bad.slot_size = 0;
    CHECK(mpmc_shm_connect(name, &bad, err) == NULL);
    CHECK(*err == MPMC_SHM_INVALID_CONFIG);
  }
  {
    mpmc_shm_config bad = *base;
    bad.slot_size = MPMC_SHM_MAX_SLOT_SIZE + 1;
    CHECK(mpmc_shm_connect(name, &bad, err) == NULL);
    CHECK(*err == MPMC_SHM_INVALID_CONFIG);
  }
}

static void check_invalid_peers(const mpmc_shm_config *base, const char *name,
                                mpmc_shm_status *err) {
  {
    mpmc_shm_config bad = *base;
    bad.peers = MPMC_SHM_PEERS_NONE;
    CHECK(mpmc_shm_connect(name, &bad, err) == NULL);
    CHECK(*err == MPMC_SHM_TRUST_NOT_DECLARED);
  }
  {
    mpmc_shm_config bad = *base;
    bad.peers = INVALID_PEERS;
    CHECK(mpmc_shm_connect(name, &bad, err) == NULL);
    CHECK(*err == MPMC_SHM_INVALID_CONFIG);
  }
}

static void check_invalid_slot_counts(const mpmc_shm_config *base,
                                      const char *name, mpmc_shm_status *err) {
  {
    static const uint64_t bad_slots[] = {0, 1, 3, 6, (UINT64_C(1) << 25U)};
    for (size_t i = 0; i < sizeof(bad_slots) / sizeof(bad_slots[0]); ++i) {
      mpmc_shm_config bad = *base;
      bad.slots = bad_slots[i];
      CHECK(mpmc_shm_connect(name, &bad, err) == NULL);
      CHECK(*err == MPMC_SHM_INVALID_CONFIG);
    }
  }
  {
    mpmc_shm_config bad = *base;
    bad.slots = MPMC_SHM_MAX_SLOTS;
    bad.slot_size = MPMC_SHM_MAX_SLOT_SIZE;
    CHECK(mpmc_shm_connect(name, &bad, err) == NULL);
    CHECK(*err == MPMC_SHM_INVALID_CONFIG);
  }
}

static void check_remove_errors(mpmc_shm_status *err) {
  CHECK(mpmc_shm_remove("bad/name", err) == MPMC_SHM_INVALID_NAME);
  CHECK(*err == MPMC_SHM_INVALID_NAME);
  char missing[NAME_BYTES];
  mpmc_test_name(missing, sizeof(missing), "shm-api", "missing");
  CHECK(mpmc_shm_remove(missing, err) == MPMC_SHM_NOT_FOUND);
  CHECK(*err == MPMC_SHM_NOT_FOUND);
}

static void check_accessors(void) {
  CHECK(mpmc_shm_strerror(MPMC_SHM_OK) != NULL);
  CHECK(strcmp(mpmc_shm_strerror(MPMC_SHM_OK), "ok") == 0);
  mpmc_shm_status unknown_status = MPMC_SHM_OK;
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
  memset(&unknown_status, UNKNOWN_STATUS_BYTE, sizeof(unknown_status));
  CHECK(mpmc_shm_strerror(unknown_status) != NULL);
  CHECK(mpmc_shm_capacity(NULL) == 0);
  CHECK(mpmc_shm_slot_size(NULL) == 0);
  CHECK(mpmc_shm_generation(NULL).lo == 0);
  CHECK(mpmc_shm_generation(NULL).hi == 0);
}

static void test_validation(void) {
  mpmc_shm_status err = MPMC_SHM_OK;
  const volatile uint64_t *epoch = mpmc_shm_fork_epoch();
  CHECK(epoch != NULL);
  CHECK(epoch == NULL || *epoch != 0);
  mpmc_shm_config cfg =
      mpmc_test_config((mpmc_test_geometry){SLOTS_SMALL, SLOT_BYTES_64});
  char name[NAME_BYTES];
  mpmc_test_name(name, sizeof(name), "shm-api", "validation");

  check_invalid_connect_names(&cfg, &err);
  check_max_name_accepted(&cfg, &err);

  CHECK(mpmc_shm_connect(name, NULL, &err) == NULL);
  CHECK(err == MPMC_SHM_INVALID_CONFIG);

  check_invalid_config_sizes(&cfg, name, &err);
  check_invalid_peers(&cfg, name, &err);
  check_invalid_slot_counts(&cfg, name, &err);
  check_remove_errors(&err);
  check_accessors();
}

static void check_hello_send_recv(mpmc_shm *channel, mpmc_shm_message *msg) {
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
  memset(msg, 0, sizeof(*msg));
  CHECK_STATUS(mpmc_shm_send(channel, "hello", 5), MPMC_SHM_OK);
  CHECK_STATUS(mpmc_shm_try_recv(channel, msg), MPMC_SHM_OK);
  CHECK(msg->owner == channel);
  CHECK(msg->len == 5);
  CHECK(msg->data != NULL);
  if (msg->data != NULL) {
    CHECK(memcmp(msg->data, "hello", 5) == 0);
  }
}

static void check_release_clears(mpmc_shm *channel, mpmc_shm_message *msg) {
  CHECK_STATUS(mpmc_shm_release(channel, msg), MPMC_SHM_OK);
  CHECK(msg->owner == NULL);
  CHECK(msg->data == NULL);
}

static void check_empty_recv(mpmc_shm *channel) {
  mpmc_shm_message msg;
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
  memset(&msg, 0, sizeof(msg));
  CHECK_STATUS(mpmc_shm_try_recv(channel, &msg), MPMC_SHM_EMPTY);
  CHECK(msg.owner == NULL);
}

static void check_ephemeral_restart(const char *name,
                                    const mpmc_shm_config *cfg,
                                    mpmc_shm_nonce gen1, mpmc_shm_status *err) {
  mpmc_shm *channel = connect_checked(name, cfg, err);
  if (channel == NULL) {
    return;
  }
  mpmc_shm_nonce gen2 = mpmc_shm_generation(channel);
  CHECK(gen2.lo != gen1.lo || gen2.hi != gen1.hi);
  CHECK_STATUS(mpmc_shm_send(channel, "x", 1), MPMC_SHM_OK);
  {
    mpmc_shm_message msg;
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
    memset(&msg, 0, sizeof(msg));
    CHECK_STATUS(mpmc_shm_try_recv(channel, &msg), MPMC_SHM_OK);
    CHECK(msg.len == 1 && msg.data[0] == 'x');
    CHECK_STATUS(mpmc_shm_release(channel, &msg), MPMC_SHM_OK);
  }
  mpmc_shm_close(channel);
  CHECK_STATUS(mpmc_shm_remove(name, err), MPMC_SHM_NOT_FOUND);
}

static void test_basic_and_lifecycle(void) {
  char name[NAME_BYTES];
  mpmc_test_name(name, sizeof(name), "shm-api", "basic");
  mpmc_shm_config cfg =
      mpmc_test_config((mpmc_test_geometry){SLOTS_LARGE, SLOT_BYTES_64});
  mpmc_shm_status err = MPMC_SHM_OK;

  mpmc_shm *channel = connect_checked(name, &cfg, &err);
  if (channel == NULL) {
    return;
  }
  CHECK(mpmc_shm_capacity(channel) == 8);
  CHECK(mpmc_shm_slot_size(channel) == 64);
  mpmc_shm_nonce gen1 = mpmc_shm_generation(channel);
  CHECK((gen1.lo | gen1.hi) != 0);

  {
    mpmc_shm_message msg;
    check_hello_send_recv(channel, &msg);
    check_release_clears(channel, &msg);
  }
  check_empty_recv(channel);

  mpmc_shm_close(channel);
  CHECK_STATUS(mpmc_shm_remove(name, &err), MPMC_SHM_NOT_FOUND);
  CHECK(err == MPMC_SHM_NOT_FOUND);

  /* Ephemeral across the no-participant gap: a fresh generation. */
  check_ephemeral_restart(name, &cfg, gen1, &err);
}

static void fill_slots(mpmc_shm *channel, uint64_t count) {
  for (uint64_t i = 0; i < count; ++i) {
    char payload[SLOT_BYTES_32];
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
    memset(payload, (int)('a' + i), sizeof(payload));
    CHECK_STATUS(mpmc_shm_send(channel, payload, sizeof(payload)), MPMC_SHM_OK);
  }
}

static void check_full_rejection(mpmc_shm *channel) {
  CHECK_STATUS(mpmc_shm_send(channel, "x", 1), MPMC_SHM_NO_BUFFER);
  void *buffer = NULL;
  uint64_t capacity = 0;
  mpmc_shm_ticket ticket;
  CHECK_STATUS(mpmc_shm_try_reserve(channel, &buffer, &capacity, &ticket),
               MPMC_SHM_NO_BUFFER);
}

static void check_payload_message(const mpmc_shm_message *msg, uint64_t index) {
  CHECK(msg->len == 32);
  CHECK(msg->data[0] == (uint8_t)('a' + index));
  CHECK(msg->data[31] == (uint8_t)('a' + index));
}

static void drain_payload_slots(mpmc_shm *channel, uint64_t count) {
  for (uint64_t i = 0; i < count; ++i) {
    mpmc_shm_message msg;
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
    memset(&msg, 0, sizeof(msg));
    CHECK_STATUS(mpmc_shm_try_recv(channel, &msg), MPMC_SHM_OK);
    check_payload_message(&msg, i);
    CHECK_STATUS(mpmc_shm_release(channel, &msg), MPMC_SHM_OK);
  }
}

static void check_zero_length(mpmc_shm *channel) {
  CHECK_STATUS(mpmc_shm_send(channel, NULL, 0), MPMC_SHM_OK);
  mpmc_shm_message msg;
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
  memset(&msg, 0, sizeof(msg));
  CHECK_STATUS(mpmc_shm_try_recv(channel, &msg), MPMC_SHM_OK);
  CHECK(msg.len == 0);
  CHECK(msg.data != NULL);
  CHECK_STATUS(mpmc_shm_release(channel, &msg), MPMC_SHM_OK);
}

static void send_values(mpmc_shm *channel, uint64_t count) {
  for (uint64_t i = 0; i < count; ++i) {
    CHECK_STATUS(mpmc_shm_send(channel, &i, sizeof(i)), MPMC_SHM_OK);
  }
}

static void drain_values(mpmc_shm *channel, uint64_t count) {
  for (uint64_t i = 0; i < count; ++i) {
    mpmc_shm_message msg;
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
    memset(&msg, 0, sizeof(msg));
    CHECK_STATUS(mpmc_shm_try_recv(channel, &msg), MPMC_SHM_OK);
    uint64_t value = 0;
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
    memcpy(&value, msg.data, sizeof(value));
    CHECK(value == i);
    CHECK_STATUS(mpmc_shm_release(channel, &msg), MPMC_SHM_OK);
  }
}

static void check_too_large_then_refill(mpmc_shm *channel) {
  CHECK_STATUS(mpmc_shm_send(channel, "123456789012345678901234567890123", 33),
               MPMC_SHM_TOO_LARGE);
  send_values(channel, 4);
  CHECK_STATUS(mpmc_shm_send(channel, &(uint64_t){0}, sizeof(uint64_t)),
               MPMC_SHM_NO_BUFFER);
  drain_values(channel, 4);
}

static void check_publish_too_large(mpmc_shm *channel) {
  void *buffer = NULL;
  uint64_t capacity = 0;
  mpmc_shm_ticket ticket;
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
  memset(&ticket, 0, sizeof(ticket));
  CHECK_STATUS(mpmc_shm_try_reserve(channel, &buffer, &capacity, &ticket),
               MPMC_SHM_OK);
  CHECK(buffer != NULL);
  CHECK(capacity == 32);
  CHECK_STATUS(mpmc_shm_publish(channel, &ticket, 33), MPMC_SHM_TOO_LARGE);
  CHECK(ticket.owner == NULL);
}

static void check_reserve_cancel(mpmc_shm *channel) {
  void *buffer = NULL;
  uint64_t capacity = 0;
  mpmc_shm_ticket ticket;
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
  memset(&ticket, 0, sizeof(ticket));
  CHECK_STATUS(mpmc_shm_try_reserve(channel, &buffer, &capacity, &ticket),
               MPMC_SHM_OK);
  CHECK_STATUS(mpmc_shm_cancel(channel, &ticket), MPMC_SHM_OK);
  CHECK(ticket.owner == NULL);
}

static void test_full_empty_zero_and_tokens(void) {
  char name[NAME_BYTES];
  mpmc_test_name(name, sizeof(name), "shm-api", "full");
  mpmc_shm_config cfg =
      mpmc_test_config((mpmc_test_geometry){SLOTS_SMALL, SLOT_BYTES_32});
  mpmc_shm_status err = MPMC_SHM_OK;
  mpmc_shm *channel = connect_checked(name, &cfg, &err);
  if (channel == NULL) {
    return;
  }

  fill_slots(channel, 4);
  check_full_rejection(channel);
  drain_payload_slots(channel, 4);
  check_empty_recv(channel);

  /* Zero-length messages are valid and expose a non-NULL data pointer. */
  check_zero_length(channel);

  /* Too large is rejected before consuming capacity. */
  check_too_large_then_refill(channel);

  /* publish TOO_LARGE consumes and recycles the reservation. */
  check_publish_too_large(channel);
  send_values(channel, 4);
  drain_values(channel, 4);

  /* reserve/cancel restores the slot. */
  check_reserve_cancel(channel);
  send_values(channel, 4);
  drain_values(channel, 4);

  mpmc_shm_close(channel);
  cleanup_name(name);
}

struct shm_pair {
  mpmc_shm *first;
  mpmc_shm *second;
};

static struct shm_pair connect_pair(const char *name,
                                    const mpmc_shm_config *cfg,
                                    mpmc_shm_status *err) {
  struct shm_pair pair;
  pair.first = mpmc_shm_connect(name, cfg, err);
  pair.second = mpmc_shm_connect(name, cfg, err);
  CHECK(pair.first != NULL);
  CHECK(pair.second != NULL);
  return pair;
}

static void close_pair(struct shm_pair pair) {
  if (pair.second != NULL) {
    mpmc_shm_close(pair.second);
  }
  if (pair.first != NULL) {
    mpmc_shm_close(pair.first);
  }
}

static void check_invalid_publish(struct shm_pair pair) {
  void *buffer = NULL;
  uint64_t capacity = 0;
  mpmc_shm_ticket ticket;
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
  memset(&ticket, 0, sizeof(ticket));
  CHECK_STATUS(mpmc_shm_try_reserve(pair.first, &buffer, &capacity, &ticket),
               MPMC_SHM_OK);
  mpmc_shm_ticket original = ticket;
  CHECK_STATUS(mpmc_shm_publish(pair.second, &ticket, 0), MPMC_SHM_INVALID);
  CHECK(ticket.owner == original.owner && ticket.slot == original.slot);
  ticket.slot = 4; /* out of range for four slots */
  CHECK_STATUS(mpmc_shm_publish(pair.first, &ticket, 0), MPMC_SHM_INVALID);
  CHECK(ticket.owner == pair.first);
  CHECK(ticket.slot == 4);
  ticket = original;
  CHECK_STATUS(mpmc_shm_publish(pair.first, &ticket, 0), MPMC_SHM_OK);
}

static void check_invalid_release(struct shm_pair pair) {
  mpmc_shm_message msg;
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
  memset(&msg, 0, sizeof(msg));
  CHECK_STATUS(mpmc_shm_try_recv(pair.second, &msg), MPMC_SHM_OK);
  mpmc_shm_message original = msg;
  CHECK_STATUS(mpmc_shm_release(pair.first, &msg), MPMC_SHM_INVALID);
  CHECK(msg.owner == original.owner);
  CHECK_STATUS(mpmc_shm_release(pair.second, &msg), MPMC_SHM_OK);
  CHECK(msg.owner == NULL);
  CHECK(msg.data == NULL);
}

static void check_null_calls(struct shm_pair pair) {
  CHECK_STATUS(mpmc_shm_send(NULL, "x", 1), MPMC_SHM_INVALID);
  CHECK_STATUS(mpmc_shm_try_reserve(NULL, NULL, NULL, NULL), MPMC_SHM_INVALID);
  CHECK_STATUS(mpmc_shm_publish(NULL, NULL, 0), MPMC_SHM_INVALID);
  CHECK_STATUS(mpmc_shm_cancel(NULL, NULL), MPMC_SHM_INVALID);
  CHECK_STATUS(mpmc_shm_try_recv(NULL, NULL), MPMC_SHM_INVALID);
  CHECK_STATUS(mpmc_shm_release(NULL, NULL), MPMC_SHM_INVALID);
  CHECK_STATUS(mpmc_shm_send(pair.first, NULL, 1), MPMC_SHM_INVALID);
}

static void test_invalid_tokens(void) {
  char name[NAME_BYTES];
  mpmc_test_name(name, sizeof(name), "shm-api", "tokens");
  mpmc_shm_config cfg =
      mpmc_test_config((mpmc_test_geometry){SLOTS_SMALL, SLOT_BYTES_MIN});
  mpmc_shm_status err = MPMC_SHM_OK;
  struct shm_pair pair = connect_pair(name, &cfg, &err);
  if (pair.first == NULL || pair.second == NULL) {
    close_pair(pair);
    return;
  }

  check_invalid_publish(pair);
  check_invalid_release(pair);
  check_null_calls(pair);

  close_pair(pair);
  cleanup_name(name);
}

static void send_wrap_round(mpmc_shm *channel, uint64_t round) {
  for (uint64_t i = 0; i < WRAP_VALUES; ++i) {
    uint64_t value = round * WRAP_VALUES + i;
    CHECK_STATUS(mpmc_shm_send(channel, &value, sizeof(value)), MPMC_SHM_OK);
  }
}

static void drain_wrap_round(mpmc_shm *channel, uint64_t round) {
  for (uint64_t i = 0; i < WRAP_VALUES; ++i) {
    mpmc_shm_message msg;
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
    memset(&msg, 0, sizeof(msg));
    CHECK_STATUS(mpmc_shm_try_recv(channel, &msg), MPMC_SHM_OK);
    uint64_t value = 0;
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
    memcpy(&value, msg.data, sizeof(value));
    CHECK(value == round * WRAP_VALUES + i);
    CHECK_STATUS(mpmc_shm_release(channel, &msg), MPMC_SHM_OK);
  }
}

static void run_wrap_round(mpmc_shm *channel, uint64_t round) {
  send_wrap_round(channel, round);
  CHECK_STATUS(mpmc_shm_send(channel, &(uint64_t){0}, sizeof(uint64_t)),
               MPMC_SHM_NO_BUFFER);
  drain_wrap_round(channel, round);
  CHECK_STATUS(mpmc_shm_try_recv(channel, NULL), MPMC_SHM_INVALID);
}

static void test_wraparound(void) {
  char name[NAME_BYTES];
  mpmc_test_name(name, sizeof(name), "shm-api", "wrap");
  mpmc_shm_config cfg =
      mpmc_test_config((mpmc_test_geometry){SLOTS_LARGE, SLOT_BYTES_MIN});
  mpmc_shm_status err = MPMC_SHM_OK;
  mpmc_shm *channel = connect_checked(name, &cfg, &err);
  if (channel == NULL) {
    return;
  }
  for (uint64_t round = 0; round < WRAP_ROUNDS; ++round) {
    run_wrap_round(channel, round);
  }
  mpmc_shm_close(channel);
  cleanup_name(name);
}

static void check_config_rejections(const char *name,
                                    const mpmc_shm_config *cfg8,
                                    const mpmc_shm_config *cfg128,
                                    mpmc_shm_status *err) {
  CHECK(mpmc_shm_connect(name, cfg8, err) == NULL);
  CHECK(*err == MPMC_SHM_MISMATCH);
  CHECK(mpmc_shm_connect(name, cfg128, err) == NULL);
  CHECK(*err == MPMC_SHM_MISMATCH);
}

static void check_second_handle(const char *name, const mpmc_shm_config *cfg4,
                                mpmc_shm *first, mpmc_shm_status *err) {
  mpmc_shm *second = mpmc_shm_connect(name, cfg4, err);
  CHECK(second != NULL);
  if (second == NULL) {
    return;
  }
  CHECK(mpmc_shm_capacity(second) == 4);
  CHECK(mpmc_shm_slot_size(second) == 64);
  CHECK_STATUS(mpmc_shm_send(first, "ok", 2), MPMC_SHM_OK);
  {
    mpmc_shm_message msg;
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
    memset(&msg, 0, sizeof(msg));
    CHECK_STATUS(mpmc_shm_try_recv(second, &msg), MPMC_SHM_OK);
    CHECK(msg.len == 2 && memcmp(msg.data, "ok", 2) == 0);
    CHECK_STATUS(mpmc_shm_release(second, &msg), MPMC_SHM_OK);
  }
  mpmc_shm_close(second);
}

static void check_fresh_after_removal(const char *name,
                                      const mpmc_shm_config *cfg,
                                      mpmc_shm_status *err) {
  mpmc_shm *channel = mpmc_shm_connect(name, cfg, err);
  CHECK(channel != NULL);
  if (channel == NULL) {
    return;
  }
  CHECK(mpmc_shm_capacity(channel) == 8);
  mpmc_shm_close(channel);
}

static void test_config_mismatch(void) {
  char name[NAME_BYTES];
  mpmc_test_name(name, sizeof(name), "shm-api", "mismatch");
  mpmc_shm_status err = MPMC_SHM_OK;
  mpmc_shm_config cfg4 =
      mpmc_test_config((mpmc_test_geometry){SLOTS_SMALL, SLOT_BYTES_64});
  mpmc_shm_config cfg8 =
      mpmc_test_config((mpmc_test_geometry){SLOTS_LARGE, SLOT_BYTES_64});
  mpmc_shm_config cfg128 =
      mpmc_test_config((mpmc_test_geometry){SLOTS_SMALL, SLOT_BYTES_MAX});
  mpmc_shm *ch1 = connect_checked(name, &cfg4, &err);
  if (ch1 == NULL) {
    return;
  }
  check_config_rejections(name, &cfg8, &cfg128, &err);
  check_second_handle(name, &cfg4, ch1, &err);
  mpmc_shm_close(ch1);
  CHECK_STATUS(mpmc_shm_remove(name, &err), MPMC_SHM_NOT_FOUND);

  /* With no live holders, a different config creates a fresh channel. */
  check_fresh_after_removal(name, &cfg8, &err);
  cleanup_name(name);
}

struct late_reservation {
  void *buffer;
  uint64_t capacity;
  mpmc_shm_ticket ticket;
};

static void send_three(mpmc_shm *channel) {
  for (uint64_t i = 0; i < 3; ++i) {
    CHECK_STATUS(mpmc_shm_send(channel, &i, sizeof(i)), MPMC_SHM_OK);
  }
}

static struct late_reservation reserve_late(mpmc_shm *channel) {
  struct late_reservation late;
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
  memset(&late, 0, sizeof(late));
  CHECK_STATUS(
      mpmc_shm_try_reserve(channel, &late.buffer, &late.capacity, &late.ticket),
      MPMC_SHM_OK);
  CHECK(late.buffer != NULL && late.capacity == 64);
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
  memcpy(late.buffer, "late", 4);
  return late;
}

static void check_removal_blocks(mpmc_shm *channel, const char *name,
                                 mpmc_shm_status *err) {
  CHECK_STATUS(mpmc_shm_remove(name, err), MPMC_SHM_OK);
  CHECK(*err == MPMC_SHM_OK);
  CHECK_STATUS(mpmc_shm_send(channel, &(uint64_t){9}, sizeof(uint64_t)),
               MPMC_SHM_REMOVED);
  void *buffer = NULL;
  uint64_t capacity = 0;
  mpmc_shm_ticket ticket;
  CHECK_STATUS(mpmc_shm_try_reserve(channel, &buffer, &capacity, &ticket),
               MPMC_SHM_REMOVED);
}

static void drain_three(mpmc_shm *channel) {
  for (uint64_t i = 0; i < 3; ++i) {
    mpmc_shm_message msg;
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
    memset(&msg, 0, sizeof(msg));
    CHECK_STATUS(mpmc_shm_try_recv(channel, &msg), MPMC_SHM_OK);
    uint64_t value = SENTINEL;
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
    memcpy(&value, msg.data, sizeof(value));
    CHECK(value == i);
    CHECK_STATUS(mpmc_shm_release(channel, &msg), MPMC_SHM_OK);
  }
}

static void check_removed_empty(mpmc_shm *channel) {
  mpmc_shm_message msg;
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
  memset(&msg, 0, sizeof(msg));
  /* Empty plus retirement is a nonterminal observation: a reservation
   * admitted before removal may still publish. */
  CHECK_STATUS(mpmc_shm_try_recv(channel, &msg), MPMC_SHM_REMOVED);
}

static void check_late_message(mpmc_shm *channel) {
  mpmc_shm_message msg;
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
  memset(&msg, 0, sizeof(msg));
  CHECK_STATUS(mpmc_shm_try_recv(channel, &msg), MPMC_SHM_OK);
  CHECK(msg.len == 4 && memcmp(msg.data, "late", 4) == 0);
  CHECK_STATUS(mpmc_shm_release(channel, &msg), MPMC_SHM_OK);
}

static void check_removed_twice(mpmc_shm *channel) {
  mpmc_shm_message msg;
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
  memset(&msg, 0, sizeof(msg));
  CHECK_STATUS(mpmc_shm_try_recv(channel, &msg), MPMC_SHM_REMOVED);
  CHECK_STATUS(mpmc_shm_try_recv(channel, &msg), MPMC_SHM_REMOVED);
}

static void test_two_handles_and_remove_drain(void) {
  char name[NAME_BYTES];
  mpmc_test_name(name, sizeof(name), "shm-api", "drain");
  mpmc_shm_config cfg =
      mpmc_test_config((mpmc_test_geometry){SLOTS_LARGE, SLOT_BYTES_64});
  mpmc_shm_status err = MPMC_SHM_OK;
  struct shm_pair pair = connect_pair(name, &cfg, &err);
  if (pair.first == NULL || pair.second == NULL) {
    close_pair(pair);
    return;
  }

  send_three(pair.first);
  struct late_reservation late = reserve_late(pair.first);
  check_removal_blocks(pair.first, name, &err);
  drain_three(pair.second);
  check_removed_empty(pair.second);
  CHECK_STATUS(mpmc_shm_publish(pair.first, &late.ticket, 4), MPMC_SHM_OK);
  check_late_message(pair.second);
  check_removed_twice(pair.second);

  close_pair(pair);
  CHECK_STATUS(mpmc_shm_remove(name, &err), MPMC_SHM_NOT_FOUND);
}

static void check_min_sends(mpmc_shm *channel) {
  CHECK(mpmc_shm_capacity(channel) == 2);
  CHECK(mpmc_shm_slot_size(channel) == 1);
  CHECK_STATUS(mpmc_shm_send(channel, "a", 1), MPMC_SHM_OK);
  CHECK_STATUS(mpmc_shm_send(channel, NULL, 0), MPMC_SHM_OK);
  CHECK_STATUS(mpmc_shm_send(channel, "b", 1), MPMC_SHM_NO_BUFFER);
}

static void drain_min_messages(mpmc_shm *channel) {
  mpmc_shm_message msg;
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
  memset(&msg, 0, sizeof(msg));
  CHECK_STATUS(mpmc_shm_try_recv(channel, &msg), MPMC_SHM_OK);
  CHECK(msg.len == 1 && msg.data[0] == 'a');
  CHECK_STATUS(mpmc_shm_release(channel, &msg), MPMC_SHM_OK);
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
  memset(&msg, 0, sizeof(msg));
  CHECK_STATUS(mpmc_shm_try_recv(channel, &msg), MPMC_SHM_OK);
  CHECK(msg.len == 0 && msg.data != NULL);
  CHECK_STATUS(mpmc_shm_release(channel, &msg), MPMC_SHM_OK);
}

static void test_min_geometry(void) {
  char name[NAME_BYTES];
  mpmc_test_name(name, sizeof(name), "shm-api", "min");
  mpmc_shm_config cfg = mpmc_test_config((mpmc_test_geometry){2, 1});
  mpmc_shm_status err = MPMC_SHM_OK;
  mpmc_shm *channel = connect_checked(name, &cfg, &err);
  if (channel == NULL) {
    return;
  }
  check_min_sends(channel);
  drain_min_messages(channel);
  CHECK_STATUS(mpmc_shm_send(channel, "c", 2), MPMC_SHM_TOO_LARGE);
  mpmc_shm_close(channel);
  cleanup_name(name);
}

int main(void) {
  test_validation();
  test_basic_and_lifecycle();
  test_min_geometry();
  test_full_empty_zero_and_tokens();
  test_invalid_tokens();
  test_wraparound();
  test_config_mismatch();
  test_two_handles_and_remove_drain();
  if (failures != 0) {
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): writes one fixed-format diagnostic to a stdio stream, not a caller buffer; Annex-K fprintf_s is unavailable on Linux and macOS
    (void)fprintf(stderr, "%d shm API failure(s)\n", failures);
    return 1;
  }
  puts("shm_api: ok");
  return 0;
}
