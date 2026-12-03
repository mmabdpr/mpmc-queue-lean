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

#include <stdint.h>
#include "test_shm_util.h"
#include "test_util.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static void cleanup_name(const char *name) {
  (void)mpmc_shm_remove(name, NULL);
}

static void test_validation(void) {
  mpmc_shm_status err = MPMC_SHM_OK;
  const volatile uint64_t *epoch = mpmc_shm_fork_epoch();
  CHECK(epoch != NULL);
  CHECK(epoch == NULL || *epoch != 0);
  mpmc_shm_config cfg = mpmc_test_config((mpmc_test_geometry){4, 64});
  char name[64];
  mpmc_test_name(name, sizeof(name), "shm-api", "validation");

  CHECK(mpmc_shm_connect(NULL, &cfg, &err) == NULL);
  CHECK(err == MPMC_SHM_INVALID_NAME);
  CHECK(mpmc_shm_connect("", &cfg, &err) == NULL);
  CHECK(err == MPMC_SHM_INVALID_NAME);
  CHECK(mpmc_shm_connect(".", &cfg, &err) == NULL);
  CHECK(err == MPMC_SHM_INVALID_NAME);
  CHECK(mpmc_shm_connect("..", &cfg, &err) == NULL);
  CHECK(err == MPMC_SHM_INVALID_NAME);
  CHECK(mpmc_shm_connect("a/b", &cfg, &err) == NULL);
  CHECK(err == MPMC_SHM_INVALID_NAME);

  {
    char long_name[MPMC_SHM_NAME_MAX + 2];
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): C11 Annex-K `_s` variants are unavailable on Linux and macOS
    memset(long_name, 'a', sizeof(long_name));
    long_name[sizeof(long_name) - 1] = '\0';
    CHECK(mpmc_shm_connect(long_name, &cfg, &err) == NULL);
    CHECK(err == MPMC_SHM_INVALID_NAME);
  }
  {
    /* The documented maximum name is accepted. */
    char max_name[MPMC_SHM_NAME_MAX + 1];
    int prefix =
        // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): C11 Annex-K `_s` variants are unavailable on Linux and macOS
        snprintf(max_name, sizeof(max_name), "shm-max-%ld-", (long)getpid());
    CHECK(prefix > 0 && (size_t)prefix < sizeof(max_name));
    if (prefix > 0 && (size_t)prefix < sizeof(max_name)) {
      // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): C11 Annex-K `_s` variants are unavailable on Linux and macOS
      memset(max_name + prefix, 'x', sizeof(max_name) - 1 - (size_t)prefix);
      max_name[MPMC_SHM_NAME_MAX] = '\0';
      mpmc_shm *max_ch = mpmc_shm_connect(max_name, &cfg, &err);
      CHECK(max_ch != NULL);
      if (max_ch != NULL) {
        CHECK(err == MPMC_SHM_OK);
        mpmc_shm_close(max_ch);
        (void)mpmc_shm_remove(max_name, NULL);
      }
    }
  }

  CHECK(mpmc_shm_connect(name, NULL, &err) == NULL);
  CHECK(err == MPMC_SHM_INVALID_CONFIG);

  {
    mpmc_shm_config bad = cfg;
    bad.size = 0;
    CHECK(mpmc_shm_connect(name, &bad, &err) == NULL);
    CHECK(err == MPMC_SHM_INVALID_CONFIG);
  }
  {
    mpmc_shm_config bad = cfg;
    bad.size = (uint32_t)sizeof(bad) - 1U;
    CHECK(mpmc_shm_connect(name, &bad, &err) == NULL);
    CHECK(err == MPMC_SHM_INVALID_CONFIG);
  }
  {
    mpmc_shm_config bad = cfg;
    bad.peers = MPMC_SHM_PEERS_NONE;
    CHECK(mpmc_shm_connect(name, &bad, &err) == NULL);
    CHECK(err == MPMC_SHM_TRUST_NOT_DECLARED);
  }
  {
    mpmc_shm_config bad = cfg;
    bad.peers = 99;
    CHECK(mpmc_shm_connect(name, &bad, &err) == NULL);
    CHECK(err == MPMC_SHM_INVALID_CONFIG);
  }
  {
    static const uint64_t bad_slots[] = {0, 1, 3, 6, (UINT64_C(1) << 25U)};
    for (size_t i = 0; i < sizeof(bad_slots) / sizeof(bad_slots[0]); ++i) {
      mpmc_shm_config bad = cfg;
      bad.slots = bad_slots[i];
      CHECK(mpmc_shm_connect(name, &bad, &err) == NULL);
      CHECK(err == MPMC_SHM_INVALID_CONFIG);
    }
  }
  {
    mpmc_shm_config bad = cfg;
    bad.slot_size = 0;
    CHECK(mpmc_shm_connect(name, &bad, &err) == NULL);
    CHECK(err == MPMC_SHM_INVALID_CONFIG);
  }
  {
    mpmc_shm_config bad = cfg;
    bad.slot_size = MPMC_SHM_MAX_SLOT_SIZE + 1;
    CHECK(mpmc_shm_connect(name, &bad, &err) == NULL);
    CHECK(err == MPMC_SHM_INVALID_CONFIG);
  }
  {
    mpmc_shm_config bad = cfg;
    bad.slots = MPMC_SHM_MAX_SLOTS;
    bad.slot_size = MPMC_SHM_MAX_SLOT_SIZE;
    CHECK(mpmc_shm_connect(name, &bad, &err) == NULL);
    CHECK(err == MPMC_SHM_INVALID_CONFIG);
  }

  CHECK(mpmc_shm_remove("bad/name", &err) == MPMC_SHM_INVALID_NAME);
  CHECK(err == MPMC_SHM_INVALID_NAME);
  {
    char missing[64];
    mpmc_test_name(missing, sizeof(missing), "shm-api", "missing");
    CHECK(mpmc_shm_remove(missing, &err) == MPMC_SHM_NOT_FOUND);
    CHECK(err == MPMC_SHM_NOT_FOUND);
  }

  CHECK(mpmc_shm_strerror(MPMC_SHM_OK) != NULL);
  CHECK(strcmp(mpmc_shm_strerror(MPMC_SHM_OK), "ok") == 0);
  CHECK(mpmc_shm_strerror((mpmc_shm_status)9999) != NULL);
  CHECK(mpmc_shm_capacity(NULL) == 0);
  CHECK(mpmc_shm_slot_size(NULL) == 0);
  CHECK(mpmc_shm_generation(NULL).lo == 0);
  CHECK(mpmc_shm_generation(NULL).hi == 0);
}

