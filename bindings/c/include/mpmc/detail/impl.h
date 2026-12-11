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
#ifndef MPMC_DETAIL_IMPL_H
#define MPMC_DETAIL_IMPL_H

/*
 * Implementation details of mpmc.
 *
 * This header is included by the public `mpmc.h` and by the C ABI
 * translation unit.  It is not part of the public interface: the layout,
 * the atomic helpers, and the generated kernel are version-locked to the
 * installed library.
 *
 * Atomics use the GCC/Clang `__atomic` builtins rather than C11 `_Atomic`
 * so the same definitions compile as C11 and C++17.  The builtins lower to
 * the same instructions as std::atomic on the supported compilers.  The
 * shared-memory translation unit selects a separate audited inline backend
 * by defining `MPMC_SHM_ATOMICS` before including this header; see
 * `detail/atomics.h`.
 */

#include <assert.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <iterator>
#else
#include <stdlib.h>
#include <string.h>
#endif

#ifndef __cplusplus
#include <stdatomic.h> /* __ATOMIC_* constants */
#endif

/* This header is the shared C/C++ implementation surface.  It must remain a
 * valid C11 translation unit, so C++-only spellings (`auto`, `nullptr`,
 * trailing return types, `using`) and std::array are not applicable.  The
 * ABI constants stay macros because the same tokens are used in the C ABI
 * translation unit and may be consumed by the preprocessor.  Each site
 * carries a line-local NOLINT naming the rewrite it must not take. */

// NOLINTNEXTLINE(modernize-macro-to-enum): public C ABI/preprocessor constant
#define MPMC_MAGIC UINT64_C(0x4d504d434c45414e) /* "MPMCLEAN" */
/* Layout/ABI version, independent of the release version. */
// NOLINTNEXTLINE(modernize-macro-to-enum, cppcoreguidelines-macro-to-enum, cppcoreguidelines-macro-usage): public C ABI/preprocessor constant
#define MPMC_VERSION 1U
// NOLINTNEXTLINE(modernize-macro-to-enum, cppcoreguidelines-macro-to-enum, cppcoreguidelines-macro-usage): public C ABI/preprocessor constant
#define MPMC_ABI_TAG 1U
// NOLINTNEXTLINE(modernize-macro-to-enum, cppcoreguidelines-macro-to-enum, cppcoreguidelines-macro-usage): public C ABI/preprocessor constant
#define MPMC_HEADER_BYTES 384U
// NOLINTNEXTLINE(modernize-macro-to-enum, cppcoreguidelines-macro-to-enum, cppcoreguidelines-macro-usage): public C ABI/preprocessor constant
#define MPMC_SLOT_BYTES 128U

/* Largest accepted capacity (2^24 slots, 2 GiB of slot storage).  A test
 * translation unit may define MPMC_TEST_MAX_CAPACITY to make the size_t
 * overflow guard in mpmc_queue_bytes reachable on a 64-bit host; production
 * builds leave it undefined. */
#if defined(MPMC_TEST_MAX_CAPACITY)
#define MPMC_MAX_CAPACITY MPMC_TEST_MAX_CAPACITY
#else
#define MPMC_MAX_CAPACITY (UINT64_C(1) << 24U)
#endif

/* The publication limit is 2^63 - capacity, keeping the wraparound
 * arithmetic representable in the signed half of the sequence. */
// NOLINTNEXTLINE(modernize-macro-to-enum, cppcoreguidelines-macro-to-enum, cppcoreguidelines-macro-usage): the shift count keeps its unsigned type; a C enum constant is int and reintroduces signed bitwise operands
#define MPMC_LIMIT_SHIFT 63U

/* Status codes returned by the generated kernel.  The public API maps
 * these to a single boolean; the differential tests inspect them. */
// Shared kernel ABI status width; `using` cannot parse as C11.
// NOLINTNEXTLINE(performance-enum-size, modernize-use-using)
typedef enum mpmc_kernel_status {
  MPMC_KERNEL_OK = 0,
  MPMC_KERNEL_FULL = 1,
  MPMC_KERNEL_EMPTY = 2,
  MPMC_KERNEL_EXHAUSTED = 3
} mpmc_kernel_status;

