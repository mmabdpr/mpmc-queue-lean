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
#ifndef MPMC_DETAIL_ATOMICS_H
#define MPMC_DETAIL_ATOMICS_H

/* These hooks are shared C/C++ header-only code: the same tokens must remain
 * a valid C11 translation unit for the C consumer and the shared-memory
 * implementation.  The modernize rewrites below are C++-only spellings, so
 * they are false positives in this file; each site carries a line-local
 * NOLINT naming the rewrite.  C11 gets `false` from <stdbool.h>, included
 * only for the C parse as in the public header; C++ has the bool keyword. */
#ifndef __cplusplus
#include <stdbool.h>
#endif

/*
 * Typed CAS operands.  Expected and desired values have distinct wrapper
 * types, and the 16-byte cell CAS's success and failure memory orders do too,
 * so a call that transposes two same-typed scalars is rejected by the compiler
 * instead of silently comparing, storing, or ordering the wrong operation.
 * The wrappers are plain aggregates and add no storage or instruction
 * overhead.
 */
// NOLINTNEXTLINE(modernize-use-using): `using` cannot parse as C11
typedef struct mpmc_cas_u64_expected {
  uint64_t value;
} mpmc_cas_u64_expected;

// NOLINTNEXTLINE(modernize-use-using): `using` cannot parse as C11
typedef struct mpmc_cas_u64_desired {
  uint64_t value;
} mpmc_cas_u64_desired;

// NOLINTNEXTLINE(modernize-use-using): `using` cannot parse as C11
typedef struct mpmc_cas_cell_expected {
  uint64_t marker;
  uint64_t payload;
} mpmc_cas_cell_expected;

// NOLINTNEXTLINE(modernize-use-using): `using` cannot parse as C11
typedef struct mpmc_cas_cell_desired {
  uint64_t marker;
  uint64_t payload;
} mpmc_cas_cell_desired;

// NOLINTNEXTLINE(modernize-use-using): `using` cannot parse as C11
typedef struct mpmc_cas_cell_success_order {
  int value;
} mpmc_cas_cell_success_order;

// NOLINTNEXTLINE(modernize-use-using): `using` cannot parse as C11
typedef struct mpmc_cas_cell_failure_order {
  int value;
} mpmc_cas_cell_failure_order;

/*
 * The four hand-written atomic hooks called by the generated kernel:
 *
 *   mpmc_load_cell, mpmc_cas_cell, mpmc_load_u64, mpmc_cas_u64
 *
 * `kernel.inc` contains only the Lean-checked algorithm; it never defines an
 * atomics implementation.  Two backends are selected here:
 *
 *   - in-process (the public header and `bindings/c/src/mpmc.c`): the existing
 *     GCC/Clang `__atomic` builtins, including the 16-byte cell operations.
 *
 *   - shared memory (`bindings/c/src/mpmc_shm.c` defines `MPMC_SHM_ATOMICS=1` before
 *     including impl.h): audited inline instruction sequences.  A backend
 *     that would need an outlined helper or libatomic is a compile error, not
 *     a runtime fallback.
 *
 * The IPC cell load is a 16-byte read-modify-write in both backends.  A bare
 * 16-byte plain load is not used: on arm64 baseline a bare `ldaxp` is not a
 * validated observation, and x86-64 has no single 16-byte load that is
 * atomic with respect to `cmpxchg16b`.
 *
 * No marker-only pre-check is provided.  The generated kernel's `loadCell`
 * is a single whole-cell observation; a marker-first split read would change
 * that event, and the split-read lemma that would license it is not proved.
 */

#if defined(MPMC_SHM_ATOMICS)
#if !defined(__GNUC__) && !defined(__clang__)
#error "MPMC shared-memory atomics require GCC or Clang inline assembly"
#endif

#if defined(__x86_64__)
#define MPMC_ATOMIC_BACKEND_X86_64_CMPXCHG16B 1
#define MPMC_ATOMIC_BACKEND_ID 1U
#define MPMC_ATOMIC_BACKEND_BITSET (UINT64_C(1) << 1U)
#elif defined(__aarch64__)
#if defined(__GNUC__) && !defined(__clang__)
#error                                                                         \
    "MPMC shared-memory atomics on aarch64 require Clang; GCC's outlined atomics and runtime LSE dispatch are rejected"