static void test_basic_and_lifecycle(void) {
  char name[64];
  mpmc_test_name(name, sizeof(name), "shm-api", "basic");
  mpmc_shm_config cfg = mpmc_test_config((mpmc_test_geometry){8, 64});
  mpmc_shm_status err = MPMC_SHM_OK;

  mpmc_shm *ch = mpmc_shm_connect(name, &cfg, &err);
  CHECK(ch != NULL);
  CHECK(err == MPMC_SHM_OK);
  if (ch == NULL) {
    return;
  }
  CHECK(mpmc_shm_capacity(ch) == 8);
  CHECK(mpmc_shm_slot_size(ch) == 64);
  mpmc_shm_nonce gen1 = mpmc_shm_generation(ch);
  CHECK((gen1.lo | gen1.hi) != 0);

  CHECK_STATUS(mpmc_shm_send(ch, "hello", 5), MPMC_SHM_OK);
  {
    mpmc_shm_message msg;
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): C11 Annex-K `_s` variants are unavailable on Linux and macOS
    memset(&msg, 0, sizeof(msg));
    CHECK_STATUS(mpmc_shm_try_recv(ch, &msg), MPMC_SHM_OK);
    CHECK(msg.owner == ch);
    CHECK(msg.len == 5);
    CHECK(msg.data != NULL);
    if (msg.data != NULL) {
      CHECK(memcmp(msg.data, "hello", 5) == 0);
    }
    CHECK_STATUS(mpmc_shm_release(ch, &msg), MPMC_SHM_OK);
    CHECK(msg.owner == NULL);
    CHECK(msg.data == NULL);
  }
  {
    mpmc_shm_message msg;
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): C11 Annex-K `_s` variants are unavailable on Linux and macOS
    memset(&msg, 0, sizeof(msg));
    CHECK_STATUS(mpmc_shm_try_recv(ch, &msg), MPMC_SHM_EMPTY);
    CHECK(msg.owner == NULL);
  }

  mpmc_shm_close(ch);
  CHECK_STATUS(mpmc_shm_remove(name, &err), MPMC_SHM_NOT_FOUND);
  CHECK(err == MPMC_SHM_NOT_FOUND);

  /* Ephemeral across the no-participant gap: a fresh generation. */
  ch = mpmc_shm_connect(name, &cfg, &err);
  CHECK(ch != NULL);
  if (ch == NULL) {
    return;
  }
  mpmc_shm_nonce gen2 = mpmc_shm_generation(ch);
  CHECK(gen2.lo != gen1.lo || gen2.hi != gen1.hi);
  CHECK_STATUS(mpmc_shm_send(ch, "x", 1), MPMC_SHM_OK);
  {
    mpmc_shm_message msg;
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): C11 Annex-K `_s` variants are unavailable on Linux and macOS
    memset(&msg, 0, sizeof(msg));
    CHECK_STATUS(mpmc_shm_try_recv(ch, &msg), MPMC_SHM_OK);
    CHECK(msg.len == 1 && msg.data[0] == 'x');
    CHECK_STATUS(mpmc_shm_release(ch, &msg), MPMC_SHM_OK);
  }
  mpmc_shm_close(ch);
  CHECK_STATUS(mpmc_shm_remove(name, &err), MPMC_SHM_NOT_FOUND);
}