#if defined(__cplusplus)
// NOLINTNEXTLINE(cppcoreguidelines-macro-usage): shared C header macro; C11 has no constexpr function
#define MPMC_ALIGNAS(n) alignas(n)
// NOLINTNEXTLINE(cppcoreguidelines-macro-usage): shared C header macro; C11 has no constexpr function
#define MPMC_ALIGNOF(T) alignof(T)
// NOLINTNEXTLINE(cppcoreguidelines-macro-usage): shared C header macro; C11 has no constexpr function
#define MPMC_ALIGNED_ALLOC(alignment, size)                                    \
  std::aligned_alloc((alignment), (size))
// NOLINTNEXTLINE(cppcoreguidelines-macro-usage): shared C header macro; C11 has no constexpr function
#define MPMC_MEMSET(ptr, value, size) std::memset((ptr), (value), (size))
// NOLINTNEXTLINE(cppcoreguidelines-macro-usage): shared C header macro; C11 has no constexpr function
#define MPMC_FREE(ptr) std::free(ptr)
#else
#define MPMC_ALIGNAS(n) _Alignas(n)
#define MPMC_ALIGNOF(T) _Alignof(T)
/* Test-only allocator seams let a test translation unit observe allocation
 * failure and reject a misaligned block without changing production builds. */
#if defined(MPMC_TEST_ALIGNED_ALLOC)
// NOLINTNEXTLINE(cppcoreguidelines-macro-usage): test-only allocator seam
#define MPMC_ALIGNED_ALLOC(alignment, size)                                    \
  MPMC_TEST_ALIGNED_ALLOC((alignment), (size))
#else
// NOLINTNEXTLINE(cppcoreguidelines-macro-usage): shared C header macro; C11 has no constexpr function
#define MPMC_ALIGNED_ALLOC(alignment, size) aligned_alloc((alignment), (size))
#endif
#define MPMC_MEMSET(ptr, value, size) memset((ptr), (value), (size))
#if defined(MPMC_TEST_FREE)
// NOLINTNEXTLINE(cppcoreguidelines-macro-usage): test-only deallocator seam
#define MPMC_FREE(ptr) MPMC_TEST_FREE(ptr)
#else
#define MPMC_FREE(ptr) free(ptr)
#endif
#endif

/*
 * One cell is the atomic publication unit.  The marker is
 * (position << 1) | ready; the payload is the user word.  The whole
 * 16-byte object is published by one compare-exchange, so a reader can
 * never observe a marker without its payload or vice versa.
 */
// NOLINTNEXTLINE(modernize-use-using): `using` cannot parse as C11
typedef struct mpmc_cell {
  MPMC_ALIGNAS(2U * sizeof(uint64_t)) uint64_t marker;
  uint64_t payload;
} mpmc_cell;

static_assert(sizeof(mpmc_cell) == 2U * sizeof(uint64_t),
              "cell must be two words");
static_assert(MPMC_ALIGNOF(mpmc_cell) == 2U * sizeof(uint64_t),
              "cell must be two-word aligned");

/*
 * One 128-byte slot.  The atomic cell occupies the first 16 bytes; the rest
 * is padding so adjacent slots never share a cache line.  Indexing the slots
 * array therefore advances by 128 bytes, not by sizeof(mpmc_cell).
 */
// NOLINTNEXTLINE(modernize-use-using): `using` cannot parse as C11
typedef struct mpmc_slot {
  MPMC_ALIGNAS(MPMC_SLOT_BYTES) mpmc_cell value;
  // NOLINTNEXTLINE(modernize-avoid-c-arrays, hicpp-avoid-c-arrays, cppcoreguidelines-avoid-c-arrays): fixed 128-byte ABI slot layout
  uint8_t pad[MPMC_SLOT_BYTES - sizeof(mpmc_cell)];
} mpmc_slot;

static_assert(sizeof(mpmc_slot) == MPMC_SLOT_BYTES, "slot must be 128 bytes");
static_assert(MPMC_ALIGNOF(mpmc_slot) == MPMC_SLOT_BYTES,
              "slot must be 128-byte aligned");