#endif
#if defined(__ARM_FEATURE_ATOMICS)
#define MPMC_ATOMIC_BACKEND_ARM64_LSE 1
#define MPMC_ATOMIC_BACKEND_ID 2U
#define MPMC_ATOMIC_BACKEND_BITSET (UINT64_C(1) << 2U)
#else
#define MPMC_ATOMIC_BACKEND_ARM64_BASELINE 1
#define MPMC_ATOMIC_BACKEND_ID 3U
#define MPMC_ATOMIC_BACKEND_BITSET (UINT64_C(1) << 3U)
#endif
#else
#error "MPMC shared-memory atomics are implemented only for x86-64 and arm64"
#endif
#else
// NOLINTNEXTLINE(cppcoreguidelines-macro-usage): shared C header macro; C11 has no constexpr function
#define MPMC_ATOMIC_BACKEND_ID 0U
#define MPMC_ATOMIC_BACKEND_BITSET (UINT64_C(1) << 0U)
#endif /* MPMC_SHM_ATOMICS */

#if defined(__x86_64__)
#include <cpuid.h>
#ifndef bit_CMPXCHG16B
#define bit_CMPXCHG16B (1U << 13)
#endif
#endif

#if defined(__aarch64__) && defined(__ARM_FEATURE_ATOMICS)
#if defined(__APPLE__)
/* Avoid <sys/sysctl.h> here: in strict C11 public-header consumers it pulls in
 * <sys/proc.h>, whose BSD aliases (u_int/u_char/...) require _DARWIN_C_SOURCE.
 * The one function we need has a stable public declaration. */
#include <stddef.h>
#ifdef __cplusplus
extern "C" {
#endif
// NOLINTNEXTLINE(readability-redundant-declaration, modernize-use-trailing-return-type): declared here so strict C11 consumers need not include <sys/sysctl.h>; the SDK header re-declares it identically and a C11 declaration is required
extern int sysctlbyname(const char *name, void *oldp, size_t *oldlenp,
                        void *newp, size_t newlen);
#ifdef __cplusplus
}
#endif
#else
#include <asm/hwcap.h>
#include <sys/auxv.h>
#ifndef HWCAP_ATOMICS
#define HWCAP_ATOMICS (1UL << 22)
#endif
#endif

/*
 * Real runtime check for the compiled LSE instruction sequence.  This is
 * deliberately not `__atomic_is_lock_free`: for an LSE target that predicate
 * can constant-fold to true even on a CPU that would SIGILL on the first
 * `caspal`/`casal`.
 *
 * MPMC_TEST_LSE_UNAVAILABLE is a test-only seam used by a native LSE test to
 * force the unavailable path on an LSE-capable CI runner.  Production builds
 * never define it.
 */
// NOLINTNEXTLINE(modernize-use-trailing-return-type, modernize-redundant-void-arg): C11 declaration
static inline int mpmc_arm64_lse_available(void) {
#if defined(MPMC_TEST_LSE_UNAVAILABLE)
  return 0;
#elif defined(__APPLE__)
  int value = 0;
  size_t len = sizeof(value);
  // NOLINTNEXTLINE(modernize-use-nullptr, hicpp-use-nullptr): NULL is the C11 spelling
  if (sysctlbyname("hw.optional.armv8_1_atomics", &value, &len, NULL, 0) != 0) {
    return 0;
  }
  return value != 0 ? 1 : 0;
#else
  return (getauxval(AT_HWCAP) & HWCAP_ATOMICS) != 0 ? 1 : 0;
#endif
}
#endif

/*
 * Whether the selected 16-byte backend is usable on this CPU.  For the
 * shared-memory backend this is a CPU/OS feature gate, never
 * `__atomic_is_lock_free`: the compiled instruction sequence is fixed.
 */
#if defined(MPMC_CBMC) && !defined(__CPROVER__)
#error "MPMC_CBMC is a CBMC-only verification profile and must not ship"
#endif

#if defined(MPMC_CBMC)
/* Verification profile: the source-level CBMC harnesses model only the
 * platform capability probe as successful.  The production gate below is
 * unchanged; this branch is never compiled into a shipped target. */
static inline int mpmc_cell_lock_free(void) { return 1; }
#elif defined(MPMC_TEST_CELL_LOCK_FREE)
/* Test-only seam: a test translation unit supplies the capability predicate
 * so the fail-closed constructors can be exercised on a capable host. */