static void test_full_empty_zero_and_tokens(void) {
  char name[64];
  mpmc_test_name(name, sizeof(name), "shm-api", "full");
  mpmc_shm_config cfg = mpmc_test_config((mpmc_test_geometry){4, 32});
  mpmc_shm_status err = MPMC_SHM_OK;
  mpmc_shm *ch = mpmc_shm_connect(name, &cfg, &err);
  CHECK(ch != NULL);
  if (ch == NULL) {
    return;
  }

  for (uint64_t i = 0; i < 4; ++i) {
    char payload[32];
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): C11 Annex-K `_s` variants are unavailable on Linux and macOS
    memset(payload, (int)('a' + i), sizeof(payload));
    CHECK_STATUS(mpmc_shm_send(ch, payload, sizeof(payload)), MPMC_SHM_OK);
  }
  CHECK_STATUS(mpmc_shm_send(ch, "x", 1), MPMC_SHM_NO_BUFFER);
  {
    void *buffer = NULL;
    uint64_t capacity = 0;
    mpmc_shm_ticket ticket;
    CHECK_STATUS(mpmc_shm_try_reserve(ch, &buffer, &capacity, &ticket),
                 MPMC_SHM_NO_BUFFER);
  }
  for (uint64_t i = 0; i < 4; ++i) {
    mpmc_shm_message msg;
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): C11 Annex-K `_s` variants are unavailable on Linux and macOS
    memset(&msg, 0, sizeof(msg));
    CHECK_STATUS(mpmc_shm_try_recv(ch, &msg), MPMC_SHM_OK);
    CHECK(msg.len == 32);
    CHECK(msg.data[0] == (uint8_t)('a' + i));
    CHECK(msg.data[31] == (uint8_t)('a' + i));
    CHECK_STATUS(mpmc_shm_release(ch, &msg), MPMC_SHM_OK);
  }
  {
    mpmc_shm_message msg;
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): C11 Annex-K `_s` variants are unavailable on Linux and macOS
    memset(&msg, 0, sizeof(msg));
    CHECK_STATUS(mpmc_shm_try_recv(ch, &msg), MPMC_SHM_EMPTY);
  }

  /* Zero-length messages are valid and expose a non-NULL data pointer. */
  CHECK_STATUS(mpmc_shm_send(ch, NULL, 0), MPMC_SHM_OK);
  {
    mpmc_shm_message msg;
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): C11 Annex-K `_s` variants are unavailable on Linux and macOS
    memset(&msg, 0, sizeof(msg));
    CHECK_STATUS(mpmc_shm_try_recv(ch, &msg), MPMC_SHM_OK);
    CHECK(msg.len == 0);
    CHECK(msg.data != NULL);
    CHECK_STATUS(mpmc_shm_release(ch, &msg), MPMC_SHM_OK);
  }

  /* Too large is rejected before consuming capacity. */
  CHECK_STATUS(mpmc_shm_send(ch, "123456789012345678901234567890123", 33),
               MPMC_SHM_TOO_LARGE);
  for (uint64_t i = 0; i < 4; ++i) {
    CHECK_STATUS(mpmc_shm_send(ch, &i, sizeof(i)), MPMC_SHM_OK);
  }
  CHECK_STATUS(mpmc_shm_send(ch, &(uint64_t){0}, sizeof(uint64_t)),
               MPMC_SHM_NO_BUFFER);
  for (uint64_t i = 0; i < 4; ++i) {
    mpmc_shm_message msg;
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): C11 Annex-K `_s` variants are unavailable on Linux and macOS
    memset(&msg, 0, sizeof(msg));
    CHECK_STATUS(mpmc_shm_try_recv(ch, &msg), MPMC_SHM_OK);
    uint64_t value = 0;
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): C11 Annex-K `_s` variants are unavailable on Linux and macOS
    memcpy(&value, msg.data, sizeof(value));
    CHECK(value == i);
    CHECK_STATUS(mpmc_shm_release(ch, &msg), MPMC_SHM_OK);
  }

  /* publish TOO_LARGE consumes and recycles the reservation. */
  {
    void *buffer = NULL;
    uint64_t capacity = 0;
    mpmc_shm_ticket ticket;
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): C11 Annex-K `_s` variants are unavailable on Linux and macOS
    memset(&ticket, 0, sizeof(ticket));
    CHECK_STATUS(mpmc_shm_try_reserve(ch, &buffer, &capacity, &ticket),
                 MPMC_SHM_OK);
    CHECK(buffer != NULL);
    CHECK(capacity == 32);
    CHECK_STATUS(mpmc_shm_publish(ch, &ticket, 33), MPMC_SHM_TOO_LARGE);
    CHECK(ticket.owner == NULL);
  }
  for (uint64_t i = 0; i < 4; ++i) {
    CHECK_STATUS(mpmc_shm_send(ch, &i, sizeof(i)), MPMC_SHM_OK);
  }
  for (uint64_t i = 0; i < 4; ++i) {
    mpmc_shm_message msg;
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): C11 Annex-K `_s` variants are unavailable on Linux and macOS
    memset(&msg, 0, sizeof(msg));
    CHECK_STATUS(mpmc_shm_try_recv(ch, &msg), MPMC_SHM_OK);
    CHECK_STATUS(mpmc_shm_release(ch, &msg), MPMC_SHM_OK);
  }

  /* reserve/cancel restores the slot. */
  {
    void *buffer = NULL;
    uint64_t capacity = 0;
    mpmc_shm_ticket ticket;
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): C11 Annex-K `_s` variants are unavailable on Linux and macOS
    memset(&ticket, 0, sizeof(ticket));
    CHECK_STATUS(mpmc_shm_try_reserve(ch, &buffer, &capacity, &ticket),
                 MPMC_SHM_OK);
    CHECK_STATUS(mpmc_shm_cancel(ch, &ticket), MPMC_SHM_OK);
    CHECK(ticket.owner == NULL);
  }
  for (uint64_t i = 0; i < 4; ++i) {
    CHECK_STATUS(mpmc_shm_send(ch, &i, sizeof(i)), MPMC_SHM_OK);
  }
  for (uint64_t i = 0; i < 4; ++i) {
    mpmc_shm_message msg;
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): C11 Annex-K `_s` variants are unavailable on Linux and macOS
    memset(&msg, 0, sizeof(msg));
    CHECK_STATUS(mpmc_shm_try_recv(ch, &msg), MPMC_SHM_OK);
    CHECK_STATUS(mpmc_shm_release(ch, &msg), MPMC_SHM_OK);
  }

  mpmc_shm_close(ch);
  cleanup_name(name);
}

