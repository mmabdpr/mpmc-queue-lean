/*
 * Copyright (c) 2026 Mohammad Mahdi Abdollahpour.
 * SPDX-License-Identifier: CPAL-1.0
 */
#include "mpmc/detail/impl.h"
#include "mpmc/shm.h"
#include "shm_test_hooks.h"

#include <assert.h>
#include <stdint.h>

static void check_fixed_layout(void) {
  mpmc_shm_test_layout witness;
  assert(mpmc_shm_test_compute_layout(2, 1, &witness) == MPMC_SHM_OK);
  assert(witness.slot_stride == 128U);
  assert(witness.data_off == 65536U);
  assert(witness.dataq_off == 67840U);
  assert(witness.freeq_off == 70528U);
  assert(witness.total_bytes == 71168U);
  assert(mpmc_shm_test_compute_layout(3, 1, &witness) ==
         MPMC_SHM_INVALID_CONFIG);
}

struct layout_input {
  uint64_t slots;
  uint64_t slot_size;
};

static void check_slot_layout(const struct layout_input *input,
                              const mpmc_shm_test_layout *out) {
  assert(input->slots >= 2 && input->slots <= MPMC_SHM_MAX_SLOTS);
  assert((input->slots & (input->slots - 1)) == 0);
  assert(input->slot_size >= 1 && input->slot_size <= MPMC_SHM_MAX_SLOT_SIZE);
  assert(out->slots == input->slots);
  assert(out->slot_size == input->slot_size);
  assert(out->slot_stride >= input->slot_size);
  assert(out->slot_stride % 128U == 0);
  assert(out->slot_stride == ((input->slot_size + 127U) / 128U) * 128U);
  assert(out->data_off == 65536U);
  assert(out->data_off % 128U == 0);
  assert(out->dataq_off > out->data_off);
  assert(out->dataq_off % 128U == 0);
  assert(out->data_off + input->slots * out->slot_stride + 2048U <=
         out->dataq_off);
  assert(out->dataq_off ==
         ((out->data_off + input->slots * out->slot_stride + 127U) / 128U) *
                 128U +

             2048U);
  assert(out->dataq_bytes == (uint64_t)MPMC_HEADER_BYTES +
                                 input->slots * (uint64_t)MPMC_SLOT_BYTES);
}

static void check_queue_layout(const mpmc_shm_test_layout *out) {
  assert(out->freeq_bytes == out->dataq_bytes);
  assert(out->freeq_off > out->dataq_off + out->dataq_bytes);
  assert(out->freeq_off % 128U == 0);
  assert(out->dataq_off + out->dataq_bytes + 2048U <= out->freeq_off);
  assert(out->freeq_off ==
         ((out->dataq_off + out->dataq_bytes + 127U) / 128U) * 128U + 2048U);
  assert(out->total_bytes == out->freeq_off + out->freeq_bytes);
  assert(out->dataq_off + out->dataq_bytes <= out->freeq_off);
  assert(out->freeq_off + out->freeq_bytes <= out->total_bytes);
  assert(out->total_bytes <= MPMC_SHM_MAX_BYTES);
  assert(out->total_bytes <= (uint64_t)INT64_MAX);
  assert(out->total_bytes <= (uint64_t)SIZE_MAX);
}

/*
 * Source-level obligation for the production layout arithmetic.  CBMC
 * explores the full 64-bit slots/slot_size input space; there is no loop in
 * the function, so this is not an unwinding-bounded harness.
 */
int main(void) {
  check_fixed_layout();

  // NOLINTNEXTLINE(cppcoreguidelines-init-variables): CBMC input model; an initializer would remove the explored input space
  uint64_t slots;
  // NOLINTNEXTLINE(cppcoreguidelines-init-variables): CBMC input model; an initializer would remove the explored input space
  uint64_t slot_size;
  mpmc_shm_test_layout out;
  // NOLINTNEXTLINE(clang-analyzer-core.CallAndMessage): CBMC input model.
  mpmc_shm_status status = mpmc_shm_test_compute_layout(slots, slot_size, &out);
  if (status != MPMC_SHM_OK) {
    assert(status == MPMC_SHM_INVALID_CONFIG);
    return 0;
  }

  const struct layout_input input = {slots, slot_size};
  check_slot_layout(&input, &out);
  check_queue_layout(&out);
  return 0;
}
