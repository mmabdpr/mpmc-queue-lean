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
#ifndef MPMC_H
#define MPMC_H

/*
 * Bounded MPMC queue of 64-bit words.
 *
 *   mpmc_queue *q = mpmc_create(4096);
 *   mpmc_push(q, 42);
 *   uint64_t value;
 *   if (mpmc_pop(q, &value)) { ... }
 *   mpmc_destroy(q);
 *
 * Capacity is a power of two in [2, 2^24]. push/pop never block, allocate, or
 * take a lock. They are not wait-free; the design is lock-free and no liveness
 * theorem is claimed. See docs/design/proof.md.
 *
 * Preconditions:
 *  - mpmc_create returns NULL for an invalid capacity, allocation failure, or
 *    missing lock-free 16-byte atomics.
 *  - A handle must outlive every operation.
 *  - mpmc_destroy requires quiescence: no thread may be inside push/pop, and
 *    no later operation may use the handle. C++ move assignment has the same
 *    quiescence requirement and destroys the destination's old queue.
 *  - Publish a newly created handle to other threads with a happens-before
 *    edge; do not share a partially initialized one.
 *
 * Bazel consumers link the compiled library and receive MPMC_LINKED. Direct
 * header-only x86-64 users need the CX16 target flag (-mcx16). The
 * implementation below is private: do not depend on its layout or symbols.
 *
 * C++ users get mpmc::queue from this header.
 */

/* This section is the C11-compatible public API.  The installed C consumer
 * compiles it as C and the header profile compiles the same tokens as C++, so
 * the C++-only spellings that the modernize checks suggest cannot be used
 * here: `using`, trailing return types, `nullptr`, and the C++ standard
 * header spellings would break the C11 parse.  Each site carries a line-local
 * NOLINT naming the rewrite it must not take. */
#ifndef __cplusplus
#include <stdbool.h>
#endif
// NOLINTNEXTLINE(modernize-deprecated-headers, hicpp-deprecated-headers): <cstddef> cannot parse as C11
#include <stddef.h>
// NOLINTNEXTLINE(modernize-deprecated-headers, hicpp-deprecated-headers): <cstdint> cannot parse as C11
#include <stdint.h>

#ifdef __cplusplus
#include <cstdint>
#include <stdexcept>
#endif

// NOLINTNEXTLINE(modernize-use-using): `using` cannot parse as C11
typedef struct mpmc_queue mpmc_queue;

/* -------------------------------------------------------------------------
 * Implementation (private)
 * ---------------------------------------------------------------------- */

#include "mpmc/detail/impl.h"

#if defined(MPMC_LINKED)

/*
 * Linked mode: Bazel consumers use the compiled library, which is built with
 * the required 16-byte atomic target flags.  The declarations still carry C
 * linkage so the same header works from C and C++.
 */
#ifdef __cplusplus
extern "C" {
#endif

/* Creates a queue, or returns NULL on invalid capacity/allocation/atomics. */
// NOLINTNEXTLINE(modernize-use-trailing-return-type): C11 declaration
mpmc_queue *mpmc_create(uint64_t capacity);
/* Frees a queue. Requires quiescence; NULL is a no-op. */
void mpmc_destroy(mpmc_queue *queue);
/* Publishes one value; false when full or unusable. */
// NOLINTNEXTLINE(modernize-use-trailing-return-type): C11 declaration
bool mpmc_push(mpmc_queue *queue, uint64_t value);
/* Pops the oldest value; false when empty or value is NULL. */
// NOLINTNEXTLINE(modernize-use-trailing-return-type): C11 declaration
bool mpmc_pop(mpmc_queue *queue, uint64_t *value);

#ifdef __cplusplus
}
#endif

#else

/* Creates a queue, or returns NULL on invalid capacity/allocation/atomics. */
// NOLINTNEXTLINE(modernize-use-trailing-return-type): C11 declaration
static inline mpmc_queue *mpmc_create(uint64_t capacity) {
  if (capacity < 2 || capacity > MPMC_MAX_CAPACITY ||
      (capacity & (capacity - 1)) != 0) {
    // NOLINTNEXTLINE(modernize-use-nullptr, hicpp-use-nullptr): NULL is the C11 spelling
    return NULL;
  }
  const mpmc_new_geometry geometry = {
      capacity, (UINT64_C(1) << MPMC_LIMIT_SHIFT) - capacity};
  return mpmc_new(geometry);
}