static inline int mpmc_cell_lock_free(void) {
  return MPMC_TEST_CELL_LOCK_FREE();
}
#else
#if defined(MPMC_SHM_ATOMICS)
static inline int mpmc_cell_lock_free(void) {
#if defined(MPMC_ATOMIC_BACKEND_X86_64_CMPXCHG16B)
  unsigned int eax = 0;
  unsigned int ebx = 0;
  unsigned int ecx = 0;
  unsigned int edx = 0;
  return __get_cpuid(1, &eax, &ebx, &ecx, &edx) != 0 &&
         (ecx & bit_CMPXCHG16B) != 0;
#elif defined(MPMC_ATOMIC_BACKEND_ARM64_LSE)
  return mpmc_arm64_lse_available();
#else
  /* ARMv8.0 guarantees the LDXP/STXP pair instructions. */
  return 1;
#endif
}
#else
/* In-process: the existing C11/`__atomic` probe, unchanged. */
// NOLINTNEXTLINE(modernize-use-trailing-return-type, modernize-redundant-void-arg): C11 declaration
static inline int mpmc_cell_lock_free(void) {
#if defined(__x86_64__)
  /* CPUID leaf 1, ECX bit 13 is CX16 (cmpxchg16b).  The compile-time atomic
   * predicate can fold to true for a target that has the instruction; this
   * runtime check rejects deployment on a CPU that lacks it. */
  unsigned int eax = 0;
  unsigned int ebx = 0;
  unsigned int ecx = 0;
  unsigned int edx = 0;
  if (__get_cpuid(1, &eax, &ebx, &ecx, &edx) == 0 ||
      (ecx & bit_CMPXCHG16B) == 0) {
    return 0;
  }
#if defined(__GNUC__) && !defined(__clang__) &&                                \
    defined(__GCC_HAVE_SYNC_COMPARE_AND_SWAP_16)
  /* GCC's libatomic predicate is conservative for 16-byte objects on
   * x86-64. With -mcx16 and the GNU libatomic used in CI, the 16-byte
   * operations dispatch to CX16 on a CX16 CPU. The CPUID check above covers
   * the deployment CPU. */
  return 1;
#endif /* GCC and 16-byte builtins */
#endif /* __x86_64__ */
#if defined(__aarch64__) && defined(__ARM_FEATURE_ATOMICS)
  /* An LSE target can fold __atomic_is_lock_free to true.  Reject a CPU
   * without HWCAP_ATOMICS before the queue's first caspal/casal executes. */
  if (mpmc_arm64_lse_available() == 0) {
    return 0;
  }
#endif
  mpmc_cell probe = {0, 0};
#if defined(__cplusplus)
  return static_cast<int>(__atomic_is_lock_free(sizeof(probe), &probe));
#else
  return __atomic_is_lock_free(sizeof(probe), &probe);
#endif
}
#endif /* MPMC_SHM_ATOMICS */
#endif /* MPMC_CBMC */

#if defined(MPMC_CBMC)

/* ------------------------------------------------------------------------- */
/* Verification profile: sequentially consistent hook contracts              */
/* ------------------------------------------------------------------------- */

/* The source-level harnesses verify the C initializer/kernel algorithms, not
 * the platform atomic implementation.  The production hooks below remain the
 * shipped implementation; this branch is never compiled into a shipped target. */
static inline uint64_t mpmc_load_u64(const uint64_t *pointer, int order) {
  (void)order;
  return *pointer;
}

static inline mpmc_cell mpmc_load_cell(const mpmc_cell *pointer, int order) {
  (void)order;
  return *pointer;
}

static inline uint64_t mpmc_cas_cell(mpmc_cell *cell,
                                     mpmc_cas_cell_expected expected,
                                     mpmc_cas_cell_desired desired,
                                     mpmc_cas_cell_success_order success_order,
                                     mpmc_cas_cell_failure_order failure) {
  (void)success_order;
  (void)failure;
  if (cell->marker == expected.marker && cell->payload == expected.payload) {
    cell->marker = desired.marker;
    cell->payload = desired.payload;
    return 1;
  }
  return 0;
}