static void test_invalid_tokens(void) {
  char name[64];
  mpmc_test_name(name, sizeof(name), "shm-api", "tokens");
  mpmc_shm_config cfg = mpmc_test_config((mpmc_test_geometry){4, 16});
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

  {
    void *buffer = NULL;
    uint64_t capacity = 0;
    mpmc_shm_ticket ticket;
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): C11 Annex-K `_s` variants are unavailable on Linux and macOS
    memset(&ticket, 0, sizeof(ticket));
    CHECK_STATUS(mpmc_shm_try_reserve(ch1, &buffer, &capacity, &ticket),
                 MPMC_SHM_OK);
    mpmc_shm_ticket original = ticket;
    CHECK_STATUS(mpmc_shm_publish(ch2, &ticket, 0), MPMC_SHM_INVALID);
    CHECK(ticket.owner == original.owner && ticket.slot == original.slot);
    ticket.slot = 4; /* out of range for four slots */
    CHECK_STATUS(mpmc_shm_publish(ch1, &ticket, 0), MPMC_SHM_INVALID);
    CHECK(ticket.owner == ch1);
    CHECK(ticket.slot == 4);
    ticket = original;
    CHECK_STATUS(mpmc_shm_publish(ch1, &ticket, 0), MPMC_SHM_OK);
  }
  {
    mpmc_shm_message msg;
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): C11 Annex-K `_s` variants are unavailable on Linux and macOS
    memset(&msg, 0, sizeof(msg));
    CHECK_STATUS(mpmc_shm_try_recv(ch2, &msg), MPMC_SHM_OK);
    mpmc_shm_message original = msg;
    CHECK_STATUS(mpmc_shm_release(ch1, &msg), MPMC_SHM_INVALID);
    CHECK(msg.owner == original.owner);
    CHECK_STATUS(mpmc_shm_release(ch2, &msg), MPMC_SHM_OK);
    CHECK(msg.owner == NULL);
    CHECK(msg.data == NULL);
  }

  CHECK_STATUS(mpmc_shm_send(NULL, "x", 1), MPMC_SHM_INVALID);
  CHECK_STATUS(mpmc_shm_try_reserve(NULL, NULL, NULL, NULL), MPMC_SHM_INVALID);
  CHECK_STATUS(mpmc_shm_publish(NULL, NULL, 0), MPMC_SHM_INVALID);
  CHECK_STATUS(mpmc_shm_cancel(NULL, NULL), MPMC_SHM_INVALID);
  CHECK_STATUS(mpmc_shm_try_recv(NULL, NULL), MPMC_SHM_INVALID);
  CHECK_STATUS(mpmc_shm_release(NULL, NULL), MPMC_SHM_INVALID);
  CHECK_STATUS(mpmc_shm_send(ch1, NULL, 1), MPMC_SHM_INVALID);

  mpmc_shm_close(ch2);
  mpmc_shm_close(ch1);
  cleanup_name(name);
}