/*
 * Hand-written atomic hooks selected by `atomics.h`: the in-process
 * `__atomic` wrappers, or the audited inline IPC backend.  The generated
 * kernel calls only these four hooks.
 */
#include "atomics.h" // IWYU pragma: export

// NOLINTNEXTLINE(modernize-use-using): `using` cannot parse as C11
typedef struct mpmc_queue mpmc_queue;

struct mpmc_queue {
  uint64_t magic;        /* +0   */
  uint32_t version;      /* +8   */
  uint32_t cell_bytes;   /* +12  */
  uint64_t capacity;     /* +16  */
  uint64_t mask;         /* +24  */
  uint64_t limit;        /* +32  */
  uint64_t slot_bytes;   /* +40  */
  uint64_t header_bytes; /* +48  */
  uint64_t abi_tag;      /* +56  */
  // NOLINTNEXTLINE(modernize-avoid-c-arrays, hicpp-avoid-c-arrays, cppcoreguidelines-avoid-c-arrays): fixed ABI padding member
  uint8_t pad0[MPMC_SLOT_BYTES / 2U]; /* +64  */

  uint64_t write_index; /* +128 */
  // NOLINTNEXTLINE(modernize-avoid-c-arrays, hicpp-avoid-c-arrays, cppcoreguidelines-avoid-c-arrays): fixed ABI padding member
  uint8_t pad1[MPMC_SLOT_BYTES - sizeof(uint64_t)]; /* +136 */

  uint64_t read_index; /* +256 */
  // NOLINTNEXTLINE(modernize-avoid-c-arrays, hicpp-avoid-c-arrays, cppcoreguidelines-avoid-c-arrays): fixed ABI padding member
  uint8_t pad2[MPMC_SLOT_BYTES - sizeof(uint64_t)]; /* +264 */

  /*
   * The slot array follows this header at offset MPMC_HEADER_BYTES.  It is
   * not declared as a flexible array member so that this header compiles
   * cleanly as C++ as well as C; use mpmc_slots() to reach it.
   */
};

static_assert(offsetof(struct mpmc_queue, write_index) == MPMC_SLOT_BYTES,
              "write index must start a cache line");
static_assert(offsetof(struct mpmc_queue, read_index) == 2U * sizeof(mpmc_slot),
              "read index must start a cache line");
static_assert(sizeof(struct mpmc_queue) == MPMC_HEADER_BYTES,
              "header size must be exact");
static_assert(MPMC_HEADER_BYTES % MPMC_SLOT_BYTES == 0,
              "slot array must start on a slot boundary");

#if defined(__cplusplus)
/*
 * C++17 index views over the slot array that follows the fixed 384-byte
 * header.  The shared header stays valid C11, so it cannot use std::span
 * (C++20) here.  Each view exposes bounds-free indexing without raw pointer
 * arithmetic: std::next advances the iterator exactly as `slots + index`
 * would, but the arithmetic stays inside the standard iterator facility.
 */
struct mpmc_slots_view {
  mpmc_slot *slots;
  auto operator[](uint64_t index) const -> mpmc_slot & {
    return *std::next(slots, static_cast<std::ptrdiff_t>(index));
  }
};

struct mpmc_slots_const_view {
  const mpmc_slot *slots;
  auto operator[](uint64_t index) const -> const mpmc_slot & {
    return *std::next(slots, static_cast<std::ptrdiff_t>(index));
  }
};

static inline auto mpmc_slots(mpmc_queue *queue) -> mpmc_slots_view {
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): object representation view of the C ABI buffer
  auto *bytes = reinterpret_cast<unsigned char *>(queue);
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): slots begin after the fixed C ABI header
  return {reinterpret_cast<mpmc_slot *>(std::next(bytes, MPMC_HEADER_BYTES))};
}

