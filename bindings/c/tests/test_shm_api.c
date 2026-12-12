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
 *
 * AAA exception: the wraparound test repeats the fill/overflow/drain scenario
 * for WRAP_ROUNDS rounds. Each round records its outcome in a result struct
 * and test_wraparound checks the accumulated result once the loop is done, so
 * the exercised operation is never interleaved with assertions.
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
  const mpmc_shm_status status = *err;
  CHECK(channel != NULL);
  CHECK(status == MPMC_SHM_OK);
  return channel;
}

static void check_invalid_connect_names(const mpmc_shm_config *cfg,
                                        mpmc_shm_status *err) {
  static const char *const names[] = {NULL, "", ".", "..", "a/b"};
  enum { INVALID_NAMES = sizeof(names) / sizeof(names[0]) };
  mpmc_shm *handles[INVALID_NAMES];
  mpmc_shm_status statuses[INVALID_NAMES];
  for (size_t i = 0; i < INVALID_NAMES; ++i) {
    handles[i] = mpmc_shm_connect(names[i], cfg, err);
    statuses[i] = *err;
  }
  char long_name[MPMC_SHM_NAME_MAX + 2];
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
  memset(long_name, 'a', sizeof(long_name));
  long_name[sizeof(long_name) - 1] = '\0';
  mpmc_shm *long_handle = mpmc_shm_connect(long_name, cfg, err);
  const mpmc_shm_status long_status = *err;
  for (size_t i = 0; i < INVALID_NAMES; ++i) {
    CHECK(handles[i] == NULL);
    CHECK(statuses[i] == MPMC_SHM_INVALID_NAME);
  }
  CHECK(long_handle == NULL);
  CHECK(long_status == MPMC_SHM_INVALID_NAME);
}

static void check_max_name_accepted(const mpmc_shm_config *cfg,
                                    mpmc_shm_status *err) {
  char max_name[MPMC_SHM_NAME_MAX + 1];
  const int prefix =
      snprintf(max_name, sizeof(max_name), "shm-max-%ld-", (long)getpid());
  const int prefix_ok = prefix > 0 && (size_t)prefix < sizeof(max_name);
  mpmc_shm *max_ch = NULL;
  mpmc_shm_status connect_status = MPMC_SHM_INVALID_CONFIG;
  if (prefix_ok) {
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
    memset(max_name + prefix, 'x', sizeof(max_name) - 1 - (size_t)prefix);
    max_name[MPMC_SHM_NAME_MAX] = '\0';
    max_ch = mpmc_shm_connect(max_name, cfg, err);
    connect_status = *err;
  }
  CHECK(prefix_ok);
  CHECK(max_ch != NULL);
  if (max_ch != NULL) {
    CHECK(connect_status == MPMC_SHM_OK);
    mpmc_shm_close(max_ch);
    (void)mpmc_shm_remove(max_name, NULL);
  }
}

static void check_invalid_config_sizes(const mpmc_shm_config *base,
                                       const char *name, mpmc_shm_status *err) {
  mpmc_shm_config zero_size = *base;
  zero_size.size = 0;
  const mpmc_shm *zero_size_channel = mpmc_shm_connect(name, &zero_size, err);
  const mpmc_shm_status zero_size_status = *err;
  mpmc_shm_config short_size = *base;
  short_size.size = (uint32_t)sizeof(short_size) - 1U;
  const mpmc_shm *short_size_channel = mpmc_shm_connect(name, &short_size, err);
  const mpmc_shm_status short_size_status = *err;
  mpmc_shm_config zero_slot = *base;
  zero_slot.slot_size = 0;
  const mpmc_shm *zero_slot_channel = mpmc_shm_connect(name, &zero_slot, err);
  const mpmc_shm_status zero_slot_status = *err;
  mpmc_shm_config large_slot = *base;
  large_slot.slot_size = MPMC_SHM_MAX_SLOT_SIZE + 1;
  const mpmc_shm *large_slot_channel = mpmc_shm_connect(name, &large_slot, err);
  const mpmc_shm_status large_slot_status = *err;
  CHECK(zero_size_channel == NULL);
  CHECK(zero_size_status == MPMC_SHM_INVALID_CONFIG);
  CHECK(short_size_channel == NULL);
  CHECK(short_size_status == MPMC_SHM_INVALID_CONFIG);
  CHECK(zero_slot_channel == NULL);
  CHECK(zero_slot_status == MPMC_SHM_INVALID_CONFIG);
  CHECK(large_slot_channel == NULL);
  CHECK(large_slot_status == MPMC_SHM_INVALID_CONFIG);
}