static void test_wraparound(void) {
  char name[64];
  mpmc_test_name(name, sizeof(name), "shm-api", "wrap");
  mpmc_shm_config cfg = mpmc_test_config((mpmc_test_geometry){8, 16});
  mpmc_shm_status err = MPMC_SHM_OK;
  mpmc_shm *ch = mpmc_shm_connect(name, &cfg, &err);
  CHECK(ch != NULL);
  if (ch == NULL) {
    return;
  }
  for (uint64_t round = 0; round < 500; ++round) {
    for (uint64_t i = 0; i < 8; ++i) {
      uint64_t value = round * 8 + i;
      CHECK_STATUS(mpmc_shm_send(ch, &value, sizeof(value)), MPMC_SHM_OK);
    }
    CHECK_STATUS(mpmc_shm_send(ch, &(uint64_t){0}, sizeof(uint64_t)),
                 MPMC_SHM_NO_BUFFER);
    for (uint64_t i = 0; i < 8; ++i) {
      mpmc_shm_message msg;
      // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): C11 Annex-K `_s` variants are unavailable on Linux and macOS
      memset(&msg, 0, sizeof(msg));
      CHECK_STATUS(mpmc_shm_try_recv(ch, &msg), MPMC_SHM_OK);
      uint64_t value = 0;
      // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): C11 Annex-K `_s` variants are unavailable on Linux and macOS
      memcpy(&value, msg.data, sizeof(value));
      CHECK(value == round * 8 + i);
      CHECK_STATUS(mpmc_shm_release(ch, &msg), MPMC_SHM_OK);
    }
    CHECK_STATUS(mpmc_shm_try_recv(ch, NULL), MPMC_SHM_INVALID);
  }
  mpmc_shm_close(ch);
  cleanup_name(name);
}