static inline uint64_t mpmc_cas_u64(uint64_t *pointer,
                                    mpmc_cas_u64_expected expected,
                                    mpmc_cas_u64_desired desired, int order) {
  (void)order;
  if (*pointer == expected.value) {
    *pointer = desired.value;
    return 1;
  }
  return 0;
}

#elif !defined(MPMC_SHM_ATOMICS)

/* ------------------------------------------------------------------------- */
/* In-process backend: the existing `__atomic` wrappers                      */
/* ------------------------------------------------------------------------- */

// NOLINTNEXTLINE(modernize-use-trailing-return-type): C11 declaration
static inline uint64_t mpmc_load_u64(const uint64_t *pointer, int order) {
  /* Both builtins take a const-qualified source pointer: GCC declares them
   * as `const volatile void *` arguments, and Clang's builtin prototype
   * accepts the same.  No cast is needed. */
  return __atomic_load_n(pointer, order);
}

// NOLINTNEXTLINE(modernize-use-trailing-return-type): C11 declaration
static inline mpmc_cell mpmc_load_cell(const mpmc_cell *pointer, int order) {
  mpmc_cell value;
  __atomic_load(pointer, &value, order);
  return value;
}

// NOLINTNEXTLINE(modernize-use-trailing-return-type): C11 declaration
static inline uint64_t mpmc_cas_cell(mpmc_cell *cell,
                                     mpmc_cas_cell_expected expected,
                                     mpmc_cas_cell_desired desired,
                                     mpmc_cas_cell_success_order success_order,
                                     mpmc_cas_cell_failure_order failure) {
  mpmc_cell expected_cell = {expected.marker, expected.payload};
  mpmc_cell desired_cell = {desired.marker, desired.payload};
  return __atomic_compare_exchange(cell, &expected_cell, &desired_cell, false,
                                   success_order.value, failure.value)
             ? 1
             : 0;
}

// NOLINTNEXTLINE(modernize-use-trailing-return-type, readability-non-const-parameter): C11 declaration; the atomic builtin requires a non-const address
static inline uint64_t mpmc_cas_u64(uint64_t *pointer,
                                    mpmc_cas_u64_expected expected,
                                    mpmc_cas_u64_desired desired, int order) {
  return __atomic_compare_exchange_n(pointer, &expected.value, desired.value,
                                     false, order, __ATOMIC_RELAXED)
             ? 1
             : 0;
}

#elif defined(MPMC_ATOMIC_BACKEND_X86_64_CMPXCHG16B)

/* ------------------------------------------------------------------------- */
/* Shared memory: x86-64                                                     */
/* ------------------------------------------------------------------------- */

static inline uint64_t mpmc_load_u64(const uint64_t *pointer, int order) {
  uint64_t value = 0;
  if (order == __ATOMIC_SEQ_CST) {
    // NOLINTNEXTLINE(hicpp-no-assembler): seq_cst fence for the 64-bit scalar load; the shared-memory backend uses audited fixed instruction sequences
    __asm__ __volatile__("mfence" ::: "memory");
  }
  // NOLINTNEXTLINE(hicpp-no-assembler): 64-bit scalar movq load; the shared-memory backend uses audited fixed instruction sequences
  __asm__ __volatile__("movq %1, %0" : "=r"(value) : "m"(*pointer) : "memory");
  return value;
}

/*
 * A 16-byte atomic load.  `cmpxchg16b` against zero reads the pair and only
 * writes zero back when the pair was already zero; a non-zero cell is left
 * untouched.  The write is intentional and the mappings are writable, so this
 * backend takes a mutable pointer even though the hook semantically loads.
 */
static inline mpmc_cell mpmc_load_cell(mpmc_cell *pointer, int order) {
  uint64_t low = 0;
  uint64_t high = 0;
  uint64_t desired_lo = 0;
  uint64_t desired_hi = 0;
  mpmc_cell value;
  // NOLINTNEXTLINE(hicpp-no-assembler): fixed-slot 16-byte ABI requires the reviewed atomic sequence; no compiler builtin expresses it
  __asm__ __volatile__("lock cmpxchg16b %0"
                       : "+m"(*(volatile mpmc_cell *)pointer), "+a"(low),
                         "+d"(high)
                       : "b"(desired_lo), "c"(desired_hi)
                       : "cc", "memory");
  value.marker = low;
  value.payload = high;
  (void)order;
  return value;
}