static void check_invalid_peers(const mpmc_shm_config *base, const char *name,
                                mpmc_shm_status *err) {
  mpmc_shm_config no_peers = *base;
  no_peers.peers = MPMC_SHM_PEERS_NONE;
  const mpmc_shm *no_peers_channel = mpmc_shm_connect(name, &no_peers, err);
  const mpmc_shm_status no_peers_status = *err;
  mpmc_shm_config invalid_peers = *base;
  invalid_peers.peers = INVALID_PEERS;
  const mpmc_shm *invalid_peers_channel =
      mpmc_shm_connect(name, &invalid_peers, err);
  const mpmc_shm_status invalid_peers_status = *err;
  CHECK(no_peers_channel == NULL);
  CHECK(no_peers_status == MPMC_SHM_TRUST_NOT_DECLARED);
  CHECK(invalid_peers_channel == NULL);
  CHECK(invalid_peers_status == MPMC_SHM_INVALID_CONFIG);
}

static void check_invalid_slot_counts(const mpmc_shm_config *base,
                                      const char *name, mpmc_shm_status *err) {
  static const uint64_t bad_slots[] = {0, 1, 3, 6, (UINT64_C(1) << 25U)};
  enum { BAD_SLOT_COUNT = sizeof(bad_slots) / sizeof(bad_slots[0]) };
  const mpmc_shm *channels[BAD_SLOT_COUNT];
  mpmc_shm_status statuses[BAD_SLOT_COUNT];
  for (size_t i = 0; i < BAD_SLOT_COUNT; ++i) {
    mpmc_shm_config bad = *base;
    bad.slots = bad_slots[i];
    channels[i] = mpmc_shm_connect(name, &bad, err);
    statuses[i] = *err;
  }
  mpmc_shm_config too_big = *base;
  too_big.slots = MPMC_SHM_MAX_SLOTS;
  too_big.slot_size = MPMC_SHM_MAX_SLOT_SIZE;
  const mpmc_shm *too_big_channel = mpmc_shm_connect(name, &too_big, err);
  const mpmc_shm_status too_big_status = *err;
  for (size_t i = 0; i < BAD_SLOT_COUNT; ++i) {
    CHECK(channels[i] == NULL);
    CHECK(statuses[i] == MPMC_SHM_INVALID_CONFIG);
  }
  CHECK(too_big_channel == NULL);
  CHECK(too_big_status == MPMC_SHM_INVALID_CONFIG);
}

static void check_remove_errors(mpmc_shm_status *err) {
  char missing[NAME_BYTES];
  mpmc_test_name(missing, sizeof(missing), "shm-api", "missing");
  const mpmc_shm_status bad_name = mpmc_shm_remove("bad/name", err);
  const mpmc_shm_status bad_name_status = *err;
  const mpmc_shm_status absent = mpmc_shm_remove(missing, err);
  const mpmc_shm_status absent_status = *err;
  CHECK(bad_name == MPMC_SHM_INVALID_NAME);
  CHECK(bad_name_status == MPMC_SHM_INVALID_NAME);
  CHECK(absent == MPMC_SHM_NOT_FOUND);
  CHECK(absent_status == MPMC_SHM_NOT_FOUND);
}

static void check_accessors(void) {
  const char *ok_text = mpmc_shm_strerror(MPMC_SHM_OK);
  const char *ok_text_again = mpmc_shm_strerror(MPMC_SHM_OK);
  mpmc_shm_status unknown_status = MPMC_SHM_OK;
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
  memset(&unknown_status, UNKNOWN_STATUS_BYTE, sizeof(unknown_status));
  const char *unknown_text = mpmc_shm_strerror(unknown_status);
  const uint64_t null_capacity = mpmc_shm_capacity(NULL);
  const uint64_t null_slot_size = mpmc_shm_slot_size(NULL);
  const mpmc_shm_nonce null_generation = mpmc_shm_generation(NULL);
  CHECK(ok_text != NULL);
  CHECK(strcmp(ok_text_again, "ok") == 0);
  CHECK(unknown_text != NULL);
  CHECK(null_capacity == 0);
  CHECK(null_slot_size == 0);
  CHECK(null_generation.lo == 0);
  CHECK(null_generation.hi == 0);
}