static void test_config_mismatch(void) {
  char name[64];
  mpmc_test_name(name, sizeof(name), "shm-api", "mismatch");
  mpmc_shm_status err = MPMC_SHM_OK;
  mpmc_shm_config cfg4 = mpmc_test_config((mpmc_test_geometry){4, 64});
  mpmc_shm_config cfg8 = mpmc_test_config((mpmc_test_geometry){8, 64});
  mpmc_shm_config cfg128 = mpmc_test_config((mpmc_test_geometry){4, 128});
  mpmc_shm *ch1 = mpmc_shm_connect(name, &cfg4, &err);
  CHECK(ch1 != NULL);
  if (ch1 == NULL) {
    return;
  }
  CHECK(mpmc_shm_connect(name, &cfg8, &err) == NULL);
  CHECK(err == MPMC_SHM_MISMATCH);
  CHECK(mpmc_shm_connect(name, &cfg128, &err) == NULL);
  CHECK(err == MPMC_SHM_MISMATCH);
  mpmc_shm *ch2 = mpmc_shm_connect(name, &cfg4, &err);
  CHECK(ch2 != NULL);
  if (ch2 != NULL) {
    CHECK(mpmc_shm_capacity(ch2) == 4);
    CHECK(mpmc_shm_slot_size(ch2) == 64);
    CHECK_STATUS(mpmc_shm_send(ch1, "ok", 2), MPMC_SHM_OK);
    mpmc_shm_message msg;
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): C11 Annex-K `_s` variants are unavailable on Linux and macOS
    memset(&msg, 0, sizeof(msg));
    CHECK_STATUS(mpmc_shm_try_recv(ch2, &msg), MPMC_SHM_OK);
    CHECK(msg.len == 2 && memcmp(msg.data, "ok", 2) == 0);
    CHECK_STATUS(mpmc_shm_release(ch2, &msg), MPMC_SHM_OK);
    mpmc_shm_close(ch2);
  }
  mpmc_shm_close(ch1);
  CHECK_STATUS(mpmc_shm_remove(name, &err), MPMC_SHM_NOT_FOUND);

  /* With no live holders, a different config creates a fresh channel. */
  mpmc_shm *ch3 = mpmc_shm_connect(name, &cfg8, &err);
  CHECK(ch3 != NULL);
  if (ch3 != NULL) {
    CHECK(mpmc_shm_capacity(ch3) == 8);
    mpmc_shm_close(ch3);
  }
  cleanup_name(name);
}