static inline uint64_t mpmc_cas_cell(mpmc_cell *cell,
                                     mpmc_cas_cell_expected expected,
                                     mpmc_cas_cell_desired desired,
                                     mpmc_cas_cell_success_order success_order,
                                     mpmc_cas_cell_failure_order failure) {
  unsigned char success = 0;
  uint64_t low = expected.marker;
  uint64_t high = expected.payload;
  uint64_t desired_lo = desired.marker;
  uint64_t desired_hi = desired.payload;
  // NOLINTNEXTLINE(hicpp-no-assembler): fixed-slot 16-byte ABI requires the reviewed atomic sequence; no compiler builtin expresses it
  __asm__ __volatile__("lock cmpxchg16b %1\n\t"
                       "sete %0"
                       : "=q"(success), "+m"(*(volatile mpmc_cell *)cell),
                         "+a"(low), "+d"(high)
                       : "b"(desired_lo), "c"(desired_hi)
                       : "cc", "memory");
  (void)success_order;
  (void)failure;
  return success ? 1 : 0;
}

// NOLINTNEXTLINE(readability-non-const-parameter): the inline asm updates the pointed-to word
static inline uint64_t mpmc_cas_u64(uint64_t *pointer,
                                    mpmc_cas_u64_expected expected,
                                    mpmc_cas_u64_desired desired, int order) {
  unsigned char success = 0;
  uint64_t previous = expected.value;
  // NOLINTNEXTLINE(hicpp-no-assembler): 64-bit scalar lock cmpxchgq CAS; the shared-memory backend uses an audited fixed instruction sequence
  __asm__ __volatile__("lock cmpxchgq %3, %1\n\t"
                       "sete %0"
                       : "=q"(success), "+m"(*pointer), "+a"(previous)
                       : "r"(desired.value)
                       : "cc", "memory");
  (void)order;
  return success ? 1 : 0;
}

#elif defined(MPMC_ATOMIC_BACKEND_ARM64_LSE)

/* ------------------------------------------------------------------------- */
/* Shared memory: arm64 with LSE (CASPAL, acquire-release + DMB ISH)         */
/* ------------------------------------------------------------------------- */

static inline uint64_t mpmc_load_u64(const uint64_t *pointer, int order) {
  uint64_t value = 0;
  if (order == __ATOMIC_SEQ_CST) {
    // NOLINTNEXTLINE(hicpp-no-assembler): seq_cst dmb ish fence for the 64-bit scalar load; the shared-memory backend uses an audited fixed instruction sequence
    __asm__ __volatile__("dmb ish" ::: "memory");
  }
  // NOLINTNEXTLINE(hicpp-no-assembler): 64-bit scalar ldar load; the shared-memory backend uses an audited fixed instruction sequence
  __asm__ __volatile__("ldar %0, [%1]" : "=r"(value) : "r"(pointer) : "memory");
  return value;
}

/*
 * `caspal` is the acquire-release pair CAS.  A seq_cst operation also needs
 * a full `dmb ish` after the instruction.  The load uses the same RMW with a
 * zero expected/desired pair: a non-zero cell is never modified.
 */
static inline mpmc_cell mpmc_load_cell(const mpmc_cell *pointer, int order) {
  mpmc_cell value = {0, 0};
  uint64_t low = 0;
  uint64_t high = 0;
  // NOLINTNEXTLINE(hicpp-no-assembler): fixed-slot 16-byte ABI requires the reviewed atomic sequence; no compiler builtin expresses it
  __asm__ __volatile__("mov x0, xzr\n\t"
                       "mov x1, xzr\n\t"
                       "mov x2, xzr\n\t"
                       "mov x3, xzr\n\t"
                       "caspal x0, x1, x2, x3, [%[ptr]]\n\t"
                       "mov %[low], x0\n\t"
                       "mov %[high], x1\n\t"
                       "dmb ish\n\t"
                       : [low] "=&r"(low), [high] "=&r"(high)
                       : [ptr] "r"(pointer)
                       : "x0", "x1", "x2", "x3", "cc", "memory");
  value.marker = low;
  value.payload = high;
  (void)order;
  return value;
}