/* Frees a queue. Requires quiescence; NULL is a no-op. */
static inline void mpmc_destroy(mpmc_queue *queue) { mpmc_free(queue); }

/* Publishes one value; false when full or unusable. */
// NOLINTNEXTLINE(modernize-use-trailing-return-type): C11 declaration
static inline bool mpmc_push(mpmc_queue *queue, uint64_t value) {
  if (mpmc_valid(queue) == 0) {
    return false;
  }
  uint64_t sequence = 0;
  return mpmc_kernel_push(queue, queue->capacity, queue->mask, queue->limit,
                          value, &sequence) == 0;
}

/* Pops the oldest value; false when empty or value is NULL. */
// NOLINTNEXTLINE(modernize-use-trailing-return-type): C11 declaration
static inline bool mpmc_pop(mpmc_queue *queue, uint64_t *value) {
  // NOLINTNEXTLINE(modernize-use-nullptr, hicpp-use-nullptr): NULL is the C11 spelling
  if (mpmc_valid(queue) == 0 || value == NULL) {
    return false;
  }
  uint64_t out = 0;
  uint64_t sequence = 0;
  if (mpmc_kernel_pop(queue, queue->capacity, queue->mask, queue->limit, &out,
                      &sequence) != 0) {
    return false;
  }
  *value = out;
  return true;
}

#endif /* MPMC_LINKED */

/* -------------------------------------------------------------------------
 * C++ RAII wrapper
 * ---------------------------------------------------------------------- */

#ifdef __cplusplus
namespace mpmc {

class queue {
public:
  explicit queue(std::uint64_t capacity)
      : q_(mpmc_create(capacity)), capacity_(q_ != nullptr ? q_->capacity : 0),
        mask_(q_ != nullptr ? q_->mask : 0),
        limit_(q_ != nullptr ? q_->limit : 0) {
    if (q_ == nullptr) {
      if (capacity < 2 || capacity > MPMC_MAX_CAPACITY ||
          (capacity & (capacity - 1)) != 0) {
        throw std::invalid_argument(
            "mpmc: capacity must be a power of two in [2, 2^24]");
      }
      throw std::runtime_error("mpmc: queue creation failed");
    }
  }

  ~queue() { mpmc_destroy(q_); }

  queue(const queue &) = delete;
  auto operator=(const queue &) -> queue & = delete;

  queue(queue &&other) noexcept
      : q_(other.q_), capacity_(other.capacity_), mask_(other.mask_),
        limit_(other.limit_) {
    other.q_ = nullptr;
    other.capacity_ = 0;
    other.mask_ = 0;
    other.limit_ = 0;
  }

  auto operator=(queue &&other) noexcept -> queue & {
    if (this != &other) {
      mpmc_destroy(q_);
      q_ = other.q_;
      capacity_ = other.capacity_;
      mask_ = other.mask_;
      limit_ = other.limit_;
      other.q_ = nullptr;
      other.capacity_ = 0;
      other.mask_ = 0;
      other.limit_ = 0;
    }
    return *this;
  }

  auto push(std::uint64_t value) noexcept -> bool {
    if (q_ == nullptr) {
      return false;
    }
#if defined(MPMC_LINKED)
    return mpmc_push(q_, value);
#else
    std::uint64_t sequence = 0;
    return mpmc_kernel_push(q_, capacity_, mask_, limit_, value, &sequence) ==
           0;
#endif
  }

  auto pop(std::uint64_t &value) noexcept -> bool {
    if (q_ == nullptr) {
      return false;
    }
#if defined(MPMC_LINKED)
    return mpmc_pop(q_, &value);
#else
    std::uint64_t out = 0;
    std::uint64_t sequence = 0;
    if (mpmc_kernel_pop(q_, capacity_, mask_, limit_, &out, &sequence) != 0) {
      return false;
    }
    value = out;
    return true;
#endif
  }

private:
  mpmc_queue *q_;
  std::uint64_t capacity_;
  std::uint64_t mask_;
  std::uint64_t limit_;
};

} // namespace mpmc
#endif

#endif /* MPMC_H */