static inline auto
mpmc_slots_const(const mpmc_queue *queue) -> mpmc_slots_const_view {
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): object representation view of the C ABI buffer
  const auto *bytes = reinterpret_cast<const unsigned char *>(queue);
  const auto *slots =
      // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): slots begin after the fixed C ABI header
      reinterpret_cast<const mpmc_slot *>(std::next(bytes, MPMC_HEADER_BYTES));
  return {slots};
}
#else
// NOLINTNEXTLINE(modernize-use-trailing-return-type): C11 declaration
static inline mpmc_slot *mpmc_slots(mpmc_queue *queue) {
  // NOLINTNEXTLINE(google-readability-casting, cppcoreguidelines-pro-type-cstyle-cast): C11 has no static_cast
  return (mpmc_slot *)((uint8_t *)queue + MPMC_HEADER_BYTES);
}

// NOLINTNEXTLINE(modernize-use-trailing-return-type): C11 declaration
static inline const mpmc_slot *mpmc_slots_const(const mpmc_queue *queue) {
  // NOLINTNEXTLINE(google-readability-casting, cppcoreguidelines-pro-type-cstyle-cast): C11 has no static_cast
  return (const mpmc_slot *)((const uint8_t *)queue + MPMC_HEADER_BYTES);
}
#endif

/* A live queue handle.  The magic check rejects NULL and a handle whose
 * magic no longer matches; destroyed/stale handles are outside the lifetime
 * contract, so this is not a use-after-free protection. */
// NOLINTNEXTLINE(modernize-use-trailing-return-type): C11 declaration
static inline int mpmc_valid(const mpmc_queue *queue) {
  // NOLINTNEXTLINE(modernize-use-nullptr, hicpp-use-nullptr): NULL is the C11 spelling
  return (queue != NULL && queue->magic == MPMC_MAGIC &&
          queue->version == MPMC_VERSION && queue->abi_tag == MPMC_ABI_TAG)
             ? 1
             : 0;
}

/*
 * Number of bytes needed by an in-place queue with `capacity` slots,
 * including its 384-byte header.  Returns 0 for an invalid geometry or a
 * size that cannot be represented in size_t.
 */
// NOLINTNEXTLINE(modernize-use-trailing-return-type): C11 declaration
static inline size_t mpmc_queue_bytes(uint64_t capacity) {
  if (capacity < 2 || capacity > MPMC_MAX_CAPACITY ||
      (capacity & (capacity - 1)) != 0) {
    return 0;
  }
  if (capacity > (SIZE_MAX - MPMC_HEADER_BYTES) / MPMC_SLOT_BYTES) {
    return 0;
  }
  // NOLINTNEXTLINE(google-readability-casting, cppcoreguidelines-pro-type-cstyle-cast): C11 has no static_cast
  return (size_t)MPMC_HEADER_BYTES + (size_t)capacity * MPMC_SLOT_BYTES;
}

/*
 * Validated geometry for an in-place queue.  The fields are named so the
 * capacity and limit cannot be transposed at a call site; `mask` must equal
 * `capacity - 1` and is validated together with the other fields.
 */
// NOLINTNEXTLINE(modernize-use-using): `using` cannot parse as C11
typedef struct mpmc_init_geometry {
  uint64_t capacity;
  uint64_t mask;
  uint64_t limit;
} mpmc_init_geometry;

/*
 * Validated geometry for the allocating constructor.  The fields are named so
 * the capacity and the publication limit cannot be transposed at a call site;
 * `limit` is the publication horizon, not a second capacity.
 */
// NOLINTNEXTLINE(modernize-use-using): `using` cannot parse as C11
typedef struct mpmc_new_geometry {
  uint64_t capacity;
  uint64_t limit;
} mpmc_new_geometry;

/*
 * Initialise a queue in caller-provided storage.
 *
 * The caller must provide at least mpmc_queue_bytes(geometry.capacity) bytes,
 * aligned to MPMC_SLOT_BYTES.  This is used for a queue embedded in a
 * shared-memory mapping; the header is zeroed and every cell is reset, but
 * `magic` is deliberately left zero.  Publish the queue with
 * mpmc_publish_in_place() after any external state (for example a free-list
 * seed) has been written.
 *
 * Returns 1 on success and 0 for an invalid geometry or a platform without
 * lock-free 16-byte atomics, matching mpmc_new()'s validation.
 */