static void test_validation(void) {
  mpmc_shm_status err = MPMC_SHM_OK;
  const volatile uint64_t *epoch = mpmc_shm_fork_epoch();
  mpmc_shm_config cfg =
      mpmc_test_config((mpmc_test_geometry){SLOTS_SMALL, SLOT_BYTES_64});
  char name[NAME_BYTES];
  mpmc_test_name(name, sizeof(name), "shm-api", "validation");

  const mpmc_shm *null_config = mpmc_shm_connect(name, NULL, &err);
  const mpmc_shm_status null_config_status = err;
  check_invalid_connect_names(&cfg, &err);
  check_max_name_accepted(&cfg, &err);
  check_invalid_config_sizes(&cfg, name, &err);
  check_invalid_peers(&cfg, name, &err);
  check_invalid_slot_counts(&cfg, name, &err);
  check_remove_errors(&err);
  check_accessors();

  CHECK(epoch != NULL);
  CHECK(epoch == NULL || *epoch != 0);
  CHECK(null_config == NULL);
  CHECK(null_config_status == MPMC_SHM_INVALID_CONFIG);
}

static void check_hello_send_recv(mpmc_shm *channel, mpmc_shm_message *msg) {
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
  memset(msg, 0, sizeof(*msg));
  const mpmc_shm_status sent = mpmc_shm_send(channel, "hello", 5);
  const mpmc_shm_status received = mpmc_shm_try_recv(channel, msg);
  const int owner_ok = msg->owner == channel;
  const int length_ok = msg->len == 5;
  const int data_present = msg->data != NULL;
  int payload_ok = 0;
  if (msg->data != NULL) {
    // NOLINTNEXTLINE(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers): the literal is the value under test
    payload_ok = memcmp(msg->data, "hello", 5) == 0;
  }
  CHECK_STATUS(sent, MPMC_SHM_OK);
  CHECK_STATUS(received, MPMC_SHM_OK);
  CHECK(owner_ok);
  CHECK(length_ok);
  CHECK(data_present);
  if (msg->data != NULL) {
    CHECK(payload_ok);
  }
}

static void check_release_clears(mpmc_shm *channel, mpmc_shm_message *msg) {
  const mpmc_shm_status released = mpmc_shm_release(channel, msg);
  const int owner_cleared = msg->owner == NULL;
  const int data_cleared = msg->data == NULL;
  CHECK_STATUS(released, MPMC_SHM_OK);
  CHECK(owner_cleared);
  CHECK(data_cleared);
}

static void check_empty_recv(mpmc_shm *channel) {
  mpmc_shm_message msg;
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
  memset(&msg, 0, sizeof(msg));
  const mpmc_shm_status received = mpmc_shm_try_recv(channel, &msg);
  const int owner_cleared = msg.owner == NULL;
  CHECK_STATUS(received, MPMC_SHM_EMPTY);
  CHECK(owner_cleared);
}

static void check_ephemeral_restart(const char *name,
                                    const mpmc_shm_config *cfg,
                                    mpmc_shm_nonce gen1, mpmc_shm_status *err) {
  mpmc_shm *channel = connect_checked(name, cfg, err);
  if (channel == NULL) {
    return;
  }
  const mpmc_shm_nonce gen2 = mpmc_shm_generation(channel);
  const int generation_changed = gen2.lo != gen1.lo || gen2.hi != gen1.hi;
  const mpmc_shm_status sent = mpmc_shm_send(channel, "x", 1);
  mpmc_shm_message msg;
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
  memset(&msg, 0, sizeof(msg));
  const mpmc_shm_status received = mpmc_shm_try_recv(channel, &msg);
  const int payload_ok = msg.len == 1 && msg.data[0] == 'x';
  const mpmc_shm_status released = mpmc_shm_release(channel, &msg);
  mpmc_shm_close(channel);
  const mpmc_shm_status removed = mpmc_shm_remove(name, err);
  CHECK(generation_changed);
  CHECK_STATUS(sent, MPMC_SHM_OK);
  CHECK_STATUS(received, MPMC_SHM_OK);
  CHECK(payload_ok);
  CHECK_STATUS(released, MPMC_SHM_OK);
  CHECK_STATUS(removed, MPMC_SHM_NOT_FOUND);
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
  const uint64_t capacity = mpmc_shm_capacity(channel);
  const uint64_t slot_size = mpmc_shm_slot_size(channel);
  const mpmc_shm_nonce gen1 = mpmc_shm_generation(channel);

  {
    mpmc_shm_message msg;
    check_hello_send_recv(channel, &msg);
    check_release_clears(channel, &msg);
  }
  check_empty_recv(channel);

  mpmc_shm_close(channel);
  const mpmc_shm_status removed = mpmc_shm_remove(name, &err);
  const mpmc_shm_status removed_status = err;

  /* Ephemeral across the no-participant gap: a fresh generation. */
  check_ephemeral_restart(name, &cfg, gen1, &err);

  CHECK(capacity == 8);
  CHECK(slot_size == 64);
  CHECK((gen1.lo | gen1.hi) != 0);
  CHECK_STATUS(removed, MPMC_SHM_NOT_FOUND);
  CHECK(removed_status == MPMC_SHM_NOT_FOUND);
}