static void test_two_handles_and_remove_drain(void) {
  char name[64];
  mpmc_test_name(name, sizeof(name), "shm-api", "drain");
  mpmc_shm_config cfg = mpmc_test_config((mpmc_test_geometry){8, 64});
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

  void *late_buffer = NULL;
  uint64_t late_capacity = 0;
  mpmc_shm_ticket late_ticket;
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): C11 Annex-K `_s` variants are unavailable on Linux and macOS
  memset(&late_ticket, 0, sizeof(late_ticket));

  for (uint64_t i = 0; i < 3; ++i) {
    CHECK_STATUS(mpmc_shm_send(ch1, &i, sizeof(i)), MPMC_SHM_OK);
  }
  CHECK_STATUS(
      mpmc_shm_try_reserve(ch1, &late_buffer, &late_capacity, &late_ticket),
      MPMC_SHM_OK);
  CHECK(late_buffer != NULL && late_capacity == 64);
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): C11 Annex-K `_s` variants are unavailable on Linux and macOS
  memcpy(late_buffer, "late", 4);
  CHECK_STATUS(mpmc_shm_remove(name, &err), MPMC_SHM_OK);
  CHECK(err == MPMC_SHM_OK);
  CHECK_STATUS(mpmc_shm_send(ch1, &(uint64_t){9}, sizeof(uint64_t)),
               MPMC_SHM_REMOVED);
  {
    void *buffer = NULL;
    uint64_t capacity = 0;
    mpmc_shm_ticket ticket;
    CHECK_STATUS(mpmc_shm_try_reserve(ch1, &buffer, &capacity, &ticket),
                 MPMC_SHM_REMOVED);
  }
  for (uint64_t i = 0; i < 3; ++i) {
    mpmc_shm_message msg;
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): C11 Annex-K `_s` variants are unavailable on Linux and macOS
    memset(&msg, 0, sizeof(msg));
    CHECK_STATUS(mpmc_shm_try_recv(ch2, &msg), MPMC_SHM_OK);
    uint64_t value = 99;
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): C11 Annex-K `_s` variants are unavailable on Linux and macOS
    memcpy(&value, msg.data, sizeof(value));
    CHECK(value == i);
    CHECK_STATUS(mpmc_shm_release(ch2, &msg), MPMC_SHM_OK);
  }
  {
    mpmc_shm_message msg;
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): C11 Annex-K `_s` variants are unavailable on Linux and macOS
    memset(&msg, 0, sizeof(msg));
    /* Empty plus retirement is a nonterminal observation: a reservation
     * admitted before removal may still publish. */
    CHECK_STATUS(mpmc_shm_try_recv(ch2, &msg), MPMC_SHM_REMOVED);
  }
  CHECK_STATUS(mpmc_shm_publish(ch1, &late_ticket, 4), MPMC_SHM_OK);
  {
    mpmc_shm_message msg;
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): C11 Annex-K `_s` variants are unavailable on Linux and macOS
    memset(&msg, 0, sizeof(msg));
    CHECK_STATUS(mpmc_shm_try_recv(ch2, &msg), MPMC_SHM_OK);
    CHECK(msg.len == 4 && memcmp(msg.data, "late", 4) == 0);
    CHECK_STATUS(mpmc_shm_release(ch2, &msg), MPMC_SHM_OK);
  }
  {
    mpmc_shm_message msg;
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): C11 Annex-K `_s` variants are unavailable on Linux and macOS
    memset(&msg, 0, sizeof(msg));
    CHECK_STATUS(mpmc_shm_try_recv(ch2, &msg), MPMC_SHM_REMOVED);
    CHECK_STATUS(mpmc_shm_try_recv(ch2, &msg), MPMC_SHM_REMOVED);
  }

  mpmc_shm_close(ch2);
  mpmc_shm_close(ch1);
  CHECK_STATUS(mpmc_shm_remove(name, &err), MPMC_SHM_NOT_FOUND);
}

static void test_min_geometry(void) {
  char name[64];
  mpmc_test_name(name, sizeof(name), "shm-api", "min");
  mpmc_shm_config cfg = mpmc_test_config((mpmc_test_geometry){2, 1});
  mpmc_shm_status err = MPMC_SHM_OK;
  mpmc_shm *ch = mpmc_shm_connect(name, &cfg, &err);
  CHECK(ch != NULL);
  if (ch == NULL) {
    return;
  }
  CHECK(mpmc_shm_capacity(ch) == 2);
  CHECK(mpmc_shm_slot_size(ch) == 1);
  CHECK_STATUS(mpmc_shm_send(ch, "a", 1), MPMC_SHM_OK);
  CHECK_STATUS(mpmc_shm_send(ch, NULL, 0), MPMC_SHM_OK);
  CHECK_STATUS(mpmc_shm_send(ch, "b", 1), MPMC_SHM_NO_BUFFER);
  {
    mpmc_shm_message msg;
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): C11 Annex-K `_s` variants are unavailable on Linux and macOS
    memset(&msg, 0, sizeof(msg));
    CHECK_STATUS(mpmc_shm_try_recv(ch, &msg), MPMC_SHM_OK);
    CHECK(msg.len == 1 && msg.data[0] == 'a');
    CHECK_STATUS(mpmc_shm_release(ch, &msg), MPMC_SHM_OK);
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): C11 Annex-K `_s` variants are unavailable on Linux and macOS
    memset(&msg, 0, sizeof(msg));
    CHECK_STATUS(mpmc_shm_try_recv(ch, &msg), MPMC_SHM_OK);
    CHECK(msg.len == 0 && msg.data != NULL);
    CHECK_STATUS(mpmc_shm_release(ch, &msg), MPMC_SHM_OK);
  }
  CHECK_STATUS(mpmc_shm_send(ch, "c", 2), MPMC_SHM_TOO_LARGE);
  mpmc_shm_close(ch);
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
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): C11 Annex-K `_s` variants are unavailable on Linux and macOS
    (void)fprintf(stderr, "%d shm API failure(s)\n", failures);
    return 1;
  }
  puts("shm_api: ok");
  return 0;
}