// NOLINTNEXTLINE(modernize-use-trailing-return-type): C11 declaration
static inline int mpmc_init_in_place(mpmc_queue *queue,
                                     mpmc_init_geometry geometry) {
  // NOLINTNEXTLINE(modernize-use-nullptr, hicpp-use-nullptr): NULL is the C11 spelling
  if (queue == NULL) {
    return 0;
  }
  // NOLINTNEXTLINE(google-readability-casting, cppcoreguidelines-pro-type-cstyle-cast): C11 has no static_cast
  if (((uintptr_t)queue & (MPMC_SLOT_BYTES - 1)) != 0) {
    return 0;
  }
  if (geometry.capacity < 2 || geometry.capacity > MPMC_MAX_CAPACITY) {
    return 0;
  }
  if ((geometry.capacity & (geometry.capacity - 1)) != 0) {
    return 0;
  }
  if (geometry.mask != geometry.capacity - 1) {
    return 0;
  }
  const uint64_t max_limit = (UINT64_C(1) << 63U) - geometry.capacity;
  if (geometry.limit == 0 || geometry.limit > max_limit) {
    return 0;
  }
  if (mpmc_cell_lock_free() == 0) {
    return 0;
  }

  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
  MPMC_MEMSET(queue, 0, MPMC_HEADER_BYTES);
  queue->version = MPMC_VERSION;
  // NOLINTNEXTLINE(google-readability-casting, cppcoreguidelines-pro-type-cstyle-cast): C11 has no static_cast
  queue->cell_bytes = (uint32_t)sizeof(mpmc_cell);
  queue->capacity = geometry.capacity;
  queue->mask = geometry.mask;
  queue->limit = geometry.limit;
  queue->slot_bytes = MPMC_SLOT_BYTES;
  queue->header_bytes = MPMC_HEADER_BYTES;
  queue->abi_tag = MPMC_ABI_TAG;

  __atomic_store_n(&queue->write_index, 0, __ATOMIC_RELAXED);
  __atomic_store_n(&queue->read_index, 0, __ATOMIC_RELAXED);
#if defined(__cplusplus)
  auto slots = mpmc_slots(queue);
#else
  mpmc_slot *slots = mpmc_slots(queue);
#endif
  for (uint64_t j = 0; j < geometry.capacity; ++j) {
    /* Initialization runs before `magic` is published, so there is no
     * concurrent observer.  Plain 64-bit stores avoid a 16-byte
     * `__atomic_store` that could be outlined to libatomic; every runtime
     * cell operation after publication uses the full-cell hook. */
    slots[j].value.marker = j << 1U;
    slots[j].value.payload = 0;
  }
  return 1;
}

/* Publish an in-place queue after all of its externally visible state has
 * been written.  A reader that observes the magic is guaranteed to observe
 * the preceding initialisation on an acquire load. */
static inline void mpmc_publish_in_place(mpmc_queue *queue) {
  // NOLINTNEXTLINE(modernize-use-nullptr, hicpp-use-nullptr): NULL is the C11 spelling
  if (queue != NULL) {
    __atomic_store_n(&queue->magic, MPMC_MAGIC, __ATOMIC_RELEASE);
  }
}

/*
 * Allocate and initialise a queue.  `geometry.limit` is the publication
 * horizon; the public constructor uses 2^63 - capacity.  Returns NULL for an
 * invalid geometry, a platform without lock-free 16-byte atomics, or
 * allocation failure.
 */