static void fill_slots(mpmc_shm *channel, uint64_t count) {
  mpmc_shm_status sent[SLOTS_SMALL];
  for (uint64_t i = 0; i < count; ++i) {
    char payload[SLOT_BYTES_32];
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
    memset(payload, (int)('a' + i), sizeof(payload));
    sent[i] = mpmc_shm_send(channel, payload, sizeof(payload));
  }
  for (uint64_t i = 0; i < count; ++i) {
    CHECK_STATUS(sent[i], MPMC_SHM_OK);
  }
}

static void check_full_rejection(mpmc_shm *channel) {
  const mpmc_shm_status sent = mpmc_shm_send(channel, "x", 1);
  void *buffer = NULL;
  uint64_t capacity = 0;
  mpmc_shm_ticket ticket;
  const mpmc_shm_status reserved =
      mpmc_shm_try_reserve(channel, &buffer, &capacity, &ticket);
  CHECK_STATUS(sent, MPMC_SHM_NO_BUFFER);
  CHECK_STATUS(reserved, MPMC_SHM_NO_BUFFER);
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity): linear scenario composition; extracting helpers would hide the tested sequence
static void drain_payload_slots(mpmc_shm *channel, uint64_t count) {
  mpmc_shm_status received[SLOTS_SMALL];
  int length_ok[SLOTS_SMALL];
  int head_ok[SLOTS_SMALL];
  int tail_ok[SLOTS_SMALL];
  mpmc_shm_status released[SLOTS_SMALL];
  for (uint64_t i = 0; i < count; ++i) {
    mpmc_shm_message msg;
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
    memset(&msg, 0, sizeof(msg));
    received[i] = mpmc_shm_try_recv(channel, &msg);
    // NOLINTNEXTLINE(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers): the literal is the value under test
    length_ok[i] = msg.len == 32;
    // NOLINTNEXTLINE(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers): the literal is the value under test
    head_ok[i] = msg.len == 32 && msg.data[0] == (uint8_t)('a' + i);
    // NOLINTNEXTLINE(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers): the literal is the value under test
    tail_ok[i] = msg.len == 32 && msg.data[31] == (uint8_t)('a' + i);
    released[i] = mpmc_shm_release(channel, &msg);
  }
  for (uint64_t i = 0; i < count; ++i) {
    CHECK_STATUS(received[i], MPMC_SHM_OK);
    CHECK(length_ok[i]);
    CHECK(head_ok[i]);
    CHECK(tail_ok[i]);
    CHECK_STATUS(released[i], MPMC_SHM_OK);
  }
}

static void check_zero_length(mpmc_shm *channel) {
  const mpmc_shm_status sent = mpmc_shm_send(channel, NULL, 0);
  mpmc_shm_message msg;
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
  memset(&msg, 0, sizeof(msg));
  const mpmc_shm_status received = mpmc_shm_try_recv(channel, &msg);
  const int length_ok = msg.len == 0;
  const int data_present = msg.data != NULL;
  const mpmc_shm_status released = mpmc_shm_release(channel, &msg);
  CHECK_STATUS(sent, MPMC_SHM_OK);
  CHECK_STATUS(received, MPMC_SHM_OK);
  CHECK(length_ok);
  CHECK(data_present);
  CHECK_STATUS(released, MPMC_SHM_OK);
}

static void send_values(mpmc_shm *channel, uint64_t count) {
  mpmc_shm_status sent[SLOTS_SMALL];
  for (uint64_t i = 0; i < count; ++i) {
    sent[i] = mpmc_shm_send(channel, &i, sizeof(i));
  }
  for (uint64_t i = 0; i < count; ++i) {
    CHECK_STATUS(sent[i], MPMC_SHM_OK);
  }
}