static inline uint64_t mpmc_cas_cell(mpmc_cell *cell,
                                     mpmc_cas_cell_expected expected,
                                     mpmc_cas_cell_desired desired,
                                     mpmc_cas_cell_success_order success_order,
                                     mpmc_cas_cell_failure_order failure) {
  uint64_t success = 0;
  // NOLINTNEXTLINE(hicpp-no-assembler): fixed-slot 16-byte ABI requires the reviewed atomic sequence; no compiler builtin expresses it
  __asm__ __volatile__(
      "mov x0, %[expected_marker]\n\t"
      "mov x1, %[expected_payload]\n\t"
      "mov x2, %[desired_marker]\n\t"
      "mov x3, %[desired_payload]\n\t"
      "caspal x0, x1, x2, x3, [%[ptr]]\n\t"
      "cmp x0, %[expected_marker]\n\t"
      "ccmp x1, %[expected_payload], #0, eq\n\t"
      "cset %w[success], eq\n\t"
      "dmb ish\n\t"
      : [success] "=r"(success)
      : [ptr] "r"(cell), [expected_marker] "r"(expected.marker),
        [expected_payload] "r"(expected.payload),
        [desired_marker] "r"(desired.marker),
        [desired_payload] "r"(desired.payload)
      : "x0", "x1", "x2", "x3", "cc", "memory");
  (void)success_order;
  (void)failure;
  return success;
}

// NOLINTNEXTLINE(readability-non-const-parameter): the inline asm writes through the pointer, so it cannot be const
static inline uint64_t mpmc_cas_u64(uint64_t *pointer,
                                    mpmc_cas_u64_expected expected,
                                    mpmc_cas_u64_desired desired, int order) {
  /* LSE has a single-instruction 64-bit compare-and-swap.  Using it instead
   * of an LDXR/STXR loop keeps the hint CAS out of the exclusive-reservation
   * granule interference that affects the baseline path. */
  uint64_t observed = expected.value;
  // NOLINTNEXTLINE(hicpp-no-assembler): 64-bit scalar casal CAS; the shared-memory backend uses an audited fixed instruction sequence
  __asm__ __volatile__("casal %[observed], %[desired], [%[ptr]]"
                       : [observed] "+r"(observed)
                       : [ptr] "r"(pointer), [desired] "r"(desired.value)
                       : "cc", "memory");
  if (order == __ATOMIC_SEQ_CST) {
    // NOLINTNEXTLINE(hicpp-no-assembler): seq_cst dmb ish fence after the 64-bit scalar CAS; the shared-memory backend uses an audited fixed instruction sequence
    __asm__ __volatile__("dmb ish" ::: "memory");
  }
  return observed == expected.value ? 1 : 0;
}

#elif defined(MPMC_ATOMIC_BACKEND_ARM64_BASELINE)

/* ------------------------------------------------------------------------- */
/* Shared memory: baseline arm64 (LDXP/STXP validated load and strong CAS)   */
/* ------------------------------------------------------------------------- */

static inline uint64_t mpmc_load_u64(const uint64_t *pointer, int order) {
  uint64_t value = 0;
  if (order == __ATOMIC_SEQ_CST) {
    // NOLINTNEXTLINE(hicpp-no-assembler): seq_cst dmb ish fence for the 64-bit scalar load; the shared-memory backend uses an audited fixed instruction sequence
    __asm__ __volatile__("dmb ish" ::: "memory");
  }
  // NOLINTNEXTLINE(hicpp-no-assembler): 64-bit scalar ldar load; the shared-memory backend uses an audited fixed instruction sequence
  __asm__ __volatile__("ldar %0, [%1]" : "=r"(value) : "r"(pointer) : "memory");
  return value;
}

/*
 * A validated 16-byte load: `stlxp` must succeed for the observed pair to be
 * accepted.  On reservation loss the loop retries.  The store writes the
 * observed pair back unchanged, which is also what validates a mismatch in
 * the CAS below.
 */
static inline mpmc_cell mpmc_load_cell(const mpmc_cell *pointer, int order) {
  mpmc_cell value = {0, 0};
  uint64_t low = 0;
  uint64_t high = 0;
  // NOLINTNEXTLINE(hicpp-no-assembler): fixed-slot 16-byte ABI requires the reviewed atomic sequence; no compiler builtin expresses it
  __asm__ __volatile__("1:\n\t"
                       "ldaxp x0, x1, [%[ptr]]\n\t"
                       "stlxp w2, x0, x1, [%[ptr]]\n\t"
                       "cbnz w2, 1b\n\t"
                       "mov %[low], x0\n\t"
                       "mov %[high], x1\n\t"
                       "dmb ish\n\t"
                       : [low] "=&r"(low), [high] "=&r"(high)
                       : [ptr] "r"(pointer)
                       : "x0", "x1", "x2", "cc", "memory");
  value.marker = low;
  value.payload = high;
  (void)order;
  return value;
}