// NOLINTNEXTLINE(modernize-use-trailing-return-type): C11 declaration
static inline mpmc_queue *mpmc_new(mpmc_new_geometry geometry) {
  if (geometry.capacity < 2 || geometry.capacity > MPMC_MAX_CAPACITY) {
    // NOLINTNEXTLINE(modernize-use-nullptr, hicpp-use-nullptr): NULL is the C11 spelling
    return NULL;
  }
  if ((geometry.capacity & (geometry.capacity - 1)) != 0) {
    // NOLINTNEXTLINE(modernize-use-nullptr, hicpp-use-nullptr): NULL is the C11 spelling
    return NULL;
  }
  const uint64_t max_limit = (UINT64_C(1) << 63U) - geometry.capacity;
  if (geometry.limit == 0 || geometry.limit > max_limit) {
    // NOLINTNEXTLINE(modernize-use-nullptr, hicpp-use-nullptr): NULL is the C11 spelling
    return NULL;
  }
  if (mpmc_cell_lock_free() == 0) {
    // NOLINTNEXTLINE(modernize-use-nullptr, hicpp-use-nullptr): NULL is the C11 spelling
    return NULL;
  }
  const size_t bytes = mpmc_queue_bytes(geometry.capacity);
  if (bytes == 0) {
    // NOLINTNEXTLINE(modernize-use-nullptr, hicpp-use-nullptr): NULL is the C11 spelling
    return NULL;
  }
  // NOLINTNEXTLINE(cppcoreguidelines-no-malloc, hicpp-no-malloc, cppcoreguidelines-owning-memory): C ABI allocator; C11 has no RAII
  void *memory = MPMC_ALIGNED_ALLOC(128, bytes);
  // NOLINTNEXTLINE(modernize-use-nullptr, hicpp-use-nullptr): NULL is the C11 spelling
  if (memory == NULL) {
    // NOLINTNEXTLINE(modernize-use-nullptr, hicpp-use-nullptr): NULL is the C11 spelling
    return NULL;
  }

  // NOLINTNEXTLINE(modernize-use-auto, hicpp-use-auto, google-readability-casting, cppcoreguidelines-pro-type-cstyle-cast): C11 has neither
  mpmc_queue *queue = (mpmc_queue *)memory;
  mpmc_init_geometry init_geometry = {0, 0, 0};
  init_geometry.capacity = geometry.capacity;
  init_geometry.mask = geometry.capacity - 1;
  init_geometry.limit = geometry.limit;
  if (mpmc_init_in_place(queue, init_geometry) == 0) {
    // NOLINTNEXTLINE(cppcoreguidelines-no-malloc, hicpp-no-malloc, cppcoreguidelines-owning-memory): C ABI allocator; C11 has no RAII
    MPMC_FREE(memory);
    // NOLINTNEXTLINE(modernize-use-nullptr, hicpp-use-nullptr): NULL is the C11 spelling
    return NULL;
  }
  mpmc_publish_in_place(queue);
  return queue;
}

static inline void mpmc_free(mpmc_queue *queue) {
  // NOLINTNEXTLINE(modernize-use-nullptr, hicpp-use-nullptr): NULL is the C11 spelling
  if (queue == NULL) {
    return;
  }
  queue->magic = 0;
  // NOLINTNEXTLINE(cppcoreguidelines-no-malloc, hicpp-no-malloc, cppcoreguidelines-owning-memory): C ABI deallocator; C11 has no RAII
  MPMC_FREE(queue);
}

/*
 * Approximate number of published-but-unconsumed values.  The two cursor
 * hints are read without a common snapshot, so under concurrency the result
 * may be stale or an under-approximation.  It is exact when quiescent.
 * This is an internal diagnostic; it is not part of the public API.
 */
// NOLINTNEXTLINE(modernize-use-trailing-return-type): C11 declaration
static inline uint64_t mpmc_size_approx_internal(const mpmc_queue *queue) {
  if (mpmc_valid(queue) == 0) {
    return 0;
  }
  const uint64_t write = mpmc_load_u64(&queue->write_index, __ATOMIC_RELAXED);
  const uint64_t read = mpmc_load_u64(&queue->read_index, __ATOMIC_RELAXED);
  if (write < read) {
    return 0;
  }
  const uint64_t size = write - read;
  return size > queue->capacity ? queue->capacity : size;
}

/*
 * The generated hot loops.  They use the layout and atomic helpers above;
 * the public header and the C ABI translation unit both include this file.
 */
#include "kernel.inc" // IWYU pragma: export

#endif /* MPMC_DETAIL_IMPL_H */