static void drain_values(mpmc_shm *channel, uint64_t count) {
  mpmc_shm_status received[SLOTS_SMALL];
  uint64_t values[SLOTS_SMALL];
  mpmc_shm_status released[SLOTS_SMALL];
  for (uint64_t i = 0; i < count; ++i) {
    mpmc_shm_message msg;
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
    memset(&msg, 0, sizeof(msg));
    received[i] = mpmc_shm_try_recv(channel, &msg);
    values[i] = 0;
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
    memcpy(&values[i], msg.data, sizeof(values[i]));
    released[i] = mpmc_shm_release(channel, &msg);
  }
  for (uint64_t i = 0; i < count; ++i) {
    CHECK_STATUS(received[i], MPMC_SHM_OK);
    CHECK(values[i] == i);
    CHECK_STATUS(released[i], MPMC_SHM_OK);
  }
}

static void check_too_large_then_refill(mpmc_shm *channel) {
  const mpmc_shm_status too_large =
      mpmc_shm_send(channel, "123456789012345678901234567890123", 33);
  send_values(channel, 4);
  const mpmc_shm_status overflow =
      mpmc_shm_send(channel, &(uint64_t){0}, sizeof(uint64_t));
  drain_values(channel, 4);
  CHECK_STATUS(too_large, MPMC_SHM_TOO_LARGE);
  CHECK_STATUS(overflow, MPMC_SHM_NO_BUFFER);
}

static void check_publish_too_large(mpmc_shm *channel) {
  void *buffer = NULL;
  uint64_t capacity = 0;
  mpmc_shm_ticket ticket;
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
  memset(&ticket, 0, sizeof(ticket));
  const mpmc_shm_status reserved =
      mpmc_shm_try_reserve(channel, &buffer, &capacity, &ticket);
  const int buffer_present = buffer != NULL;
  const int capacity_ok = capacity == 32;
  const mpmc_shm_status published = mpmc_shm_publish(channel, &ticket, 33);
  const int owner_cleared = ticket.owner == NULL;
  CHECK_STATUS(reserved, MPMC_SHM_OK);
  CHECK(buffer_present);
  CHECK(capacity_ok);
  CHECK_STATUS(published, MPMC_SHM_TOO_LARGE);
  CHECK(owner_cleared);
}

static void check_reserve_cancel(mpmc_shm *channel) {
  void *buffer = NULL;
  uint64_t capacity = 0;
  mpmc_shm_ticket ticket;
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
  memset(&ticket, 0, sizeof(ticket));
  const mpmc_shm_status reserved =
      mpmc_shm_try_reserve(channel, &buffer, &capacity, &ticket);
  const mpmc_shm_status cancelled = mpmc_shm_cancel(channel, &ticket);
  const int owner_cleared = ticket.owner == NULL;
  CHECK_STATUS(reserved, MPMC_SHM_OK);
  CHECK_STATUS(cancelled, MPMC_SHM_OK);
  CHECK(owner_cleared);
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
  const mpmc_shm_status reserved =
      mpmc_shm_try_reserve(pair.first, &buffer, &capacity, &ticket);
  const mpmc_shm_ticket original = ticket;
  const mpmc_shm_status wrong_owner = mpmc_shm_publish(pair.second, &ticket, 0);
  const int owner_preserved =
      ticket.owner == original.owner && ticket.slot == original.slot;
  ticket.slot = 4; /* out of range for four slots */
  const mpmc_shm_status out_of_range = mpmc_shm_publish(pair.first, &ticket, 0);
  const int rejected_owner = ticket.owner == pair.first;
  const int rejected_slot = ticket.slot == 4;
  ticket = original;
  const mpmc_shm_status published = mpmc_shm_publish(pair.first, &ticket, 0);
  CHECK_STATUS(reserved, MPMC_SHM_OK);
  CHECK_STATUS(wrong_owner, MPMC_SHM_INVALID);
  CHECK(owner_preserved);
  CHECK_STATUS(out_of_range, MPMC_SHM_INVALID);
  CHECK(rejected_owner);
  CHECK(rejected_slot);
  CHECK_STATUS(published, MPMC_SHM_OK);
}

static void check_invalid_release(struct shm_pair pair) {
  mpmc_shm_message msg;
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
  memset(&msg, 0, sizeof(msg));
  const mpmc_shm_status received = mpmc_shm_try_recv(pair.second, &msg);
  const mpmc_shm_message original = msg;
  const mpmc_shm_status wrong_owner = mpmc_shm_release(pair.first, &msg);
  const int owner_preserved = msg.owner == original.owner;
  const mpmc_shm_status released = mpmc_shm_release(pair.second, &msg);
  const int owner_cleared = msg.owner == NULL;
  const int data_cleared = msg.data == NULL;
  CHECK_STATUS(received, MPMC_SHM_OK);
  CHECK_STATUS(wrong_owner, MPMC_SHM_INVALID);
  CHECK(owner_preserved);
  CHECK_STATUS(released, MPMC_SHM_OK);
  CHECK(owner_cleared);
  CHECK(data_cleared);
}