static inline uint64_t mpmc_cas_cell(mpmc_cell *cell,
                                     mpmc_cas_cell_expected expected,
                                     mpmc_cas_cell_desired desired,
                                     mpmc_cas_cell_success_order success_order,
                                     mpmc_cas_cell_failure_order failure) {
  uint32_t success = 0;
  // NOLINTNEXTLINE(hicpp-no-assembler): fixed-slot 16-byte ABI requires the reviewed atomic sequence; no compiler builtin expresses it
  __asm__ __volatile__(
      "1:\n\t"
      "ldaxp x0, x1, [%[ptr]]\n\t"
      "cmp x0, %[expected_marker]\n\t"
      "ccmp x1, %[expected_payload], #0, eq\n\t"
      "b.ne 2f\n\t"
      "mov x2, %[desired_marker]\n\t"
      "mov x3, %[desired_payload]\n\t"
      "stlxp w4, x2, x3, [%[ptr]]\n\t"
      "cbnz w4, 1b\n\t"
      "mov %w[success], #1\n\t"
      "b 3f\n\t"
      "2:\n\t"
      /* Validate the observed mismatch by storing the
                        * observed pair back; retry if the reservation was
                        * lost in between. */
      "mov x2, x0\n\t"
      "mov x3, x1\n\t"
      "stlxp w4, x2, x3, [%[ptr]]\n\t"
      "cbnz w4, 1b\n\t"
      "mov %w[success], #0\n\t"
      "3:\n\t"
      "dmb ish\n\t"
      : [success] "=&r"(success)
      : [ptr] "r"(cell), [expected_marker] "r"(expected.marker),
        [expected_payload] "r"(expected.payload),
        [desired_marker] "r"(desired.marker),
        [desired_payload] "r"(desired.payload)
      : "x0", "x1", "x2", "x3", "x4", "cc", "memory");
  (void)success_order;
  (void)failure;
  return success;
}

// NOLINTNEXTLINE(readability-non-const-parameter): the inline asm writes through the pointer, so it cannot be const
static inline uint64_t mpmc_cas_u64(uint64_t *pointer,
                                    mpmc_cas_u64_expected expected,
                                    mpmc_cas_u64_desired desired, int order) {
  /* ARMv8.0 has no LSE CAS.  Use an acquire/release LL/SC loop; a failed
   * compare clears the reservation with CLREX.  The seq_cst barrier is after
   * the successful store (or the failed clear), matching the hook contract. */
  uint64_t observed = 0;
  uint32_t success = 0;
  // NOLINTNEXTLINE(hicpp-no-assembler): 64-bit scalar ldaxr/stlxr CAS loop; the shared-memory backend uses an audited fixed instruction sequence
  __asm__ __volatile__("1:\n\t"
                       "ldaxr %[observed], [%[ptr]]\n\t"
                       "cmp %[observed], %[expected]\n\t"
                       "b.ne 2f\n\t"
                       "stlxr w3, %[desired], [%[ptr]]\n\t"
                       "cbnz w3, 1b\n\t"
                       "mov %w[success], #1\n\t"
                       "b 3f\n\t"
                       "2:\n\t"
                       "clrex\n\t"
                       "mov %w[success], #0\n\t"
                       "3:\n\t"
                       : [observed] "=&r"(observed), [success] "=&r"(success)
                       : [ptr] "r"(pointer), [expected] "r"(expected.value),
                         [desired] "r"(desired.value)
                       : "x3", "cc", "memory");
  if (order == __ATOMIC_SEQ_CST) {
    // NOLINTNEXTLINE(hicpp-no-assembler): seq_cst dmb ish fence after the 64-bit scalar CAS; the shared-memory backend uses an audited fixed instruction sequence
    __asm__ __volatile__("dmb ish" ::: "memory");
  }
  return success;
}

#endif /* backend */

#endif /* MPMC_DETAIL_ATOMICS_H */
