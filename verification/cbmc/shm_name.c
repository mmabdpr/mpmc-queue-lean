/*
 * Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
 * SPDX-License-Identifier: CPAL-1.0
 */
/*
 * Source-level CBMC harness for the production public-channel-name
 * validator.  The harness buffer is 202 bytes: the validator reads at most
 * name[0..200] and requires a terminating NUL for an accepted name.
 */
#include "mpmc/shm.h"
#include "shm_test_hooks.h"

#include <assert.h>
#include <stdint.h>
#include <string.h>

int main(void) {
  assert(mpmc_shm_test_validate_name("a") == MPMC_SHM_OK);
  assert(mpmc_shm_test_validate_name("a/b") == MPMC_SHM_INVALID_NAME);
  assert(mpmc_shm_test_validate_name("..") == MPMC_SHM_INVALID_NAME);
  assert(mpmc_shm_test_validate_name(NULL) == MPMC_SHM_INVALID_NAME);
  assert(mpmc_shm_test_validate_name("") == MPMC_SHM_INVALID_NAME);
  {
    char name200[201];
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): C11 Annex-K `_s` variants are unavailable on Linux and macOS
    memset(name200, 'a', 200);
    name200[200] = '\0';
    assert(mpmc_shm_test_validate_name(name200) == MPMC_SHM_OK);
    char name201[202];
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): C11 Annex-K `_s` variants are unavailable on Linux and macOS
    memset(name201, 'a', 201);
    name201[201] = '\0';
    assert(mpmc_shm_test_validate_name(name201) == MPMC_SHM_INVALID_NAME);
  }

  char name[202];
  name[201] = '\0';
  mpmc_shm_status status = mpmc_shm_test_validate_name(name);
  if (status != MPMC_SHM_OK) {
    assert(status == MPMC_SHM_INVALID_NAME);
    return 0;
  }

  uint64_t len = 0;
  // NOLINTNEXTLINE(clang-analyzer-core.UndefinedBinaryOperatorResult): CBMC.
  while (len <= MPMC_SHM_NAME_MAX && name[len] != '\0') {
    assert(name[len] != '/');
    ++len;
  }
  assert(len >= 1 && len <= MPMC_SHM_NAME_MAX);
  assert(!(len == 1 && name[0] == '.'));
  assert(!(len == 2 && name[0] == '.' && name[1] == '.'));
  return 0;
}