static void check_null_calls(struct shm_pair pair) {
  const mpmc_shm_status null_send = mpmc_shm_send(NULL, "x", 1);
  const mpmc_shm_status null_reserve =
      mpmc_shm_try_reserve(NULL, NULL, NULL, NULL);
  const mpmc_shm_status null_publish = mpmc_shm_publish(NULL, NULL, 0);
  const mpmc_shm_status null_cancel = mpmc_shm_cancel(NULL, NULL);
  const mpmc_shm_status null_recv = mpmc_shm_try_recv(NULL, NULL);
  const mpmc_shm_status null_release = mpmc_shm_release(NULL, NULL);
  const mpmc_shm_status null_payload = mpmc_shm_send(pair.first, NULL, 1);
  CHECK_STATUS(null_send, MPMC_SHM_INVALID);
  CHECK_STATUS(null_reserve, MPMC_SHM_INVALID);
  CHECK_STATUS(null_publish, MPMC_SHM_INVALID);
  CHECK_STATUS(null_cancel, MPMC_SHM_INVALID);
  CHECK_STATUS(null_recv, MPMC_SHM_INVALID);
  CHECK_STATUS(null_release, MPMC_SHM_INVALID);
  CHECK_STATUS(null_payload, MPMC_SHM_INVALID);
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

struct wrap_results {
  int send_failed;
  int overflow_failed;
  int recv_failed;
  int value_mismatch;
  int release_failed;
  int invalid_recv_failed;
};

static void run_wrap_round(mpmc_shm *channel, uint64_t round,
                           struct wrap_results *results) {
  for (uint64_t i = 0; i < WRAP_VALUES; ++i) {
    uint64_t value = round * WRAP_VALUES + i;
    if (mpmc_shm_send(channel, &value, sizeof(value)) != MPMC_SHM_OK) {
      results->send_failed = 1;
    }
  }
  if (mpmc_shm_send(channel, &(uint64_t){0}, sizeof(uint64_t)) !=
      MPMC_SHM_NO_BUFFER) {
    results->overflow_failed = 1;
  }
  for (uint64_t i = 0; i < WRAP_VALUES; ++i) {
    mpmc_shm_message msg;
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
    memset(&msg, 0, sizeof(msg));
    if (mpmc_shm_try_recv(channel, &msg) != MPMC_SHM_OK) {
      results->recv_failed = 1;
    }
    uint64_t value = 0;
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
    memcpy(&value, msg.data, sizeof(value));
    if (value != round * WRAP_VALUES + i) {
      results->value_mismatch = 1;
    }
    if (mpmc_shm_release(channel, &msg) != MPMC_SHM_OK) {
      results->release_failed = 1;
    }
  }
  if (mpmc_shm_try_recv(channel, NULL) != MPMC_SHM_INVALID) {
    results->invalid_recv_failed = 1;
  }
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
  struct wrap_results results = {0, 0, 0, 0, 0, 0};
  for (uint64_t round = 0; round < WRAP_ROUNDS; ++round) {
    run_wrap_round(channel, round, &results);
  }
  mpmc_shm_close(channel);
  cleanup_name(name);
  CHECK(!results.send_failed);
  CHECK(!results.overflow_failed);
  CHECK(!results.recv_failed);
  CHECK(!results.value_mismatch);
  CHECK(!results.release_failed);
  CHECK(!results.invalid_recv_failed);
}

static void check_config_rejections(const char *name,
                                    const mpmc_shm_config *cfg8,
                                    const mpmc_shm_config *cfg128,
                                    mpmc_shm_status *err) {
  const mpmc_shm *eight = mpmc_shm_connect(name, cfg8, err);
  const mpmc_shm_status eight_status = *err;
  const mpmc_shm *large = mpmc_shm_connect(name, cfg128, err);
  const mpmc_shm_status large_status = *err;
  CHECK(eight == NULL);
  CHECK(eight_status == MPMC_SHM_MISMATCH);
  CHECK(large == NULL);
  CHECK(large_status == MPMC_SHM_MISMATCH);
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity): linear scenario composition; extracting helpers would hide the tested sequence
static void check_second_handle(const char *name, const mpmc_shm_config *cfg4,
                                mpmc_shm *first, mpmc_shm_status *err) {
  mpmc_shm *second = mpmc_shm_connect(name, cfg4, err);
  uint64_t capacity = 0;
  uint64_t slot_size = 0;
  mpmc_shm_status sent = MPMC_SHM_INVALID;
  mpmc_shm_status received = MPMC_SHM_INVALID;
  int payload_ok = 0;
  mpmc_shm_status released = MPMC_SHM_INVALID;
  if (second != NULL) {
    capacity = mpmc_shm_capacity(second);
    slot_size = mpmc_shm_slot_size(second);
    sent = mpmc_shm_send(first, "ok", 2);
    mpmc_shm_message msg;
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
    memset(&msg, 0, sizeof(msg));
    received = mpmc_shm_try_recv(second, &msg);
    payload_ok = msg.len == 2 && memcmp(msg.data, "ok", 2) == 0;
    released = mpmc_shm_release(second, &msg);
    mpmc_shm_close(second);
  }
  CHECK(second != NULL);
  if (second != NULL) {
    CHECK(capacity == 4);
    CHECK(slot_size == 64);
    CHECK_STATUS(sent, MPMC_SHM_OK);
    CHECK_STATUS(received, MPMC_SHM_OK);
    CHECK(payload_ok);
    CHECK_STATUS(released, MPMC_SHM_OK);
  }
}

static void check_fresh_after_removal(const char *name,
                                      const mpmc_shm_config *cfg,
                                      mpmc_shm_status *err) {
  mpmc_shm *channel = mpmc_shm_connect(name, cfg, err);
  uint64_t capacity = 0;
  if (channel != NULL) {
    capacity = mpmc_shm_capacity(channel);
    mpmc_shm_close(channel);
  }
  CHECK(channel != NULL);
  if (channel != NULL) {
    CHECK(capacity == 8);
  }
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
  const mpmc_shm_status removed = mpmc_shm_remove(name, &err);

  /* With no live holders, a different config creates a fresh channel. */
  check_fresh_after_removal(name, &cfg8, &err);
  cleanup_name(name);
  CHECK_STATUS(removed, MPMC_SHM_NOT_FOUND);
}

struct late_reservation {
  void *buffer;
  uint64_t capacity;
  mpmc_shm_ticket ticket;
};

static void send_three(mpmc_shm *channel) {
  mpmc_shm_status sent[SLOTS_SMALL];
  for (uint64_t i = 0; i < 3; ++i) {
    sent[i] = mpmc_shm_send(channel, &i, sizeof(i));
  }
  for (uint64_t i = 0; i < 3; ++i) {
    CHECK_STATUS(sent[i], MPMC_SHM_OK);
  }
}

static struct late_reservation reserve_late(mpmc_shm *channel) {
  struct late_reservation late;
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
  memset(&late, 0, sizeof(late));
  const mpmc_shm_status reserved =
      mpmc_shm_try_reserve(channel, &late.buffer, &late.capacity, &late.ticket);
  const int reservation_ok = late.buffer != NULL && late.capacity == 64;
  if (reservation_ok) {
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
    memcpy(late.buffer, "late", 4);
  }
  CHECK_STATUS(reserved, MPMC_SHM_OK);
  CHECK(reservation_ok);
  return late;
}

static void check_removal_blocks(mpmc_shm *channel, const char *name,
                                 mpmc_shm_status *err) {
  const mpmc_shm_status removed = mpmc_shm_remove(name, err);
  const mpmc_shm_status removed_status = *err;
  const mpmc_shm_status sent =
      mpmc_shm_send(channel, &(uint64_t){9}, sizeof(uint64_t));
  void *buffer = NULL;
  uint64_t capacity = 0;
  mpmc_shm_ticket ticket;
  const mpmc_shm_status reserved =
      mpmc_shm_try_reserve(channel, &buffer, &capacity, &ticket);
  CHECK_STATUS(removed, MPMC_SHM_OK);
  CHECK(removed_status == MPMC_SHM_OK);
  CHECK_STATUS(sent, MPMC_SHM_REMOVED);
  CHECK_STATUS(reserved, MPMC_SHM_REMOVED);
}

static void drain_three(mpmc_shm *channel) {
  mpmc_shm_status received[SLOTS_SMALL];
  uint64_t values[SLOTS_SMALL];
  mpmc_shm_status released[SLOTS_SMALL];
  for (uint64_t i = 0; i < 3; ++i) {
    mpmc_shm_message msg;
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
    memset(&msg, 0, sizeof(msg));
    received[i] = mpmc_shm_try_recv(channel, &msg);
    values[i] = SENTINEL;
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
    memcpy(&values[i], msg.data, sizeof(values[i]));
    released[i] = mpmc_shm_release(channel, &msg);
  }
  for (uint64_t i = 0; i < 3; ++i) {
    CHECK_STATUS(received[i], MPMC_SHM_OK);
    CHECK(values[i] == i);
    CHECK_STATUS(released[i], MPMC_SHM_OK);
  }
}

static void check_removed_empty(mpmc_shm *channel) {
  mpmc_shm_message msg;
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
  memset(&msg, 0, sizeof(msg));
  /* Empty plus retirement is a nonterminal observation: a reservation
   * admitted before removal may still publish. */
  const mpmc_shm_status received = mpmc_shm_try_recv(channel, &msg);
  CHECK_STATUS(received, MPMC_SHM_REMOVED);
}

static void check_late_message(mpmc_shm *channel) {
  mpmc_shm_message msg;
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
  memset(&msg, 0, sizeof(msg));
  const mpmc_shm_status received = mpmc_shm_try_recv(channel, &msg);
  const int payload_ok = msg.len == 4 && memcmp(msg.data, "late", 4) == 0;
  const mpmc_shm_status released = mpmc_shm_release(channel, &msg);
  CHECK_STATUS(received, MPMC_SHM_OK);
  CHECK(payload_ok);
  CHECK_STATUS(released, MPMC_SHM_OK);
}

static void check_removed_twice(mpmc_shm *channel) {
  mpmc_shm_message msg;
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
  memset(&msg, 0, sizeof(msg));
  const mpmc_shm_status received = mpmc_shm_try_recv(channel, &msg);
  const mpmc_shm_status received_again = mpmc_shm_try_recv(channel, &msg);
  CHECK_STATUS(received, MPMC_SHM_REMOVED);
  CHECK_STATUS(received_again, MPMC_SHM_REMOVED);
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
  const mpmc_shm_status published =
      mpmc_shm_publish(pair.first, &late.ticket, 4);
  check_late_message(pair.second);
  check_removed_twice(pair.second);

  close_pair(pair);
  const mpmc_shm_status removed = mpmc_shm_remove(name, &err);
  CHECK_STATUS(published, MPMC_SHM_OK);
  CHECK_STATUS(removed, MPMC_SHM_NOT_FOUND);
}

static void check_min_sends(mpmc_shm *channel) {
  const uint64_t capacity = mpmc_shm_capacity(channel);
  const uint64_t slot_size = mpmc_shm_slot_size(channel);
  const mpmc_shm_status first = mpmc_shm_send(channel, "a", 1);
  const mpmc_shm_status zero = mpmc_shm_send(channel, NULL, 0);
  const mpmc_shm_status overflow = mpmc_shm_send(channel, "b", 1);
  CHECK(capacity == 2);
  CHECK(slot_size == 1);
  CHECK_STATUS(first, MPMC_SHM_OK);
  CHECK_STATUS(zero, MPMC_SHM_OK);
  CHECK_STATUS(overflow, MPMC_SHM_NO_BUFFER);
}

static void drain_min_messages(mpmc_shm *channel) {
  mpmc_shm_message msg;
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
  memset(&msg, 0, sizeof(msg));
  const mpmc_shm_status first = mpmc_shm_try_recv(channel, &msg);
  const int first_payload_ok = msg.len == 1 && msg.data[0] == 'a';
  const mpmc_shm_status first_release = mpmc_shm_release(channel, &msg);
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
  memset(&msg, 0, sizeof(msg));
  const mpmc_shm_status second = mpmc_shm_try_recv(channel, &msg);
  const int second_payload_ok = msg.len == 0 && msg.data != NULL;
  const mpmc_shm_status second_release = mpmc_shm_release(channel, &msg);
  CHECK_STATUS(first, MPMC_SHM_OK);
  CHECK(first_payload_ok);
  CHECK_STATUS(first_release, MPMC_SHM_OK);
  CHECK_STATUS(second, MPMC_SHM_OK);
  CHECK(second_payload_ok);
  CHECK_STATUS(second_release, MPMC_SHM_OK);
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
  const mpmc_shm_status too_large = mpmc_shm_send(channel, "c", 2);
  mpmc_shm_close(channel);
  cleanup_name(name);
  CHECK_STATUS(too_large, MPMC_SHM_TOO_LARGE);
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
