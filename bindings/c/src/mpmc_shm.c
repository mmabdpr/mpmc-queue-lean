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
 * Named shared-memory channels for the C API.
 *
 * Layout (see docs/design/shared-memory-design.md):
 *
 *   +0          frozen, version-independent ownership prefix (512 bytes)
 *   +512        versioned channel header; the rest of the first 4 KiB is
 *               reserved/zero
 *   +64 KiB     slot payloads, slot_stride = align_up(slot_size, 128)
 *   +...        2 KiB guard
 *   +...        data queue (384-byte in-place mpmc_queue + 128 * slots)
 *   +...        2 KiB guard
 *   +...        free queue (384-byte in-place mpmc_queue + 128 * slots)
 *
 * A descriptor is (length << 24) | slot_id.  Slot extraction always uses the
 * 24-bit descriptor mask, never the capacity mask.  The two queues are
 * independent Lean-checked kernel instances: the data queue carries packed
 * descriptors, and the free queue carries slot ids.  The free queue is
 * seeded with real kernel pushes, not by writing its initial cells directly.
 *
 * The hot path uses handle-local geometry; it never reads queue geometry
 * from shared memory.  Only the immutable channel header/prefix and the
 * read-mostly retirement flag are shared reads.
 *
 * Lifecycle (persistent anchor, namespace lock, .live sidecar, ownership
 * prefix, nonce authority) follows the design.  A creator that reaches the
 * object-bound witness can be explicitly recovered; a death before the
 * witness is manual.  No unauthenticated object is ever unlinked.
 *
 * IPC atomics: this translation unit selects the audited inline backend.  At
 * the top of the implementation include it defines MPMC_SHM_ATOMICS=1, which
 * selects `detail/atomics.h`: x86-64 `lock cmpxchg16b`
 * cell load/CAS and `lock cmpxchgq` hints, arm64 LSE `caspal` (+ `dmb ish`)
 * cell load/CAS, or baseline arm64 `ldaxp`/`stlxp` validated load and strong
 * CAS.  The generated kernel.inc contains only the Lean-checked algorithm.
 * No marker-only pre-check is used; see the atomics header.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE 1
#endif
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE 1
#endif
#ifndef _DARWIN_C_SOURCE
#define _DARWIN_C_SOURCE 1
#endif
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "mpmc/shm.h"

/*
 * Select the audited inline shared-memory atomics backend.  This must be
 * defined before impl.h is included; the public in-process header never
 * defines it and keeps using the existing `__atomic` wrappers.
 */
#define MPMC_SHM_ATOMICS 1
#include "mpmc/detail/impl.h"

#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <pthread.h>
#include <pwd.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
// NOLINTNEXTLINE(misc-include-cleaner): macOS SDK model: <sys/file.h> provides flock/LOCK_* it cannot map
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/stat.h>
// NOLINTNEXTLINE(misc-include-cleaner): macOS SDK model: <sys/types.h> provides pid_t/ssize_t/off_t it cannot map
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#if defined(__APPLE__)
#include <sys/mount.h>
#include <sys/sysctl.h>
#else
#include <sys/vfs.h>
#endif

#ifdef MPMC_SHM_TESTING
#include "shm_test_hooks.h"
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables): test seam and process-lifetime state must be mutable
static uint64_t mpmc_shm_test_release_attempt_count;
#endif

/* ------------------------------------------------------------------------- */
/* Constants and checked layout                                              */
/* ------------------------------------------------------------------------- */

#define MPMC_SHM_MAGIC UINT64_C(0x4d504d4353484d31)        /* "MPMCSHM1" */
#define MPMC_SHM_PREFIX_MAGIC UINT64_C(0x4d504d4353505231) /* "MPMCSPR1" */
enum { MPMC_SHM_PREFIX_VERSION = 1U };
#define MPMC_SHM_HANDLE_MAGIC UINT64_C(0x4d504d4353484e44) /* "MPMCSHND" */

enum { MPMC_SHM_VERSION = 1U, MPMC_SHM_ABI = 1U };

/*
 * The channel ABI fingerprint is the pair
 *
 *   (mpmc_shm_kernel_abi(), mpmc_shm_atomic_abi())
 *
 * defined below: the 32-bit versioned truncation of a 64-bit FNV-1a hash over
 * the reviewed kernel compatibility digest plus the exact queue/descriptor/
 * layout constants and atomic-backend bitset; the rendered-text digest is not
 * an ABI input.  Canonical inputs: `mpmc_shm_kernel_abi64()`.
 */
#define MPMC_SHM_ATOMIC_ABI MPMC_ATOMIC_BACKEND_BITSET

// NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <assert.h> to static_assert
static_assert(MPMC_SHM_KERNEL_ABI_SCHEME == 1U,
              "kernel ABI scheme is part of the frozen header format");
#if defined(MPMC_ATOMIC_BACKEND_X86_64_CMPXCHG16B)
// NOLINTNEXTLINE(misc-redundant-expression): cross-header ABI consistency guard
static_assert(MPMC_ATOMIC_BACKEND_BITSET ==
                  MPMC_SHM_ATOMIC_ABI_X86_64_CMPXCHG16B,
              "x86-64 backend bit must match the public bitset");
#elif defined(MPMC_ATOMIC_BACKEND_ARM64_LSE)
// NOLINTNEXTLINE(misc-redundant-expression): cross-header ABI consistency guard
static_assert(MPMC_ATOMIC_BACKEND_BITSET ==
                  MPMC_SHM_ATOMIC_ABI_ARM64_LSE_CASPAL,
              "arm64 LSE backend bit must match the public bitset");
#elif defined(MPMC_ATOMIC_BACKEND_ARM64_BASELINE)
// NOLINTNEXTLINE(misc-redundant-expression): cross-header ABI consistency guard
static_assert(MPMC_ATOMIC_BACKEND_BITSET ==
                  MPMC_SHM_ATOMIC_ABI_ARM64_BASELINE_LLSC,
              "arm64 baseline backend bit must match the public bitset");
#endif

enum { MPMC_SHM_PREFIX_BYTES = 512U };
#define MPMC_SHM_RECOVERY_MAGIC UINT64_C(0x4d504d4352574954) /* "MPMCRWIT" */
enum { MPMC_SHM_RECOVERY_VERSION = 1U, MPMC_SHM_RECOVERY_OFFSET = 1024U };
#define MPMC_SHM_HEADER_OFFSET MPMC_SHM_PREFIX_BYTES
enum { MPMC_SHM_HEADER_BYTES = 4096U };
#define MPMC_SHM_DATA_OFFSET (UINT64_C(64) * 1024)
enum { MPMC_SHM_GUARD_BYTES = 2048U, MPMC_SHM_SLOT_ALIGN = 128U };
// NOLINTNEXTLINE(modernize-macro-to-enum, cppcoreguidelines-macro-to-enum): the shift count keeps its unsigned type; a C enum constant is int and reintroduces signed bitwise operands
#define MPMC_SHM_DESCRIPTOR_SLOT_BITS 24U
#define MPMC_SHM_DESCRIPTOR_SLOT_MASK                                          \
  ((UINT64_C(1) << MPMC_SHM_DESCRIPTOR_SLOT_BITS) - 1)
enum { MPMC_SHM_PATH_MAX = 4096U };

/*
 * Linux statfs superblock identifiers used by the local-filesystem gate.
 * Values match the kernel's include/linux/magic.h; only the classes this
 * gate distinguishes are listed.  Four identifiers exceed INT_MAX and stay
 * macros because a C11 enumerator is restricted to the int range.
 */
enum {
  MPMC_SHM_FS_NFS_MAGIC = 0x00006969,
  MPMC_SHM_FS_SMB_MAGIC = 0x0000517b,
  MPMC_SHM_FS_V9FS_MAGIC = 0x01021997,
  MPMC_SHM_FS_AFS_MAGIC = 0x5346414f,
  MPMC_SHM_FS_CEPH_MAGIC = 0x00c36400,
  MPMC_SHM_FS_CODA_MAGIC = 0x73757245,
  MPMC_SHM_FS_NCP_MAGIC = 0x0000564c,
  MPMC_SHM_FS_LUSTRE_MAGIC = 0x0bd00bd0,
  MPMC_SHM_FS_GPFS2_MAGIC = 0x47504653,
  MPMC_SHM_FS_OCFS2_MAGIC = 0x7461636f,
  MPMC_SHM_FS_FUSE_MAGIC = 0x65735546,
  MPMC_SHM_FS_FUSE_CTL_MAGIC = 0x65735543,
  MPMC_SHM_FS_EXT_MAGIC = 0x0000ef53,
  MPMC_SHM_FS_XFS_MAGIC = 0x58465342,
  MPMC_SHM_FS_TMPFS_MAGIC = 0x01021994,
  MPMC_SHM_FS_JFS_MAGIC = 0x3153464a,
  MPMC_SHM_FS_REISERFS_MAGIC = 0x52654973,
  MPMC_SHM_FS_NILFS_MAGIC = 0x00003434,
  MPMC_SHM_FS_OVERLAYFS_MAGIC = 0x794c7630,
  MPMC_SHM_FS_SQUASHFS_MAGIC = 0x73717368,
  MPMC_SHM_FS_ZFS_MAGIC = 0x2fc12fc1,
  MPMC_SHM_FS_HFS_MAGIC = 0x00004244,
  MPMC_SHM_FS_HFSPLUS_MAGIC = 0x0000482b
};

// NOLINTNEXTLINE(cppcoreguidelines-macro-usage, modernize-macro-to-enum, cppcoreguidelines-macro-to-enum): the value exceeds INT_MAX and a C11 enumerator cannot hold it
#define MPMC_SHM_FS_CIFS_MAGIC UINT32_C(0xff534d42)
// NOLINTNEXTLINE(cppcoreguidelines-macro-usage, modernize-macro-to-enum, cppcoreguidelines-macro-to-enum): the value exceeds INT_MAX and a C11 enumerator cannot hold it
#define MPMC_SHM_FS_BTRFS_MAGIC UINT32_C(0x9123683e)
// NOLINTNEXTLINE(cppcoreguidelines-macro-usage, modernize-macro-to-enum, cppcoreguidelines-macro-to-enum): the value exceeds INT_MAX and a C11 enumerator cannot hold it
#define MPMC_SHM_FS_RAMFS_MAGIC UINT32_C(0x858458f6)
// NOLINTNEXTLINE(cppcoreguidelines-macro-usage, modernize-macro-to-enum, cppcoreguidelines-macro-to-enum): the value exceeds INT_MAX and a C11 enumerator cannot hold it
#define MPMC_SHM_FS_F2FS_MAGIC UINT32_C(0xf2f52010)

/* Boot-ID sample buffer: one full ID plus slack for trailing whitespace. */
enum { MPMC_SHM_BOOT_ID_MAX = 64U };

enum {
  MPMC_SHM_NONCE_BYTES = 16U,
  MPMC_SHM_WORD_BYTES = 8U,
  MPMC_SHM_CACHE_LINE_BYTES = 64U,
  MPMC_SHM_RECOVERY_WITNESS_BYTES = 64U,
  MPMC_SHM_LIVE_RECORD_BYTES = 64U,
  MPMC_SHM_NAME_KEY_BYTES = 32U,
  MPMC_SHM_NAME_SHM_BYTES = 40U,
  MPMC_SHM_NAME_SIDECAR_BYTES = 64U,
  MPMC_SHM_PREFIX_ANCHOR_OFFSET = 224U,
  MPMC_SHM_PREFIX_LIVE_OFFSET = 240U,
  MPMC_SHM_PREFIX_GENERATION_OFFSET = 256U,
  MPMC_SHM_PREFIX_RESERVED_OFFSET = 288U,
  MPMC_SHM_RECOVERY_CHECKSUM_OFFSET = 56U,
  MPMC_SHM_LIVE_RESERVED_BYTES = 24U,
  MPMC_SHM_HEADER_REMOVED_OFFSET = 384U,
  MPMC_SHM_MS_PER_SECOND = 1000U,
  MPMC_SHM_NS_PER_MS = 1000000U,
  MPMC_SHM_BITS_PER_BYTE = 8U,
  MPMC_SHM_KERNEL_ABI_SHIFT = 28U,
  MPMC_SHM_DEFAULT_MAP_BYTES = 4096U,
  MPMC_SHM_MIN_MAP_BYTES = 1024U,
  MPMC_SHM_MAP_RETRIES = 8U,
  MPMC_SHM_MAP_MAX_SHIFT = 20U,
  MPMC_SHM_MODE_GROUP_OTHER_MASK = 0077U,
  MPMC_SHM_MODE_PRIVATE_DIR = 0700U,
  MPMC_SHM_MODE_PRIVATE_FILE = 0600U,
  MPMC_SHM_DISCRIMINATOR_BYTES = 160U,
  MPMC_SHM_U64_HIGH_BIT = 63U
};

/* Bounded cold-path waits.  The last close is deliberately short. */
enum {
  MPMC_SHM_CONNECT_LOCK_MS = 2000,
  MPMC_SHM_ANCHOR_LOCK_MS = 2000U,
  MPMC_SHM_REMOVE_LOCK_MS = 2000U,
  MPMC_SHM_CLOSE_LOCK_MS = 4U,
  MPMC_SHM_SIDECAR_RETRIES = 4U,
  /* Bounded retry for a short/zero .live record observed by a reader. */
  MPMC_SHM_LIVE_RECORD_RETRY_MS = 50U
};

enum {
  MPMC_SHM_LIVE_CREATING = 1U,
  MPMC_SHM_LIVE_COMMITTED = 2U,
  MPMC_SHM_LIVE_ROLLED_BACK = 3U,
  MPMC_SHM_LIVE_REMOVED = 4U
};

/* The frozen ownership prefix.  Its offset and field layout must never
 * change; a future version may append fields only inside the reserved tail
 * after updating the prefix version decoder explicitly. */
typedef struct mpmc_shm_prefix {
  uint64_t magic;                  /* +0, published last with a release store */
  uint32_t version;                /* +8 */
  uint32_t prefix_bytes;           /* +12 */
  uint32_t name_len;               /* +16 */
  uint32_t flags;                  /* +20 */
  uint8_t name[MPMC_SHM_NAME_MAX]; /* +24 */
  uint8_t anchor_nonce[MPMC_SHM_NONCE_BYTES]; /* +224 */
  uint8_t live_nonce[MPMC_SHM_NONCE_BYTES];   /* +240 */
  uint8_t generation[MPMC_SHM_NONCE_BYTES];   /* +256 */
  uint64_t total_bytes;                       /* +272 */
  uint64_t header_bytes;                      /* +280 */
  uint8_t reserved[MPMC_SHM_PREFIX_BYTES -
                   MPMC_SHM_PREFIX_RESERVED_OFFSET]; /* +288 */
} mpmc_shm_prefix;

/* The versioned channel header, always at +MPMC_SHM_HEADER_OFFSET. */
typedef struct mpmc_shm_header {
  uint64_t magic;                             /* +0, published last */
  uint32_t version;                           /* +8 */
  uint32_t abi;                               /* +12 */
  uint32_t kernel_abi;                        /* +16 */
  uint32_t mode_flags;                        /* +20 */
  uint32_t header_bytes;                      /* +24 */
  uint32_t name_len;                          /* +28 */
  uint64_t total_bytes;                       /* +32 */
  uint64_t slots;                             /* +40 */
  uint64_t slot_size;                         /* +48 */
  uint64_t slot_stride;                       /* +56 */
  uint64_t data_off;                          /* +64 */
  uint64_t dataq_off;                         /* +72 */
  uint64_t freeq_off;                         /* +80 */
  uint64_t dataq_bytes;                       /* +88 */
  uint64_t freeq_bytes;                       /* +96 */
  uint8_t generation[MPMC_SHM_NONCE_BYTES];   /* +104 */
  uint8_t anchor_nonce[MPMC_SHM_NONCE_BYTES]; /* +120 */
  uint8_t live_nonce[MPMC_SHM_NONCE_BYTES];   /* +136 */
  uint64_t creator_epoch;                     /* +152 */
  uint64_t atomic_abi;                        /* +160 */
  uint8_t name[MPMC_SHM_NAME_MAX];            /* +168..+368 */
  uint64_t kernel_abi64; /* +368, full generated-kernel fingerprint */
  uint8_t pad0[MPMC_SHM_WORD_BYTES];       /* +376..+384 */
  MPMC_ALIGNAS(64) uint64_t removed;       /* +384, own cache line */
  uint8_t pad1[MPMC_SHM_CACHE_LINE_BYTES]; /* +392..+456 */
} mpmc_shm_header;

static_assert(sizeof(mpmc_shm_prefix) == MPMC_SHM_PREFIX_BYTES,
              "prefix size is frozen");
static_assert(offsetof(mpmc_shm_prefix, anchor_nonce) ==
                  MPMC_SHM_PREFIX_ANCHOR_OFFSET,
              "prefix anchor nonce offset");
static_assert(offsetof(mpmc_shm_prefix, live_nonce) ==
                  MPMC_SHM_PREFIX_LIVE_OFFSET,
              "prefix live nonce offset");
static_assert(offsetof(mpmc_shm_prefix, generation) ==
                  MPMC_SHM_PREFIX_GENERATION_OFFSET,
              "prefix generation offset");

/* A pre-prefix object carries this object-bound witness in the reserved
 * first page after the prefix/header.  It is published before the prefix
 * commit, so committing the prefix cannot destroy it.  recover accepts only
 * an exact witness match; an absent, foreign, or mismatched witness is never
 * unlinked. */
typedef struct mpmc_shm_recovery_witness {
  uint64_t magic;                             /* +0 */
  uint32_t version;                           /* +8 */
  uint32_t reserved0;                         /* +12 */
  uint8_t live_nonce[MPMC_SHM_NONCE_BYTES];   /* +16 */
  uint8_t anchor_nonce[MPMC_SHM_NONCE_BYTES]; /* +32 */
  uint64_t name_hash;                         /* +48 */
  uint64_t checksum;                          /* +56 */
} mpmc_shm_recovery_witness;

static_assert(sizeof(mpmc_shm_recovery_witness) ==
                  MPMC_SHM_RECOVERY_WITNESS_BYTES,
              "recovery witness is 64 bytes");
static_assert(offsetof(mpmc_shm_recovery_witness, checksum) ==
                  MPMC_SHM_RECOVERY_CHECKSUM_OFFSET,
              "recovery witness checksum offset");
static_assert(MPMC_SHM_RECOVERY_OFFSET >=
                  MPMC_SHM_HEADER_OFFSET + sizeof(mpmc_shm_header),
              "recovery witness must follow the header");
static_assert(MPMC_SHM_RECOVERY_OFFSET + sizeof(mpmc_shm_recovery_witness) <=
                  MPMC_SHM_HEADER_BYTES,
              "recovery witness must stay in the reserved first page");
static_assert(offsetof(mpmc_shm_header, removed) ==
                  MPMC_SHM_HEADER_REMOVED_OFFSET,
              "removed must start its own cache line");
static_assert(sizeof(mpmc_shm_header) <=
                  MPMC_SHM_HEADER_BYTES - MPMC_SHM_HEADER_OFFSET,
              "header must fit before the data region");
static_assert(MPMC_SHM_HEADER_BYTES % MPMC_SHM_SLOT_ALIGN == 0,
              "header extent must preserve slot alignment");
static_assert(MPMC_SHM_DATA_OFFSET % MPMC_SHM_SLOT_ALIGN == 0,
              "data offset must be slot-aligned");
static_assert(MPMC_SHM_GUARD_BYTES % MPMC_SHM_SLOT_ALIGN == 0,
              "guard must preserve alignment");
static_assert(MPMC_SHM_DATA_OFFSET >= MPMC_SHM_HEADER_BYTES,
              "header must precede data");

/* The persistent .live sidecar record. */
typedef struct mpmc_shm_live_record {
  uint8_t nonce[MPMC_SHM_NONCE_BYTES];            /* +0 */
  uint32_t state;                                 /* +16 */
  uint32_t reserved0;                             /* +20 */
  uint64_t name_hash;                             /* +24 */
  uint64_t checksum;                              /* +32 */
  uint8_t reserved[MPMC_SHM_LIVE_RESERVED_BYTES]; /* +40 */
} mpmc_shm_live_record;

static_assert(sizeof(mpmc_shm_live_record) == MPMC_SHM_LIVE_RECORD_BYTES,
              "live record is 64 bytes");

typedef struct mpmc_shm_layout {
  uint64_t slots;
  uint64_t slot_size;
  uint64_t slot_stride;
  uint64_t data_off;
  uint64_t dataq_off;
  uint64_t freeq_off;
  uint64_t dataq_bytes;
  uint64_t freeq_bytes;
  uint64_t total_bytes;
} mpmc_shm_layout;

typedef struct mpmc_shm_names {
  uint64_t public_hash;
  uint64_t scope_hash;
  char key[MPMC_SHM_NAME_KEY_BYTES];
  char shm[MPMC_SHM_NAME_SHM_BYTES];      /* "/m<uid-hex><hash-hex>" */
  char lock[MPMC_SHM_NAME_SIDECAR_BYTES]; /* "<key>.lock" beside the anchor */
  char live[MPMC_SHM_NAME_SIDECAR_BYTES]; /* "<key>.live" beside the anchor */
} mpmc_shm_names;

typedef struct mpmc_shm_anchor_info {
  char dir_path[MPMC_SHM_PATH_MAX];
  char anchor_path[MPMC_SHM_PATH_MAX];
  uint8_t nonce[MPMC_SHM_NONCE_BYTES];
  // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <sys/types.h> to dev_t
  dev_t dir_dev;
  // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <sys/types.h> to ino_t
  ino_t dir_ino;
  dev_t anchor_dev;
  ino_t anchor_ino;
} mpmc_shm_anchor_info;

struct mpmc_shm {
  uint64_t magic;
  uint8_t *base;
  uint64_t map_bytes;
  mpmc_shm_header *header;
  mpmc_queue *dataq;
  mpmc_queue *freeq;
  uint8_t *data;
  uint64_t slots;
  uint64_t slot_size;
  uint64_t slot_stride;
  uint64_t mask;
  uint64_t limit;
  uint64_t epoch;
  int live_fd;
  char dir_path[MPMC_SHM_PATH_MAX];
  char lock_name[MPMC_SHM_NAME_SIDECAR_BYTES];
  char live_name[MPMC_SHM_NAME_SIDECAR_BYTES];
  char shm_name[MPMC_SHM_NAME_SHM_BYTES];
  uint8_t generation[MPMC_SHM_NONCE_BYTES];
  uint8_t anchor_nonce[MPMC_SHM_NONCE_BYTES];
  uint8_t live_nonce[MPMC_SHM_NONCE_BYTES];
  /* Identity captured when the handle was created/attached.  Last close and
   * remove must not act on a different inode now reachable at the same name. */
  dev_t dir_dev;
  ino_t dir_ino;
  dev_t anchor_dev;
  ino_t anchor_ino;
  dev_t live_dev;
  ino_t live_ino;
  dev_t shm_dev;
  ino_t shm_ino;
};

/* ------------------------------------------------------------------------- */
/* Small utilities                                                           */
/* ------------------------------------------------------------------------- */

static uint64_t mpmc_shm_now_ms(void) {
  struct timespec wait_time;
  // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <time.h> to CLOCK_MONOTONIC
  if (clock_gettime(CLOCK_MONOTONIC, &wait_time) != 0) {
    return 0;
  }
  return (uint64_t)wait_time.tv_sec * UINT64_C(1000) +
         (uint64_t)(wait_time.tv_nsec / MPMC_SHM_NS_PER_MS);
}

static void mpmc_shm_sleep_ms(unsigned milliseconds) {
  struct timespec wait_time;
  wait_time.tv_sec = (time_t)(milliseconds / MPMC_SHM_MS_PER_SECOND);
  wait_time.tv_nsec =
      (long)(milliseconds % MPMC_SHM_MS_PER_SECOND) * MPMC_SHM_NS_PER_MS;
  /* A signal may shorten the sleep.  The bounded lock loop rechecks its
   * deadline, so there is no benefit in restarting an interrupted sleep
   * forever. */
  // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <time.h> to nanosleep
  (void)nanosleep(&wait_time, NULL);
}

#ifdef MPMC_SHM_TESTING
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables): test seam and process-lifetime state must be mutable
static int mpmc_shm_test_crash_armed = MPMC_SHM_TEST_CRASH_NONE;
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables): test seam and process-lifetime state must be mutable
static int mpmc_shm_test_shm_open_eexist = 0;
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables): test seam and process-lifetime state must be mutable
static int mpmc_shm_test_fallocate_failure = 0;

/* A hook armed by a test terminates the process immediately.  The kernel
 * drops every descriptor and flock, which models the abrupt creator death at
 * exactly this point in the cold path. */
static void mpmc_shm_test_hook(int point) {
  if (mpmc_shm_test_crash_armed == point) {
    _exit(MPMC_SHM_TEST_CRASH_EXIT_BASE + point);
  }
}

static int mpmc_shm_test_fallocate_should_fail(void) {
  return mpmc_shm_test_fallocate_failure != 0;
}
#else
#define mpmc_shm_test_hook(point) ((void)0)
#define mpmc_shm_test_fallocate_should_fail() (0)
#endif

static uint64_t mpmc_shm_align_up(uint64_t value, uint64_t alignment) {
  return (value + alignment - 1) & ~(alignment - 1);
}

static int mpmc_shm_add_u64(uint64_t left, uint64_t right, uint64_t *out) {
  if (left > UINT64_MAX - right) {
    return 0;
  }
  *out = left + right;
  return 1;
}

static int mpmc_shm_mul_u64(uint64_t left, uint64_t right, uint64_t *out) {
  if (left != 0 && right > UINT64_MAX / left) {
    return 0;
  }
  *out = left * right;
  return 1;
}

static int mpmc_shm_random_bytes(void *out, size_t len) {
  uint8_t *bytes = (uint8_t *)out;
  // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <fcntl.h> to open
  int descriptor = open("/dev/urandom", O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
  if (descriptor < 0) {
    return 0;
  }
  while (len != 0) {
    // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <sys/types.h> to ssize_t
    ssize_t count = read(descriptor, bytes, len);
    if (count < 0) {
      if (errno == EINTR) {
        continue;
      }
      close(descriptor);
      return 0;
    }
    if (count == 0) {
      close(descriptor);
      return 0;
    }
    bytes += (size_t)count;
    len -= (size_t)count;
  }
  close(descriptor);
  return 1;
}

static int mpmc_shm_nonce_is_zero(const uint8_t nonce[MPMC_SHM_NONCE_BYTES]) {
  uint8_t acc = 0;
  for (size_t i = 0; i < MPMC_SHM_NONCE_BYTES; ++i) {
    acc |= nonce[i];
  }
  return acc == 0;
}

/* FNV-1a 64.  The byte sequence is part of the cross-language namespace
 * contract: name bytes, uid as 8 little-endian bytes, anchor path bytes,
 * and the namespace discriminator bytes.
 * TODO(cross-language): publish golden name/hash/ABI vectors for C++, Rust,
 * and the layout model before freezing the ABI. */
typedef struct mpmc_shm_hash {
  uint64_t value;
} mpmc_shm_hash;

static mpmc_shm_hash mpmc_shm_fnv_init(void) {
  return (mpmc_shm_hash){UINT64_C(14695981039346656037)};
}

static mpmc_shm_hash mpmc_shm_fnv_bytes(mpmc_shm_hash hash, const void *data,
                                        size_t len) {
  const uint8_t *bytes = (const uint8_t *)data;
  for (size_t i = 0; i < len; ++i) {
    hash.value ^= (uint64_t)bytes[i];
    hash.value *= UINT64_C(1099511628211);
  }
  return hash;
}

static mpmc_shm_hash mpmc_shm_fnv_u64(mpmc_shm_hash hash, uint64_t value) {
  uint8_t bytes[MPMC_SHM_WORD_BYTES];
  for (unsigned i = 0; i < MPMC_SHM_WORD_BYTES; ++i) {
    bytes[i] = (uint8_t)(value >> (MPMC_SHM_BITS_PER_BYTE * i));
  }
  return mpmc_shm_fnv_bytes(hash, bytes, sizeof(bytes));
}

static mpmc_shm_hash mpmc_shm_fnv_u32(mpmc_shm_hash hash, uint32_t value) {
  uint8_t bytes[4];
  for (unsigned i = 0; i < 4; ++i) {
    bytes[i] = (uint8_t)(value >> (MPMC_SHM_BITS_PER_BYTE * i));
  }
  return mpmc_shm_fnv_bytes(hash, bytes, sizeof(bytes));
}

/*
 * Canonical kernel/layout ABI inputs.  The sequence is fixed and
 * little-endian:
 *
 *   1. ASCII "mpmc-shm-kernel-abi-v1" (no terminator)
 *   2. u64 MPMC_GENERATED_KERNEL_ABI_DIGEST (compatibility digest)
 *   3. u32 MPMC_VERSION, u32 MPMC_ABI_TAG
 *   4. u64 MPMC_HEADER_BYTES, MPMC_SLOT_BYTES, sizeof(mpmc_cell),
 *      alignof(mpmc_cell), sizeof(mpmc_slot), alignof(mpmc_slot)
 *   5. u64 offsetof(mpmc_queue, magic), version, cell_bytes, capacity, mask,
 *      limit, slot_bytes, header_bytes, abi_tag, write_index, read_index,
 *      followed by sizeof(mpmc_queue)
 *   6. u64 descriptor slot bits and slot mask
 *   7. u64 prefix version, prefix bytes, header offset, header bytes, data
 *      offset, guard bytes, slot alignment, and the offsets of the header
 *      fields that carry identity/state
 *
 * The atomic backend is deliberately not in this hash; it is the separate
 * `atomic_abi` compatibility bitset.  The 32-bit header field is the top
 * four bits (MPMC_SHM_KERNEL_ABI_SCHEME) plus the low 28 hash bits.
 */
static uint64_t mpmc_shm_kernel_abi_hash(void) {
  static const char domain[] = "mpmc-shm-kernel-abi-v1";
  mpmc_shm_hash hash =
      mpmc_shm_fnv_bytes(mpmc_shm_fnv_init(), domain, sizeof(domain) - 1);
  hash = mpmc_shm_fnv_u64(hash, MPMC_GENERATED_KERNEL_ABI_DIGEST);
  hash = mpmc_shm_fnv_u32(hash, MPMC_VERSION);
  hash = mpmc_shm_fnv_u32(hash, MPMC_ABI_TAG);
  hash = mpmc_shm_fnv_u64(hash, MPMC_HEADER_BYTES);
  hash = mpmc_shm_fnv_u64(hash, MPMC_SLOT_BYTES);
  hash = mpmc_shm_fnv_u64(hash, (uint64_t)sizeof(mpmc_cell));
  hash = mpmc_shm_fnv_u64(hash, (uint64_t)MPMC_ALIGNOF(mpmc_cell));
  hash = mpmc_shm_fnv_u64(hash, (uint64_t)sizeof(mpmc_slot));
  hash = mpmc_shm_fnv_u64(hash, (uint64_t)MPMC_ALIGNOF(mpmc_slot));
  hash = mpmc_shm_fnv_u64(hash, (uint64_t)offsetof(struct mpmc_queue, magic));
  hash = mpmc_shm_fnv_u64(hash, (uint64_t)offsetof(struct mpmc_queue, version));
  hash =
      mpmc_shm_fnv_u64(hash, (uint64_t)offsetof(struct mpmc_queue, cell_bytes));
  hash =
      mpmc_shm_fnv_u64(hash, (uint64_t)offsetof(struct mpmc_queue, capacity));
  hash = mpmc_shm_fnv_u64(hash, (uint64_t)offsetof(struct mpmc_queue, mask));
  hash = mpmc_shm_fnv_u64(hash, (uint64_t)offsetof(struct mpmc_queue, limit));
  hash =
      mpmc_shm_fnv_u64(hash, (uint64_t)offsetof(struct mpmc_queue, slot_bytes));
  hash = mpmc_shm_fnv_u64(hash,
                          (uint64_t)offsetof(struct mpmc_queue, header_bytes));
  hash = mpmc_shm_fnv_u64(hash, (uint64_t)offsetof(struct mpmc_queue, abi_tag));
  hash = mpmc_shm_fnv_u64(hash,
                          (uint64_t)offsetof(struct mpmc_queue, write_index));
  hash =
      mpmc_shm_fnv_u64(hash, (uint64_t)offsetof(struct mpmc_queue, read_index));
  hash = mpmc_shm_fnv_u64(hash, (uint64_t)sizeof(struct mpmc_queue));
  hash = mpmc_shm_fnv_u64(hash, MPMC_SHM_DESCRIPTOR_SLOT_BITS);
  hash = mpmc_shm_fnv_u64(hash, MPMC_SHM_DESCRIPTOR_SLOT_MASK);
  hash = mpmc_shm_fnv_u64(hash, MPMC_SHM_PREFIX_VERSION);
  hash = mpmc_shm_fnv_u64(hash, MPMC_SHM_PREFIX_BYTES);
  hash = mpmc_shm_fnv_u64(hash, MPMC_SHM_HEADER_OFFSET);
  hash = mpmc_shm_fnv_u64(hash, MPMC_SHM_HEADER_BYTES);
  hash = mpmc_shm_fnv_u64(hash, MPMC_SHM_DATA_OFFSET);
  hash = mpmc_shm_fnv_u64(hash, MPMC_SHM_GUARD_BYTES);
  hash = mpmc_shm_fnv_u64(hash, MPMC_SHM_SLOT_ALIGN);
  hash = mpmc_shm_fnv_u64(hash, (uint64_t)offsetof(mpmc_shm_header, magic));
  hash = mpmc_shm_fnv_u64(hash, (uint64_t)offsetof(mpmc_shm_header, version));
  hash = mpmc_shm_fnv_u64(hash, (uint64_t)offsetof(mpmc_shm_header, abi));
  hash =
      mpmc_shm_fnv_u64(hash, (uint64_t)offsetof(mpmc_shm_header, kernel_abi));
  hash =
      mpmc_shm_fnv_u64(hash, (uint64_t)offsetof(mpmc_shm_header, kernel_abi64));
  hash = mpmc_shm_fnv_u64(hash, (uint64_t)offsetof(mpmc_shm_header, removed));
  return hash.value;
}

uint64_t mpmc_shm_kernel_abi64(void) { return mpmc_shm_kernel_abi_hash(); }

uint32_t mpmc_shm_kernel_abi(void) {
  const uint64_t hash = mpmc_shm_kernel_abi_hash();
  return ((uint32_t)MPMC_SHM_KERNEL_ABI_SCHEME
          << (unsigned)MPMC_SHM_KERNEL_ABI_SHIFT) |
         (uint32_t)(hash & UINT64_C(0x0fffffff));
}

uint64_t mpmc_shm_atomic_abi(void) { return MPMC_SHM_ATOMIC_ABI; }

mpmc_shm_atomic_backend mpmc_shm_atomic_backend_class(void) {
  if (!mpmc_cell_lock_free()) {
    return MPMC_SHM_ATOMIC_BACKEND_UNAVAILABLE;
  }
#if defined(MPMC_ATOMIC_BACKEND_X86_64_CMPXCHG16B)
  return MPMC_SHM_ATOMIC_BACKEND_X86_64_CMPXCHG16B;
#elif defined(MPMC_ATOMIC_BACKEND_ARM64_LSE)
  return MPMC_SHM_ATOMIC_BACKEND_ARM64_LSE;
#elif defined(MPMC_ATOMIC_BACKEND_ARM64_BASELINE)
  return MPMC_SHM_ATOMIC_BACKEND_ARM64_LLSC_EXPERIMENTAL;
#else
  return MPMC_SHM_ATOMIC_BACKEND_UNAVAILABLE;
#endif
}

static uint64_t mpmc_shm_public_name_hash(const char *name) {
  return mpmc_shm_fnv_bytes(mpmc_shm_fnv_init(), name, strlen(name)).value;
}

static uint64_t mpmc_shm_live_checksum(const mpmc_shm_live_record *rec) {
  return mpmc_shm_fnv_bytes(mpmc_shm_fnv_init(), rec,
                            offsetof(mpmc_shm_live_record, checksum))
      .value;
}

static int mpmc_shm_live_record_valid(const mpmc_shm_live_record *rec) {
  if (rec->state < MPMC_SHM_LIVE_CREATING ||
      rec->state > MPMC_SHM_LIVE_REMOVED) {
    return 0;
  }
  return rec->checksum == mpmc_shm_live_checksum(rec);
}

typedef struct live_record_fields {
  uint32_t state;
  uint64_t name_hash;
} live_record_fields;

static void mpmc_shm_live_record_set(mpmc_shm_live_record *rec,
                                     const uint8_t nonce[MPMC_SHM_NONCE_BYTES],
                                     live_record_fields fields) {
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
  memset(rec, 0, sizeof(*rec));
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
  memcpy(rec->nonce, nonce, MPMC_SHM_NONCE_BYTES);
  rec->state = fields.state;
  rec->name_hash = fields.name_hash;
  rec->checksum = mpmc_shm_live_checksum(rec);
}

static uint64_t
mpmc_shm_recovery_checksum(const mpmc_shm_recovery_witness *witness) {
  return mpmc_shm_fnv_bytes(mpmc_shm_fnv_init(), witness,
                            offsetof(mpmc_shm_recovery_witness, checksum))
      .value;
}

static void
mpmc_shm_recovery_witness_set(mpmc_shm_recovery_witness *witness,
                              const uint8_t live_nonce[MPMC_SHM_NONCE_BYTES],
                              const uint8_t anchor_nonce[MPMC_SHM_NONCE_BYTES],
                              uint64_t name_hash) {
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
  memset(witness, 0, sizeof(*witness));
  witness->magic = MPMC_SHM_RECOVERY_MAGIC;
  witness->version = MPMC_SHM_RECOVERY_VERSION;
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
  memcpy(witness->live_nonce, live_nonce, MPMC_SHM_NONCE_BYTES);
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
  memcpy(witness->anchor_nonce, anchor_nonce, MPMC_SHM_NONCE_BYTES);
  witness->name_hash = name_hash;
  witness->checksum = mpmc_shm_recovery_checksum(witness);
}

static int
mpmc_shm_recovery_witness_valid(const mpmc_shm_recovery_witness *witness) {
  return witness->magic == MPMC_SHM_RECOVERY_MAGIC &&
         witness->version == MPMC_SHM_RECOVERY_VERSION &&
         witness->checksum == mpmc_shm_recovery_checksum(witness);
}

static int mpmc_shm_write_recovery_witness(
    int descriptor, const uint8_t live_nonce[MPMC_SHM_NONCE_BYTES],
    const uint8_t anchor_nonce[MPMC_SHM_NONCE_BYTES], uint64_t name_hash) {
  mpmc_shm_recovery_witness witness;
  mpmc_shm_recovery_witness_set(&witness, live_nonce, anchor_nonce, name_hash);
  /* POSIX shm descriptors reject pwrite on macOS (ESPIPE).  The object has
   * already been truncated and the first page reserved, so publish the
   * witness through a shared mapping.  It lives after the prefix and header
   * struct, so committing the prefix cannot destroy it. */
  size_t map_bytes = MPMC_SHM_RECOVERY_OFFSET + sizeof(witness);
  void *map =
      mmap(NULL, map_bytes, PROT_READ | PROT_WRITE, MAP_SHARED, descriptor, 0);
  if (map == MAP_FAILED) {
    return 0;
  }
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
  memcpy((uint8_t *)map + MPMC_SHM_RECOVERY_OFFSET, &witness, sizeof(witness));
  (void)munmap(map, map_bytes);
  return 1;
}

static int mpmc_shm_status_from_errno(int error) {
  switch (error) {
  case 0:
    return MPMC_SHM_OK;
  case ENOENT:
    return MPMC_SHM_NOT_FOUND;
  case EEXIST:
    return MPMC_SHM_NAME_COLLISION;
  case EACCES:
  case EPERM:
    return MPMC_SHM_PERMISSION;
  case ENOSPC:
#ifdef EDQUOT
  case EDQUOT:
#endif
  case ENOMEM:
    return MPMC_SHM_NO_SPACE;
  case ENAMETOOLONG:
    return MPMC_SHM_INVALID_NAME;
  case ETIMEDOUT:
    return MPMC_SHM_TIMEOUT;
  case EWOULDBLOCK:
#if EAGAIN != EWOULDBLOCK
  case EAGAIN:
#endif
    return MPMC_SHM_BUSY;
#ifdef ENOTSUP
  case ENOTSUP:
#endif
#if defined(EOPNOTSUPP) && (!defined(ENOTSUP) || EOPNOTSUPP != ENOTSUP)
  case EOPNOTSUPP:
#endif
  case ENOSYS:
    return MPMC_SHM_UNSUPPORTED;
  default:
    return MPMC_SHM_IO;
  }
}

static mpmc_shm_status mpmc_shm_validate_name(const char *name) {
  if (name == NULL) {
    return MPMC_SHM_INVALID_NAME;
  }
  size_t len = 0;
  while (len <= MPMC_SHM_NAME_MAX && name[len] != '\0') {
    if (name[len] == '/') {
      return MPMC_SHM_INVALID_NAME;
    }
    ++len;
  }
  if (len == 0 || len > MPMC_SHM_NAME_MAX) {
    return MPMC_SHM_INVALID_NAME;
  }
  if ((len == 1 && name[0] == '.') ||
      (len == 2 && name[0] == '.' && name[1] == '.')) {
    return MPMC_SHM_INVALID_NAME;
  }
  return MPMC_SHM_OK;
}

static mpmc_shm_status mpmc_shm_compute_layout(uint64_t slots,
                                               uint64_t slot_size,
                                               mpmc_shm_layout *layout) {
  if (layout == NULL || slots < 2 || slots > MPMC_SHM_MAX_SLOTS ||
      (slots & (slots - 1)) != 0 || slot_size < 1 ||
      slot_size > MPMC_SHM_MAX_SLOT_SIZE) {
    return MPMC_SHM_INVALID_CONFIG;
  }

  mpmc_shm_layout computed;
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
  memset(&computed, 0, sizeof(computed));
  computed.slots = slots;
  computed.slot_size = slot_size;
  computed.slot_stride = mpmc_shm_align_up(slot_size, MPMC_SHM_SLOT_ALIGN);
  if (computed.slot_stride < slot_size) {
    return MPMC_SHM_INVALID_CONFIG;
  }
  computed.data_off = MPMC_SHM_DATA_OFFSET;

  uint64_t data_bytes = 0;
  if (!mpmc_shm_mul_u64(slots, computed.slot_stride, &data_bytes)) {
    return MPMC_SHM_INVALID_CONFIG;
  }
  uint64_t data_end = 0;
  if (!mpmc_shm_add_u64(computed.data_off, data_bytes, &data_end)) {
    return MPMC_SHM_INVALID_CONFIG;
  }
  computed.dataq_off = mpmc_shm_align_up(data_end, MPMC_SHM_SLOT_ALIGN);
  if (computed.dataq_off < data_end ||
      !mpmc_shm_add_u64(computed.dataq_off, MPMC_SHM_GUARD_BYTES,
                        &computed.dataq_off)) {
    return MPMC_SHM_INVALID_CONFIG;
  }

  uint64_t queue_cells = 0;
  size_t queue_bytes = mpmc_queue_bytes(slots);
  if (queue_bytes == 0 ||
      !mpmc_shm_mul_u64(slots, MPMC_SLOT_BYTES, &queue_cells) ||
      !mpmc_shm_add_u64(MPMC_HEADER_BYTES, queue_cells,
                        &computed.dataq_bytes) ||
      computed.dataq_bytes != (uint64_t)queue_bytes) {
    return MPMC_SHM_INVALID_CONFIG;
  }
  computed.freeq_bytes = computed.dataq_bytes;

  uint64_t dataq_end = 0;
  if (!mpmc_shm_add_u64(computed.dataq_off, computed.dataq_bytes, &dataq_end)) {
    return MPMC_SHM_INVALID_CONFIG;
  }
  computed.freeq_off = mpmc_shm_align_up(dataq_end, MPMC_SHM_SLOT_ALIGN);
  if (computed.freeq_off < dataq_end ||
      !mpmc_shm_add_u64(computed.freeq_off, MPMC_SHM_GUARD_BYTES,
                        &computed.freeq_off)) {
    return MPMC_SHM_INVALID_CONFIG;
  }
  if (!mpmc_shm_add_u64(computed.freeq_off, computed.freeq_bytes,
                        &computed.total_bytes)) {
    return MPMC_SHM_INVALID_CONFIG;
  }
  if (computed.total_bytes > MPMC_SHM_MAX_BYTES ||
      computed.total_bytes > (uint64_t)INT64_MAX) {
    return MPMC_SHM_INVALID_CONFIG;
  }
#if SIZE_MAX < UINT64_MAX
  if (computed.total_bytes > (uint64_t)SIZE_MAX) {
    return MPMC_SHM_INVALID_CONFIG;
  }
#endif
  /* Each queue instance must be exactly addressable with the handles'
   * 128-byte slot stride and must fit in the checked extent. */
  if (computed.dataq_off + computed.dataq_bytes > computed.freeq_off ||
      computed.freeq_off + computed.freeq_bytes > computed.total_bytes) {
    return MPMC_SHM_INVALID_CONFIG;
  }
  *layout = computed;
  return MPMC_SHM_OK;
}

static mpmc_shm_status mpmc_shm_validate_config(const mpmc_shm_config *config,
                                                mpmc_shm_layout *layout) {
  if (config == NULL ||
      config->size < (uint32_t)(offsetof(mpmc_shm_config, slot_size) +
                                sizeof(config->slot_size))) {
    return MPMC_SHM_INVALID_CONFIG;
  }
  if (config->peers == MPMC_SHM_PEERS_NONE) {
    return MPMC_SHM_TRUST_NOT_DECLARED;
  }
  if (config->peers != MPMC_SHM_PEERS_SAME_UID) {
    return MPMC_SHM_INVALID_CONFIG;
  }
  return mpmc_shm_compute_layout(config->slots, config->slot_size, layout);
}

/* ------------------------------------------------------------------------- */
/* Persistent anchor, namespace discriminator, and sidecars                  */
/* ------------------------------------------------------------------------- */

static int mpmc_shm_home_directory(char *out, size_t cap) {
  struct passwd password_entry;
  struct passwd *result = NULL;
  long hint = sysconf(_SC_GETPW_R_SIZE_MAX);
  size_t size = hint > 0 ? (size_t)hint : MPMC_SHM_DEFAULT_MAP_BYTES;
  if (size < MPMC_SHM_MIN_MAP_BYTES) {
    size = MPMC_SHM_MIN_MAP_BYTES;
  }
  for (unsigned attempt = 0; attempt < MPMC_SHM_MAP_RETRIES; ++attempt) {
    char *buf = (char *)malloc(size);
    if (buf == NULL) {
      return 0;
    }
    int status = getpwuid_r(geteuid(), &password_entry, buf, size, &result);
    if (status == 0 && result != NULL && result->pw_dir != NULL) {
      size_t len = strlen(result->pw_dir);
      if (len == 0 || len >= cap) {
        free(buf);
        return 0;
      }
      // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
      memcpy(out, result->pw_dir, len + 1);
      free(buf);
      return 1;
    }
    free(buf);
    if (status != ERANGE) {
      return 0;
    }
    if (size > (UINT64_C(1) << (unsigned)MPMC_SHM_MAP_MAX_SHIFT)) {
      return 0;
    }
    size *= 2;
  }
  return 0;
}

static int mpmc_shm_dir_is_private(const struct stat *metadata) {
  return S_ISDIR(metadata->st_mode) && metadata->st_uid == geteuid() &&
         ((unsigned)metadata->st_mode &
          (unsigned)MPMC_SHM_MODE_GROUP_OTHER_MASK) == 0 &&
         ((unsigned)metadata->st_mode & (unsigned)MPMC_SHM_MODE_PRIVATE_DIR) ==
             MPMC_SHM_MODE_PRIVATE_DIR;
}

static int mpmc_shm_file_is_private(const struct stat *metadata) {
  return S_ISREG(metadata->st_mode) && metadata->st_uid == geteuid() &&
         metadata->st_nlink == 1 &&
         ((unsigned)metadata->st_mode &
          (unsigned)MPMC_SHM_MODE_GROUP_OTHER_MASK) == 0 &&
         ((unsigned)metadata->st_mode & (unsigned)MPMC_SHM_MODE_PRIVATE_FILE) ==
             MPMC_SHM_MODE_PRIVATE_FILE;
}

/*
 * Coherent shared mmap plus flock is a local-filesystem property.  Linux has
 * no portable "local" statfs bit, so the check recognises common local
 * superblocks explicitly and otherwise requires ST_LOCAL when the
 * platform/libc exposes it.  An unrecognised filesystem is rejected rather
 * than assumed local; network, cluster, and FUSE classes also fail closed.
 * macOS uses MNT_LOCAL.  This is a local-filesystem gate, not a general
 * bind-mount or remote-block-device detector.
 */
static int mpmc_shm_filesystem_is_local(int descriptor) {
#if defined(__APPLE__)
  struct statfs filesystem_status;
  if (fstatfs(descriptor, &filesystem_status) != 0) {
    return 0;
  }
  return (filesystem_status.f_flags & MNT_LOCAL) != 0;
#else
  // NOLINTNEXTLINE(misc-include-cleaner): Linux 18.1.8 glibc header model does not map <sys/vfs.h> to statfs
  struct statfs fs_status;
  // NOLINTNEXTLINE(misc-include-cleaner): Linux 18.1.8 glibc header model does not map <sys/vfs.h> to fstatfs
  if (fstatfs(descriptor, &fs_status) != 0) {
    return 0;
  }
  switch ((unsigned long)fs_status.f_type) {
  /* Network, cluster, and FUSE superblocks: no coherent shared mmap/flock. */
  case MPMC_SHM_FS_NFS_MAGIC:      /* NFS_SUPER_MAGIC */
  case MPMC_SHM_FS_SMB_MAGIC:      /* SMB_SUPER_MAGIC */
  case MPMC_SHM_FS_CIFS_MAGIC:     /* CIFS_MAGIC_NUMBER */
  case MPMC_SHM_FS_V9FS_MAGIC:     /* V9FS_MAGIC (9p) */
  case MPMC_SHM_FS_AFS_MAGIC:      /* AFS_SUPER_MAGIC */
  case MPMC_SHM_FS_CEPH_MAGIC:     /* CEPH_SUPER_MAGIC */
  case MPMC_SHM_FS_CODA_MAGIC:     /* CODA_SUPER_MAGIC */
  case MPMC_SHM_FS_NCP_MAGIC:      /* NCP_SUPER_MAGIC */
  case MPMC_SHM_FS_LUSTRE_MAGIC:   /* LUSTRE_SUPER_MAGIC */
  case MPMC_SHM_FS_GPFS2_MAGIC:    /* GPFS2_SUPER_MAGIC */
  case MPMC_SHM_FS_OCFS2_MAGIC:    /* OCFS2_SUPER_MAGIC */
  case MPMC_SHM_FS_FUSE_MAGIC:     /* FUSE_SUPER_MAGIC */
  case MPMC_SHM_FS_FUSE_CTL_MAGIC: /* FUSE_CTL_SUPER_MAGIC */
    return 0;
  /* Common local superblocks are accepted explicitly. */
  case MPMC_SHM_FS_EXT_MAGIC:       /* EXT2/3/4_SUPER_MAGIC */
  case MPMC_SHM_FS_XFS_MAGIC:       /* XFS_SUPER_MAGIC */
  case MPMC_SHM_FS_BTRFS_MAGIC:     /* BTRFS_SUPER_MAGIC */
  case MPMC_SHM_FS_TMPFS_MAGIC:     /* TMPFS_MAGIC */
  case MPMC_SHM_FS_RAMFS_MAGIC:     /* RAMFS_MAGIC */
  case MPMC_SHM_FS_F2FS_MAGIC:      /* F2FS_SUPER_MAGIC */
  case MPMC_SHM_FS_JFS_MAGIC:       /* JFS_SUPER_MAGIC */
  case MPMC_SHM_FS_REISERFS_MAGIC:  /* REISERFS_SUPER_MAGIC */
  case MPMC_SHM_FS_NILFS_MAGIC:     /* NILFS_SUPER_MAGIC */
  case MPMC_SHM_FS_OVERLAYFS_MAGIC: /* OVERLAYFS_SUPER_MAGIC */
  case MPMC_SHM_FS_SQUASHFS_MAGIC:  /* SQUASHFS_MAGIC */
  case MPMC_SHM_FS_ZFS_MAGIC:       /* ZFS_SUPER_MAGIC */
  case MPMC_SHM_FS_HFS_MAGIC:       /* HFS_SUPER_MAGIC */
  case MPMC_SHM_FS_HFSPLUS_MAGIC:   /* HFSPLUS_SUPER_MAGIC */
    return 1;
  default:
    break;
  }
#if defined(ST_LOCAL)
  return (fs_status.f_flags & ST_LOCAL) != 0;
#else
  /* Unknown filesystem: fail closed.  There is no trustworthy locality
   * evidence on this libc, and flock/mmap coherence is a lifecycle
   * prerequisite. */
  return 0;
#endif
#endif
}

static int mpmc_shm_namespace_discriminator(uint8_t *out, size_t cap,
                                            size_t *out_len) {
#if defined(__APPLE__)
  size_t len = 0;
  if (sysctlbyname("kern.bootsessionuuid", NULL, &len, NULL, 0) != 0 ||
      len == 0 || len > cap) {
    return 0;
  }
  if (sysctlbyname("kern.bootsessionuuid", out, &len, NULL, 0) != 0) {
    return 0;
  }
  *out_len = len;
  return 1;
#else
  int descriptor = open("/proc/sys/kernel/random/boot_id",
                        O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
  if (descriptor < 0) {
    return 0;
  }
  uint8_t boot[MPMC_SHM_BOOT_ID_MAX];
  size_t boot_len = 0;
  while (boot_len < sizeof(boot)) {
    ssize_t read_bytes =
        read(descriptor, boot + boot_len, sizeof(boot) - boot_len);
    if (read_bytes < 0) {
      if (errno == EINTR) {
        continue;
      }
      close(descriptor);
      return 0;
    }
    if (read_bytes == 0) {
      break;
    }
    boot_len += (size_t)read_bytes;
  }
  close(descriptor);
  while (boot_len > 0 &&
         (boot[boot_len - 1] == '\n' || boot[boot_len - 1] == '\r' ||
          boot[boot_len - 1] == ' ')) {
    --boot_len;
  }
  if (boot_len == 0) {
    return 0;
  }

  struct stat shm_stat;
  if (stat("/dev/shm", &shm_stat) != 0) {
    return 0;
  }
  size_t need = boot_len + 1U + (2U * (size_t)MPMC_SHM_WORD_BYTES);
  if (need > cap) {
    return 0;
  }
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
  memset(out, 0, need);
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
  memcpy(out, boot, boot_len);
  size_t pos = boot_len;
  out[pos++] = 0;
  uint64_t dev = (uint64_t)shm_stat.st_dev;
  uint64_t ino = (uint64_t)shm_stat.st_ino;
  for (unsigned i = 0; i < MPMC_SHM_WORD_BYTES; ++i) {
    out[pos++] = (uint8_t)(dev >> (MPMC_SHM_WORD_BYTES * i));
  }
  for (unsigned i = 0; i < MPMC_SHM_WORD_BYTES; ++i) {
    out[pos++] = (uint8_t)(ino >> (MPMC_SHM_WORD_BYTES * i));
  }
  *out_len = pos;
  return 1;
#endif
}

static int mpmc_shm_read_exact_at(
    int descriptor, void *buf, size_t len,
    // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <sys/types.h> to off_t
    off_t off) {
  uint8_t *bytes = (uint8_t *)buf;
  while (len != 0) {
    ssize_t count = pread(descriptor, bytes, len, off);
    if (count < 0) {
      if (errno == EINTR) {
        continue;
      }
      return 0;
    }
    if (count == 0) {
      return 0;
    }
    bytes += (size_t)count;
    len -= (size_t)count;
    off += (off_t)count;
  }
  return 1;
}

static int mpmc_shm_write_exact_at(int descriptor, const void *buf, size_t len,
                                   off_t off) {
  const uint8_t *bytes = (const uint8_t *)buf;
  while (len != 0) {
    ssize_t count = pwrite(descriptor, bytes, len, off);
    if (count < 0) {
      if (errno == EINTR) {
        continue;
      }
      return 0;
    }
    if (count == 0) {
      return 0;
    }
    bytes += (size_t)count;
    len -= (size_t)count;
    off += (off_t)count;
  }
  return 1;
}

typedef struct lock_request {
  int fd;
  int operation;
  uint64_t timeout_ms;
} lock_request;

/* Return 0, -EWOULDBLOCK/other negative errno for a non-blocking probe, or
 * -ETIMEDOUT after `request.timeout_ms`. */
static int mpmc_shm_lock_timeout(lock_request request) {
  uint64_t start = mpmc_shm_now_ms();
  for (;;) {
    // NOLINTNEXTLINE(misc-include-cleaner): <sys/file.h> LOCK_NB
    const unsigned flags = (unsigned)request.operation | (unsigned)LOCK_NB;
    // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <sys/file.h> to flock
    if (flock(request.fd, (int)flags) == 0) {
      return 0;
    }
    if (errno == EINTR) {
      if (mpmc_shm_now_ms() - start >= request.timeout_ms) {
        return -ETIMEDOUT;
      }
      continue;
    }
    if (errno != EWOULDBLOCK
#if EAGAIN != EWOULDBLOCK
        && errno != EAGAIN
#endif
    ) {
      return -errno;
    }
    if (mpmc_shm_now_ms() - start >= request.timeout_ms) {
      return -ETIMEDOUT;
    }
    mpmc_shm_sleep_ms(1);
  }
}

static int mpmc_shm_try_lock(int descriptor, int operation) {
  for (;;) {
    if (flock(descriptor, (int)((unsigned)operation | (unsigned)LOCK_NB)) ==
        0) {
      return 0;
    }
    if (errno == EINTR) {
      continue;
    }
    if (errno == EWOULDBLOCK
#if EAGAIN != EWOULDBLOCK
        || errno == EAGAIN
#endif
    ) {
      return -EWOULDBLOCK;
    }
    return -errno;
  }
}

static int mpmc_shm_try_lock_exclusive(int descriptor) {
  // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <sys/file.h> to LOCK_EX
  return mpmc_shm_try_lock(descriptor, LOCK_EX);
}

static int mpmc_shm_try_lock_shared(int descriptor) {
  // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <sys/file.h> to LOCK_SH
  return mpmc_shm_try_lock(descriptor, LOCK_SH);
}

static int mpmc_shm_open_sidecar(int dir_fd, const char *name) {
  if (dir_fd < 0) {
    return -EBADF;
  }
  for (unsigned attempt = 0; attempt < MPMC_SHM_SIDECAR_RETRIES; ++attempt) {
    int descriptor =
        // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <fcntl.h> to O_RDWR
        openat(dir_fd, name, O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW,
               MPMC_SHM_MODE_PRIVATE_FILE);
    if (descriptor < 0) {
      return -errno;
    }
    struct stat metadata;
    if (fstat(descriptor, &metadata) != 0) {
      int error = errno;
      close(descriptor);
      return -error;
    }
    if (!mpmc_shm_file_is_private(&metadata) ||
        !mpmc_shm_filesystem_is_local(descriptor)) {
      close(descriptor);
      return -EPERM;
    }
    struct stat again;
    // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <fcntl.h> to AT_SYMLINK_NOFOLLOW
    if (fstatat(dir_fd, name, &again, AT_SYMLINK_NOFOLLOW) != 0) {
      int error = errno;
      close(descriptor);
      if (error == ENOENT) {
        continue;
      }
      return -error;
    }
    if (again.st_dev == metadata.st_dev && again.st_ino == metadata.st_ino) {
      return descriptor;
    }
    close(descriptor);
  }
  return -EIO;
}

/* Revalidate an already-open sidecar against the directory entry after its
 * lock has been acquired (or before an unlink).  A replacement at the same
 * name is a different generation and must not authorize an operation. */
typedef struct sidecar_fds {
  int fd;
  int dir_fd;
} sidecar_fds;

static int mpmc_shm_revalidate_sidecar(sidecar_fds fds, const char *name) {
  struct stat fdst;
  struct stat pathst;
  if (fstat(fds.fd, &fdst) != 0 || !mpmc_shm_file_is_private(&fdst) ||
      !mpmc_shm_filesystem_is_local(fds.fd)) {
    return 0;
  }
  if (fstatat(fds.dir_fd, name, &pathst, AT_SYMLINK_NOFOLLOW) != 0 ||
      !mpmc_shm_file_is_private(&pathst)) {
    return 0;
  }
  return fdst.st_dev == pathst.st_dev && fdst.st_ino == pathst.st_ino;
}

/* Revalidate the whole persistent anchor after the namespace lock is held:
 * the directory path must still resolve to the opened directory inode, and
 * the anchor file must still be the same private regular file carrying the
 * nonce read during resolve. */
static int mpmc_shm_revalidate_anchor(const mpmc_shm_anchor_info *info,
                                      int dir_fd) {
  struct stat dir_fd_stat;
  if (fstat(dir_fd, &dir_fd_stat) != 0 ||
      !mpmc_shm_dir_is_private(&dir_fd_stat) ||
      !mpmc_shm_filesystem_is_local(dir_fd) ||
      dir_fd_stat.st_dev != info->dir_dev ||
      dir_fd_stat.st_ino != info->dir_ino) {
    return 0;
  }
  struct stat dir_path_stat;
  if (stat(info->dir_path, &dir_path_stat) != 0 ||
      !mpmc_shm_dir_is_private(&dir_path_stat) ||
      dir_path_stat.st_dev != info->dir_dev ||
      dir_path_stat.st_ino != info->dir_ino) {
    return 0;
  }
  struct stat anchor_stat;
  if (fstatat(dir_fd, "anchor", &anchor_stat, AT_SYMLINK_NOFOLLOW) != 0 ||
      !mpmc_shm_file_is_private(&anchor_stat) ||
      anchor_stat.st_dev != info->anchor_dev ||
      anchor_stat.st_ino != info->anchor_ino) {
    return 0;
  }
  int descriptor = openat(dir_fd, "anchor", O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
  if (descriptor < 0) {
    return 0;
  }
  struct stat fd_stat;
  uint8_t nonce[MPMC_SHM_NONCE_BYTES];
  int succeeded = fstat(descriptor, &fd_stat) == 0 &&
                  mpmc_shm_file_is_private(&fd_stat) &&
                  mpmc_shm_filesystem_is_local(descriptor) &&
                  fd_stat.st_dev == info->anchor_dev &&
                  fd_stat.st_ino == info->anchor_ino &&
                  mpmc_shm_read_exact_at(descriptor, nonce, sizeof(nonce), 0) &&
                  memcmp(nonce, info->nonce, sizeof(nonce)) == 0;
  close(descriptor);
  return succeeded;
}

static int mpmc_shm_open_anchor_dir(const char *dir_path) {
  // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <fcntl.h> to O_DIRECTORY
  int dir_fd = open(dir_path, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
  if (dir_fd < 0) {
    return -errno;
  }
  struct stat metadata;
  if (fstat(dir_fd, &metadata) != 0) {
    int error = errno;
    close(dir_fd);
    return -error;
  }
  if (!mpmc_shm_dir_is_private(&metadata)) {
    close(dir_fd);
    return -EPERM;
  }
  if (!mpmc_shm_filesystem_is_local(dir_fd)) {
    close(dir_fd);
    return -ENOTSUP;
  }
  return dir_fd;
}

/* Format one ASCII name fragment into a fixed buffer.  Every caller formats
 * literal ASCII material with %s/%x conversions, so the encoding-error arm is
 * unreachable; the truncation arm is exercised with a deliberately small
 * buffer.  The parenthesized call keeps the fortified macro out of the
 * expression: the destination size is a parameter here, so the macro's
 * object-size check is folded away and would only add a dead branch region. */
static mpmc_shm_status mpmc_shm_format_into(char *out, size_t cap,
                                            const char *format, ...)
    __attribute__((format(printf, 3, 4)));
static mpmc_shm_status mpmc_shm_format_into(char *out, size_t cap,
                                            const char *format, ...) {
  va_list args = {0};
  va_start(args, format);
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): the size is bounded by cap and a truncated or failed conversion is rejected; Annex-K _s variants do not exist on the supported platforms
  int count = (vsnprintf)(out, cap, format, args);
  va_end(args);
  if (count < 0) {
    return MPMC_SHM_IO;
  }
  if ((size_t)count >= cap) {
    return MPMC_SHM_IO;
  }
  return MPMC_SHM_OK;
}

#ifdef MPMC_SHM_TESTING
/* Managed tests use a separate native test build and an absolute, private,
 * local anchor root so their sidecars stay under the repository.  This code
 * is compiled out of the production object.
 *
 * The test anchor comes from the process environment.  It is process-global
 * and immutable once startup has finished: tests set it before creating any
 * channel and never call setenv/unsetenv afterwards, so the single-threaded
 * read here does not race with a later lookup. */
static int mpmc_shm_test_anchor_root(char *out, size_t cap) {
  /* Test-only seam; the environment is fixed before any channel or thread
   * exists. */
  // NOLINTNEXTLINE(concurrency-mt-unsafe): startup-fixed test environment.
  const char *root = getenv("MPMC_SHM_TEST_ANCHOR_DIR");
  if (root == NULL || root[0] == '\0') {
    /* NOLINTNEXTLINE(concurrency-mt-unsafe): same startup-fixed environment. */
    const char *tmp = getenv("TEST_TMPDIR");
    if (tmp == NULL || tmp[0] == '\0') {
      return 0;
    }
    if (mpmc_shm_format_into(out, cap, "%s/mpmc-anchor", tmp) != MPMC_SHM_OK) {
      return -1;
    }
    return 1;
  }
  if (root[0] != '/' || strlen(root) >= cap) {
    return -1;
  }
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
  memcpy(out, root, strlen(root) + 1);
  return 1;
}
#endif

static mpmc_shm_status mpmc_shm_anchor_dir_path(char *dir_path, size_t cap) {
  int test_override = 0;
#ifdef MPMC_SHM_TESTING
  test_override = mpmc_shm_test_anchor_root(dir_path, cap);
  if (test_override < 0) {
    return MPMC_SHM_IO;
  }
#endif
  if (test_override) {
    return MPMC_SHM_OK;
  }
  char home[MPMC_SHM_PATH_MAX];
  if (!mpmc_shm_home_directory(home, sizeof(home))) {
    return MPMC_SHM_IO;
  }
#if defined(__APPLE__)
  return mpmc_shm_format_into(dir_path, cap,
                              "%s/Library/Application Support/mpmc", home);
#else
  return mpmc_shm_format_into(dir_path, cap, "%s/.mpmc", home);
#endif
}

static mpmc_shm_status mpmc_shm_anchor_open_dir(mpmc_shm_anchor_info *info,
                                                int *dir_fd_out) {
  if (mkdir(info->dir_path, MPMC_SHM_MODE_PRIVATE_DIR) != 0 &&
      errno != EEXIST) {
    return mpmc_shm_status_from_errno(errno);
  }
  int dir_fd = mpmc_shm_open_anchor_dir(info->dir_path);
  if (dir_fd < 0) {
    return mpmc_shm_status_from_errno(-dir_fd);
  }
  struct stat dir_stat;
  if (fstat(dir_fd, &dir_stat) != 0) {
    int error = errno;
    close(dir_fd);
    return mpmc_shm_status_from_errno(error);
  }
  info->dir_dev = dir_stat.st_dev;
  info->dir_ino = dir_stat.st_ino;
  *dir_fd_out = dir_fd;
  return MPMC_SHM_OK;
}

static void mpmc_shm_anchor_unlock_close(int descriptor) {
  // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <sys/file.h> to LOCK_UN
  (void)flock(descriptor, LOCK_UN);
  close(descriptor);
}

static mpmc_shm_status mpmc_shm_anchor_open_locked(mpmc_shm_anchor_info *info,
                                                   int dir_fd,
                                                   int *descriptor_out) {
  int descriptor =
      openat(dir_fd, "anchor", O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW,
             MPMC_SHM_MODE_PRIVATE_FILE);
  if (descriptor < 0) {
    return mpmc_shm_status_from_errno(errno);
  }
  struct stat metadata;
  if (fstat(descriptor, &metadata) != 0) {
    int error = errno;
    close(descriptor);
    return mpmc_shm_status_from_errno(error);
  }
  if (!mpmc_shm_file_is_private(&metadata) ||
      !mpmc_shm_filesystem_is_local(descriptor)) {
    close(descriptor);
    return MPMC_SHM_PERMISSION;
  }
  info->anchor_dev = metadata.st_dev;
  info->anchor_ino = metadata.st_ino;
  int lock_status = mpmc_shm_lock_timeout(
      (lock_request){descriptor, LOCK_EX, MPMC_SHM_ANCHOR_LOCK_MS});
  if (lock_status != 0) {
    close(descriptor);
    return mpmc_shm_status_from_errno(-lock_status);
  }

  /* The anchor file may have been replaced between open and flock.  Only the
   * inode that was opened and is still reachable at the anchor name may
   * supply the nonce. */
  struct stat anchor_again;
  if (fstatat(dir_fd, "anchor", &anchor_again, AT_SYMLINK_NOFOLLOW) != 0 ||
      !mpmc_shm_file_is_private(&anchor_again) ||
      anchor_again.st_dev != metadata.st_dev ||
      anchor_again.st_ino != metadata.st_ino) {
    mpmc_shm_anchor_unlock_close(descriptor);
    return MPMC_SHM_MISMATCH;
  }
  *descriptor_out = descriptor;
  return MPMC_SHM_OK;
}

static mpmc_shm_status
mpmc_shm_anchor_read_nonce(int descriptor,
                           uint8_t nonce[MPMC_SHM_NONCE_BYTES]) {
  if (mpmc_shm_read_exact_at(descriptor, nonce, MPMC_SHM_NONCE_BYTES, 0)) {
    return mpmc_shm_nonce_is_zero(nonce) ? MPMC_SHM_CORRUPT : MPMC_SHM_OK;
  }
  if (!mpmc_shm_random_bytes(nonce, MPMC_SHM_NONCE_BYTES)) {
    return MPMC_SHM_IO;
  }
  if (!mpmc_shm_write_exact_at(descriptor, nonce, MPMC_SHM_NONCE_BYTES, 0) ||
      ftruncate(descriptor, (off_t)MPMC_SHM_NONCE_BYTES) != 0 ||
      fsync(descriptor) != 0 ||
      !mpmc_shm_read_exact_at(descriptor, nonce, MPMC_SHM_NONCE_BYTES, 0)) {
    return MPMC_SHM_IO;
  }
  return mpmc_shm_nonce_is_zero(nonce) ? MPMC_SHM_CORRUPT : MPMC_SHM_OK;
}

static int mpmc_shm_anchor_resolve(mpmc_shm_anchor_info *info,
                                   int *dir_fd_out) {
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
  memset(info, 0, sizeof(*info));
  mpmc_shm_status status =
      mpmc_shm_anchor_dir_path(info->dir_path, sizeof(info->dir_path));
  if (status != MPMC_SHM_OK) {
    return status;
  }
  status = mpmc_shm_format_into(info->anchor_path, sizeof(info->anchor_path),
                                "%s/anchor", info->dir_path);
  if (status != MPMC_SHM_OK) {
    return status;
  }

  int dir_fd = -1;
  status = mpmc_shm_anchor_open_dir(info, &dir_fd);
  if (status != MPMC_SHM_OK) {
    return status;
  }
  int descriptor = -1;
  status = mpmc_shm_anchor_open_locked(info, dir_fd, &descriptor);
  if (status != MPMC_SHM_OK) {
    close(dir_fd);
    return status;
  }

  uint8_t nonce[MPMC_SHM_NONCE_BYTES];
  status = mpmc_shm_anchor_read_nonce(descriptor, nonce);
  mpmc_shm_anchor_unlock_close(descriptor);
  if (status != MPMC_SHM_OK) {
    close(dir_fd);
    return status;
  }
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
  memcpy(info->nonce, nonce, sizeof(nonce));
  *dir_fd_out = dir_fd;
  return MPMC_SHM_OK;
}

static mpmc_shm_status mpmc_shm_build_names(const char *name,
                                            const mpmc_shm_anchor_info *info,
                                            mpmc_shm_names *names) {
  /* Encode the effective uid in the 32-bit name material.  A local uint64_t
   * keeps the check meaningful where uid_t is wider; the direct cast
   * comparison is always false (and -Wtype-limits rejects it) where uid_t is
   * 32-bit. */
  const uint64_t uid = (uint64_t)geteuid();
  if (uid > UINT32_MAX) {
    return MPMC_SHM_UNSUPPORTED;
  }
  uint8_t discriminator[MPMC_SHM_DISCRIMINATOR_BYTES];
  size_t discriminator_len = 0;
  if (!mpmc_shm_namespace_discriminator(discriminator, sizeof(discriminator),
                                        &discriminator_len)) {
    return MPMC_SHM_UNSUPPORTED;
  }

  names->public_hash = mpmc_shm_public_name_hash(name);
  mpmc_shm_hash hash =
      mpmc_shm_fnv_bytes(mpmc_shm_fnv_init(), name, strlen(name));
  hash = mpmc_shm_fnv_u64(hash, uid);
  hash = mpmc_shm_fnv_bytes(hash, info->anchor_path, strlen(info->anchor_path));
  hash = mpmc_shm_fnv_bytes(hash, discriminator, discriminator_len);
  names->scope_hash = hash.value;

  mpmc_shm_status status = mpmc_shm_format_into(names->key, sizeof(names->key),
                                                "m%08" PRIx32 "%016" PRIx64,
                                                (uint32_t)uid, hash.value);
  if (status != MPMC_SHM_OK) {
    return status;
  }
  status =
      mpmc_shm_format_into(names->shm, sizeof(names->shm), "/%s", names->key);
  if (status != MPMC_SHM_OK) {
    return status;
  }
  status = mpmc_shm_format_into(names->lock, sizeof(names->lock), "%s.lock",
                                names->key);
  if (status != MPMC_SHM_OK) {
    return status;
  }
  status = mpmc_shm_format_into(names->live, sizeof(names->live), "%s.live",
                                names->key);
  if (status != MPMC_SHM_OK) {
    return status;
  }
  return MPMC_SHM_OK;
}

static int mpmc_shm_read_live_record(int descriptor,
                                     mpmc_shm_live_record *rec) {
  if (!mpmc_shm_read_exact_at(descriptor, rec, sizeof(*rec), 0)) {
    return 0;
  }
  return mpmc_shm_live_record_valid(rec);
}

static int mpmc_shm_write_live_record(int descriptor,
                                      const uint8_t nonce[MPMC_SHM_NONCE_BYTES],
                                      live_record_fields fields) {
  mpmc_shm_live_record rec;
  mpmc_shm_live_record_set(&rec, nonce, fields);
  if (!mpmc_shm_write_exact_at(descriptor, &rec, sizeof(rec), 0) ||
      ftruncate(descriptor, (off_t)sizeof(rec)) != 0 ||
      fsync(descriptor) != 0) {
    return 0;
  }
  return 1;
}

/*
 * Read the .live record while the caller holds .live EX.  A short/zero record
 * is incomplete: do not drop EX (the namespace lock prevents a conforming
 * writer from repairing it) and fail closed.  The returned record is only a
 * nonce witness; a diagnostic state never authorizes an unlink.
 */
static int mpmc_shm_read_live_record_ex(int descriptor,
                                        mpmc_shm_live_record *rec) {
  return mpmc_shm_read_live_record(descriptor, rec);
}

/*
 * Read the .live record as a reader.  If the first read is incomplete, take
 * SH for a bounded interval and read once; an incomplete witness still fails
 * closed.  The SH lock is left held; callers that need EX convert it.
 */
static int mpmc_shm_read_live_record_reader(int descriptor,
                                            mpmc_shm_live_record *rec) {
  if (mpmc_shm_read_live_record(descriptor, rec)) {
    return 1;
  }
  if (mpmc_shm_lock_timeout((lock_request){
          descriptor, LOCK_SH, MPMC_SHM_LIVE_RECORD_RETRY_MS}) != 0) {
    return 0;
  }
  return mpmc_shm_read_live_record(descriptor, rec);
}

/* ------------------------------------------------------------------------- */
/* Shared object validation and mapping                                      */
/* ------------------------------------------------------------------------- */

static int mpmc_shm_validate_shm_fd(int descriptor, uint64_t *size_out) {
  struct stat metadata;
  if (fstat(descriptor, &metadata) != 0) {
    return MPMC_SHM_IO;
  }
#if defined(__APPLE__)
  /* macOS POSIX shm descriptors report permission bits with no S_IFREG
   * type and st_nlink == 0.  The owner-bit check is the available guard. */
  // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <sys/stat.h> to S_IFMT
  if (!S_ISREG(metadata.st_mode) && (metadata.st_mode & S_IFMT) != 0) {
    return MPMC_SHM_PERMISSION;
  }
#else
  if (!S_ISREG(metadata.st_mode)) {
    return MPMC_SHM_PERMISSION;
  }
#endif
  if (metadata.st_uid != geteuid() ||
      ((unsigned)metadata.st_mode & (unsigned)MPMC_SHM_MODE_GROUP_OTHER_MASK) !=
          0) {
    return MPMC_SHM_PERMISSION;
  }
  if (metadata.st_size < 0) {
    return MPMC_SHM_IO;
  }
  if ((uint64_t)metadata.st_size < MPMC_SHM_PREFIX_BYTES) {
    return MPMC_SHM_CORRUPT;
  }
  *size_out = (uint64_t)metadata.st_size;
  return MPMC_SHM_OK;
}

static void *mpmc_shm_map(int descriptor, uint64_t bytes) {
  if (bytes == 0 || bytes > (uint64_t)SIZE_MAX) {
    return MAP_FAILED;
  }
  return mmap(NULL, (size_t)bytes, PROT_READ | PROT_WRITE, MAP_SHARED,
              descriptor, 0);
}

/* macOS rejects O_CLOEXEC in shm_open (EINVAL), so set FD_CLOEXEC with
 * fcntl on every platform.  The resulting descriptor has the same
 * close-on-exec guarantee the design requires. */
static int mpmc_shm_set_cloexec(int descriptor) {
  // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <fcntl.h> to fcntl/F_GETFD
  int flags = fcntl(descriptor, F_GETFD);
  if (flags < 0) {
    return 0;
  }
  return fcntl(
             // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <fcntl.h> to F_SETFD
             descriptor, F_SETFD,
             // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <fcntl.h> to FD_CLOEXEC
             (int)((unsigned)flags | (unsigned)FD_CLOEXEC)) == 0;
}

static int mpmc_shm_open_existing(const char *name) {
  int descriptor = shm_open(name, O_RDWR, 0);
  if (descriptor >= 0 && !mpmc_shm_set_cloexec(descriptor)) {
    int error = errno;
    close(descriptor);
    errno = error;
    return -1;
  }
  return descriptor;
}

/* True when the opened object is still the one reachable at the shm name.
 * POSIX shm has no fstatat, so re-open and compare identities.  macOS reports
 * zero dev/ino for shm descriptors; there this check is a no-op and the
 * nonce/prefix authority still protects the generation. */
static int mpmc_shm_shm_fd_still_named(int descriptor, const char *name) {
  struct stat opened;
  if (fstat(descriptor, &opened) != 0) {
    return 0;
  }
  int again = mpmc_shm_open_existing(name);
  if (again < 0) {
    return 0;
  }
  struct stat named;
  int succeeded = fstat(again, &named) == 0 && opened.st_dev == named.st_dev &&
                  opened.st_ino == named.st_ino;
  close(again);
  return succeeded;
}

static int mpmc_shm_create_exclusive(const char *name) {
#ifdef MPMC_SHM_TESTING
  if (mpmc_shm_test_shm_open_eexist) {
    errno = EEXIST;
    return -1;
  }
#endif
  int descriptor =
      // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <fcntl.h> to O_EXCL
      shm_open(name, O_RDWR | O_CREAT | O_EXCL, MPMC_SHM_MODE_PRIVATE_FILE);
  if (descriptor >= 0 && !mpmc_shm_set_cloexec(descriptor)) {
    int error = errno;
    if (mpmc_shm_shm_fd_still_named(descriptor, name)) {
      shm_unlink(name);
    }
    close(descriptor);
    errno = error;
    return -1;
  }
  return descriptor;
}

static int mpmc_shm_prefix_valid(const mpmc_shm_prefix *prefix,
                                 uint64_t st_size) {
  if (__atomic_load_n(&prefix->magic, __ATOMIC_ACQUIRE) !=
      MPMC_SHM_PREFIX_MAGIC) {
    return 0;
  }
  if (prefix->version != MPMC_SHM_PREFIX_VERSION ||
      prefix->prefix_bytes != MPMC_SHM_PREFIX_BYTES) {
    return 0;
  }
  if (prefix->name_len == 0 || prefix->name_len > MPMC_SHM_NAME_MAX) {
    return 0;
  }
  if (prefix->header_bytes < MPMC_SHM_PREFIX_BYTES ||
      prefix->total_bytes < prefix->header_bytes ||
      prefix->total_bytes > st_size || prefix->header_bytes > st_size) {
    return 0;
  }
  return 1;
}

static int mpmc_shm_prefix_identity_matches(
    const mpmc_shm_prefix *prefix, const char *name,
    const uint8_t anchor_nonce[MPMC_SHM_NONCE_BYTES],
    const uint8_t live_nonce[MPMC_SHM_NONCE_BYTES]) {
  size_t name_len = strlen(name);
  if (prefix->name_len != name_len ||
      memcmp(prefix->name, name, name_len) != 0) {
    return 0;
  }
  if (memcmp(prefix->anchor_nonce, anchor_nonce, MPMC_SHM_NONCE_BYTES) != 0) {
    return 0;
  }
  if (live_nonce != NULL &&
      memcmp(prefix->live_nonce, live_nonce, MPMC_SHM_NONCE_BYTES) != 0) {
    return 0;
  }
  return 1;
}

static int mpmc_shm_header_prefix_matches(const mpmc_shm_header *header,
                                          const mpmc_shm_prefix *prefix) {
  if (header->name_len != prefix->name_len ||
      memcmp(header->name, prefix->name, prefix->name_len) != 0) {
    return 0;
  }
  if (memcmp(header->generation, prefix->generation, MPMC_SHM_NONCE_BYTES) !=
          0 ||
      memcmp(header->anchor_nonce, prefix->anchor_nonce,
             MPMC_SHM_NONCE_BYTES) != 0 ||
      memcmp(header->live_nonce, prefix->live_nonce, MPMC_SHM_NONCE_BYTES) !=
          0) {
    return 0;
  }
  return header->total_bytes == prefix->total_bytes &&
         header->header_bytes == prefix->header_bytes;
}

static int mpmc_shm_compute_matches_header(const mpmc_shm_header *header,
                                           const mpmc_shm_layout *layout,
                                           const char *name) {
  size_t name_len = strlen(name);
  return header->header_bytes == MPMC_SHM_HEADER_BYTES &&
         header->total_bytes == layout->total_bytes &&
         header->slots == layout->slots &&
         header->slot_size == layout->slot_size &&
         header->slot_stride == layout->slot_stride &&
         header->data_off == layout->data_off &&
         header->dataq_off == layout->dataq_off &&
         header->freeq_off == layout->freeq_off &&
         header->dataq_bytes == layout->dataq_bytes &&
         header->freeq_bytes == layout->freeq_bytes &&
         header->name_len == name_len &&
         memcmp(header->name, name, name_len) == 0;
}

static int mpmc_shm_queue_valid(const mpmc_queue *queue, uint64_t capacity) {
  if (queue == NULL || ((uintptr_t)queue & (MPMC_SLOT_BYTES - 1)) != 0) {
    return 0;
  }
  if (queue->magic != MPMC_MAGIC || queue->version != MPMC_VERSION ||
      queue->abi_tag != MPMC_ABI_TAG ||
      queue->cell_bytes != sizeof(mpmc_cell) || queue->capacity != capacity ||
      queue->mask != capacity - 1 || queue->slot_bytes != MPMC_SLOT_BYTES ||
      queue->header_bytes != MPMC_HEADER_BYTES) {
    return 0;
  }
  return queue->limit ==
         (UINT64_C(1) << (unsigned)MPMC_SHM_U64_HIGH_BIT) - capacity;
}

static int mpmc_shm_validate_queues(const uint8_t *base,
                                    const mpmc_shm_layout *layout) {
  const mpmc_queue *dataq = (const mpmc_queue *)(base + layout->dataq_off);
  const mpmc_queue *freeq = (const mpmc_queue *)(base + layout->freeq_off);
  return mpmc_shm_queue_valid(dataq, layout->slots) &&
         mpmc_shm_queue_valid(freeq, layout->slots);
}

static void
mpmc_shm_write_prefix(mpmc_shm_prefix *prefix, const char *name,
                      const uint8_t anchor_nonce[MPMC_SHM_NONCE_BYTES],
                      const uint8_t live_nonce[MPMC_SHM_NONCE_BYTES],
                      const uint8_t generation[MPMC_SHM_NONCE_BYTES],
                      const mpmc_shm_layout *layout) {
  size_t name_len = strlen(name);
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
  memset(prefix, 0, sizeof(*prefix));
  prefix->version = MPMC_SHM_PREFIX_VERSION;
  prefix->prefix_bytes = MPMC_SHM_PREFIX_BYTES;
  prefix->name_len = (uint32_t)name_len;
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
  memcpy(prefix->name, name, name_len);
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
  memcpy(prefix->anchor_nonce, anchor_nonce, MPMC_SHM_NONCE_BYTES);
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
  memcpy(prefix->live_nonce, live_nonce, MPMC_SHM_NONCE_BYTES);
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
  memcpy(prefix->generation, generation, MPMC_SHM_NONCE_BYTES);
  prefix->total_bytes = layout->total_bytes;
  prefix->header_bytes = MPMC_SHM_HEADER_BYTES;
  __atomic_store_n(&prefix->magic, MPMC_SHM_PREFIX_MAGIC, __ATOMIC_RELEASE);
}

/* Process-global fork epoch.  Only the pthread_atfork child handler writes it,
 * and it runs after fork when the child has a single thread; the parent never
 * writes it.  A plain volatile access is therefore race-free and keeps the
 * shipped object free of outlined __atomic_* helpers (e.g. the non-LSE
 * __aarch64_ldadd8_relax helper).  The child therefore observes a new epoch
 * and inherited handles remain stale. */
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables): test seam and process-lifetime state must be mutable
static volatile uint64_t mpmc_shm_process_epoch = 1;
// NOLINTNEXTLINE(misc-include-cleaner, cppcoreguidelines-avoid-non-const-global-variables): macOS SDK header model does not map <pthread.h> to pthread_once_t; test seam and process-lifetime state must be mutable
static pthread_once_t mpmc_shm_atfork_once = PTHREAD_ONCE_INIT;
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables): test seam and process-lifetime state must be mutable
static int mpmc_shm_atfork_error = 0;

static void mpmc_shm_atfork_child(void) {
  mpmc_shm_process_epoch = mpmc_shm_process_epoch + UINT64_C(1);
}

static void mpmc_shm_register_atfork(void) {
  mpmc_shm_atfork_error =
      pthread_atfork(NULL, NULL, mpmc_shm_atfork_child) == 0 ? 0 : 1;
}

static uint64_t mpmc_shm_current_epoch(void) {
  (void)pthread_once(&mpmc_shm_atfork_once, mpmc_shm_register_atfork);
  if (mpmc_shm_atfork_error != 0) {
    return 0;
  }
  return mpmc_shm_process_epoch;
}

const volatile uint64_t *mpmc_shm_fork_epoch(void) {
  (void)pthread_once(&mpmc_shm_atfork_once, mpmc_shm_register_atfork);
  if (mpmc_shm_atfork_error != 0) {
    return NULL;
  }
  return &mpmc_shm_process_epoch;
}

static void
mpmc_shm_write_header(mpmc_shm_header *header, const char *name,
                      const uint8_t anchor_nonce[MPMC_SHM_NONCE_BYTES],
                      const uint8_t live_nonce[MPMC_SHM_NONCE_BYTES],
                      const uint8_t generation[MPMC_SHM_NONCE_BYTES],
                      const mpmc_shm_layout *layout) {
  size_t name_len = strlen(name);
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
  memset(header, 0, sizeof(*header));
  header->version = MPMC_SHM_VERSION;
  header->abi = MPMC_SHM_ABI;
  header->kernel_abi = mpmc_shm_kernel_abi();
  header->kernel_abi64 = mpmc_shm_kernel_abi64();
  header->mode_flags = 0;
  header->header_bytes = MPMC_SHM_HEADER_BYTES;
  header->name_len = (uint32_t)name_len;
  header->total_bytes = layout->total_bytes;
  header->slots = layout->slots;
  header->slot_size = layout->slot_size;
  header->slot_stride = layout->slot_stride;
  header->data_off = layout->data_off;
  header->dataq_off = layout->dataq_off;
  header->freeq_off = layout->freeq_off;
  header->dataq_bytes = layout->dataq_bytes;
  header->freeq_bytes = layout->freeq_bytes;
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
  memcpy(header->generation, generation, MPMC_SHM_NONCE_BYTES);
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
  memcpy(header->anchor_nonce, anchor_nonce, MPMC_SHM_NONCE_BYTES);
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
  memcpy(header->live_nonce, live_nonce, MPMC_SHM_NONCE_BYTES);
  header->creator_epoch = mpmc_shm_current_epoch();
  header->atomic_abi = mpmc_shm_atomic_abi();
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
  memcpy(header->name, name, name_len);
  __atomic_store_n(&header->removed, 0, __ATOMIC_RELAXED);
  /* magic is published by the creator after the queues are seeded. */
}

static int mpmc_shm_handle_valid(const mpmc_shm *channel) {
  return channel != NULL && channel->magic == MPMC_SHM_HANDLE_MAGIC;
}

static int mpmc_shm_handle_is_current(const mpmc_shm *channel) {
  return channel->epoch == mpmc_shm_process_epoch;
}

static int mpmc_shm_retired(const mpmc_shm *channel) {
  return __atomic_load_n(&channel->header->removed, __ATOMIC_ACQUIRE) != 0;
}

static void mpmc_shm_handle_fill(
    mpmc_shm *channel, void *base, uint64_t map_bytes,
    const mpmc_shm_layout *layout, int live_fd,
    const mpmc_shm_anchor_info *anchor, const mpmc_shm_names *names,
    const uint8_t anchor_nonce[MPMC_SHM_NONCE_BYTES],
    const uint8_t live_nonce[MPMC_SHM_NONCE_BYTES],
    const uint8_t generation[MPMC_SHM_NONCE_BYTES],
    const struct stat *live_stat, const struct stat *shm_stat) {
  channel->magic = MPMC_SHM_HANDLE_MAGIC;
  channel->base = (uint8_t *)base;
  channel->map_bytes = map_bytes;
  channel->header = (mpmc_shm_header *)(channel->base + MPMC_SHM_HEADER_OFFSET);
  channel->dataq = (mpmc_queue *)(channel->base + layout->dataq_off);
  channel->freeq = (mpmc_queue *)(channel->base + layout->freeq_off);
  channel->data = channel->base + layout->data_off;
  channel->slots = layout->slots;
  channel->slot_size = layout->slot_size;
  channel->slot_stride = layout->slot_stride;
  channel->mask = layout->slots - 1;
  channel->limit =
      (UINT64_C(1) << (unsigned)MPMC_SHM_U64_HIGH_BIT) - layout->slots;
  /* Calling the accessor registers the pthread_atfork child handler even on
   * the attach-only path. */
  channel->epoch = mpmc_shm_current_epoch();
  channel->live_fd = live_fd;
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
  memcpy(channel->dir_path, anchor->dir_path, strlen(anchor->dir_path) + 1);
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
  memcpy(channel->lock_name, names->lock, sizeof(names->lock));
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
  memcpy(channel->live_name, names->live, sizeof(names->live));
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
  memcpy(channel->shm_name, names->shm, sizeof(names->shm));
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
  memcpy(channel->generation, generation, MPMC_SHM_NONCE_BYTES);
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
  memcpy(channel->anchor_nonce, anchor_nonce, MPMC_SHM_NONCE_BYTES);
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
  memcpy(channel->live_nonce, live_nonce, MPMC_SHM_NONCE_BYTES);
  channel->dir_dev = anchor->dir_dev;
  channel->dir_ino = anchor->dir_ino;
  channel->anchor_dev = anchor->anchor_dev;
  channel->anchor_ino = anchor->anchor_ino;
  channel->live_dev = live_stat->st_dev;
  channel->live_ino = live_stat->st_ino;
  channel->shm_dev = shm_stat->st_dev;
  channel->shm_ino = shm_stat->st_ino;
}

static void mpmc_shm_handle_release(mpmc_shm *channel) {
  if (channel == NULL) {
    return;
  }
  if (channel->base != NULL && channel->map_bytes != 0) {
    (void)munmap(channel->base, (size_t)channel->map_bytes);
  }
  if (channel->live_fd >= 0) {
    close(channel->live_fd);
  }
  channel->magic = 0;
  free(channel);
}

/* ------------------------------------------------------------------------- */
/* Create / reclaim / attach                                                 */
/* ------------------------------------------------------------------------- */

static mpmc_shm_status
mpmc_shm_initialize_object(uint8_t *base, const mpmc_shm_layout *layout,
                           const char *name,
                           const uint8_t anchor_nonce[MPMC_SHM_NONCE_BYTES],
                           const uint8_t live_nonce[MPMC_SHM_NONCE_BYTES],
                           const uint8_t generation[MPMC_SHM_NONCE_BYTES]) {
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
  memset(base + MPMC_SHM_HEADER_OFFSET, 0, sizeof(mpmc_shm_header));
  mpmc_shm_header *header = (mpmc_shm_header *)(base + MPMC_SHM_HEADER_OFFSET);
  mpmc_shm_write_header(header, name, anchor_nonce, live_nonce, generation,
                        layout);

  /* The channel magic in the header is published last; initialize the two
   * in-place queues and seed the free queue through the real kernel first. */
  mpmc_queue *dataq = (mpmc_queue *)(base + layout->dataq_off);
  mpmc_queue *freeq = (mpmc_queue *)(base + layout->freeq_off);
  const uint64_t limit =
      (UINT64_C(1) << (unsigned)MPMC_SHM_U64_HIGH_BIT) - layout->slots;
  const mpmc_init_geometry geometry = {
      .capacity = layout->slots,
      .mask = layout->slots - 1,
      .limit = limit,
  };
  if (!mpmc_init_in_place(dataq, geometry) ||
      !mpmc_init_in_place(freeq, geometry)) {
    return MPMC_SHM_UNSUPPORTED;
  }
  for (uint64_t i = 0; i < layout->slots; ++i) {
    uint64_t sequence = 0;
    if (mpmc_kernel_push(freeq, layout->slots, layout->slots - 1, limit, i,
                         &sequence) != MPMC_KERNEL_OK) {
      return MPMC_SHM_CORRUPT;
    }
  }
  mpmc_publish_in_place(dataq);
  mpmc_publish_in_place(freeq);
  mpmc_shm_test_hook(MPMC_SHM_TEST_CRASH_AFTER_FREE_QUEUE_SEED);
  __atomic_store_n(&header->magic, MPMC_SHM_MAGIC, __ATOMIC_RELEASE);
  mpmc_shm_test_hook(MPMC_SHM_TEST_CRASH_AFTER_HEADER_MAGIC);
  return MPMC_SHM_OK;
}

static int mpmc_shm_create_nonces(uint8_t generation[MPMC_SHM_NONCE_BYTES],
                                  uint8_t live_nonce[MPMC_SHM_NONCE_BYTES]) {
  return mpmc_shm_random_bytes(live_nonce, MPMC_SHM_NONCE_BYTES) &&
         mpmc_shm_random_bytes(generation, MPMC_SHM_NONCE_BYTES) &&
         !mpmc_shm_nonce_is_zero(live_nonce) &&
         !mpmc_shm_nonce_is_zero(generation);
}

static mpmc_shm_status
mpmc_shm_create_probe_absent(const mpmc_shm_names *names) {
  int probe = mpmc_shm_open_existing(names->shm);
  if (probe >= 0) {
    close(probe);
    return MPMC_SHM_NAME_COLLISION;
  }
  if (errno != ENOENT) {
    return mpmc_shm_status_from_errno(errno);
  }
  return MPMC_SHM_OK;
}

static mpmc_shm_status mpmc_shm_create_resize(int shm_fd,
                                              const mpmc_shm_layout *layout) {
#if !defined(__APPLE__)
  if (fchmod(shm_fd, MPMC_SHM_MODE_PRIVATE_FILE) != 0 && errno != ENOTSUP &&
      errno != EINVAL) {
    return MPMC_SHM_IO;
  }
#endif
  if (ftruncate(shm_fd, (off_t)layout->total_bytes) != 0) {
    return mpmc_shm_status_from_errno(errno);
  }
  return MPMC_SHM_OK;
}

static mpmc_shm_status mpmc_shm_create_reserve_prefix(int shm_fd) {
#if defined(__linux__)
  int fallocate_status =
      mpmc_shm_test_fallocate_should_fail()
          ? ENOSPC
          : posix_fallocate(shm_fd, 0, (off_t)MPMC_SHM_HEADER_BYTES);
  return fallocate_status == 0 ? MPMC_SHM_OK
                               : mpmc_shm_status_from_errno(fallocate_status);
#else
  (void)shm_fd;
  return mpmc_shm_test_fallocate_should_fail() ? MPMC_SHM_NO_SPACE
                                               : MPMC_SHM_OK;
#endif
}

static mpmc_shm_status mpmc_shm_create_validate(int shm_fd,
                                                const mpmc_shm_layout *layout) {
  uint64_t size = 0;
  mpmc_shm_status status =
      (mpmc_shm_status)mpmc_shm_validate_shm_fd(shm_fd, &size);
  if (status != MPMC_SHM_OK) {
    return status;
  }
  return size < layout->total_bytes ? MPMC_SHM_CORRUPT : MPMC_SHM_OK;
}

static mpmc_shm_status
mpmc_shm_create_commit_prefix(int shm_fd, const char *name,
                              const uint8_t anchor_nonce[MPMC_SHM_NONCE_BYTES],
                              const uint8_t live_nonce[MPMC_SHM_NONCE_BYTES],
                              const uint8_t generation[MPMC_SHM_NONCE_BYTES],
                              const mpmc_shm_layout *layout) {
  void *header_map = mmap(NULL, MPMC_SHM_HEADER_BYTES, PROT_READ | PROT_WRITE,
                          MAP_SHARED, shm_fd, 0);
  if (header_map == MAP_FAILED) {
    return MPMC_SHM_IO;
  }
  /* Preserve the object-bound witness at MPMC_SHM_RECOVERY_OFFSET while
   * zeroing the prefix/header area for the commit. */
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
  memset(header_map, 0, MPMC_SHM_RECOVERY_OFFSET);
  mpmc_shm_write_prefix((mpmc_shm_prefix *)header_map, name, anchor_nonce,
                        live_nonce, generation, layout);
  (void)munmap(header_map, MPMC_SHM_HEADER_BYTES);
  return MPMC_SHM_OK;
}

#ifdef MPMC_SHM_TESTING
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables): test seam and process-lifetime state must be mutable
static int mpmc_shm_test_data_fallocate_failure = 0;

static int mpmc_shm_test_data_fallocate_should_fail(void) {
  return mpmc_shm_test_data_fallocate_failure != 0;
}
#else
#define mpmc_shm_test_data_fallocate_should_fail() (0)
#endif

static mpmc_shm_status
mpmc_shm_create_reserve_data(int shm_fd, const mpmc_shm_layout *layout) {
#if defined(__linux__)
  if (layout->total_bytes > MPMC_SHM_HEADER_BYTES) {
    int fallocate_status =
        (mpmc_shm_test_fallocate_should_fail() ||
         mpmc_shm_test_data_fallocate_should_fail())
            ? ENOSPC
            : posix_fallocate(
                  shm_fd, (off_t)MPMC_SHM_HEADER_BYTES,
                  (off_t)(layout->total_bytes - MPMC_SHM_HEADER_BYTES));
    if (fallocate_status != 0) {
      return mpmc_shm_status_from_errno(fallocate_status);
    }
  }
#else
  (void)shm_fd;
  (void)layout;
#ifdef MPMC_SHM_TESTING
  if (mpmc_shm_test_data_fallocate_should_fail()) {
    return MPMC_SHM_NO_SPACE;
  }
#endif
#endif
  return MPMC_SHM_OK;
}

static mpmc_shm_status mpmc_shm_create_handle(
    int shm_fd, int live_fd, void *base, const mpmc_shm_layout *layout,
    const mpmc_shm_names *names, const mpmc_shm_anchor_info *anchor,
    const uint8_t anchor_nonce[MPMC_SHM_NONCE_BYTES],
    const uint8_t live_nonce[MPMC_SHM_NONCE_BYTES],
    const uint8_t generation[MPMC_SHM_NONCE_BYTES], mpmc_shm **out) {
  mpmc_shm *channel = (mpmc_shm *)calloc(1, sizeof(*channel));
  if (channel == NULL) {
    return MPMC_SHM_IO;
  }
  if (flock(live_fd, LOCK_SH) != 0) {
    free(channel);
    return MPMC_SHM_IO;
  }
  struct stat live_stat;
  struct stat shm_stat;
  if (fstat(live_fd, &live_stat) != 0 || fstat(shm_fd, &shm_stat) != 0) {
    free(channel);
    return MPMC_SHM_IO;
  }
  mpmc_shm_handle_fill(channel, base, layout->total_bytes, layout, live_fd,
                       anchor, names, anchor_nonce, live_nonce, generation,
                       &live_stat, &shm_stat);
  *out = channel;
  return MPMC_SHM_OK;
}

static mpmc_shm_status
mpmc_shm_create_attempt(int shm_fd, int live_fd, const mpmc_shm_names *names,
                        const mpmc_shm_layout *layout, const char *name,
                        const uint8_t anchor_nonce[MPMC_SHM_NONCE_BYTES],
                        const uint8_t live_nonce[MPMC_SHM_NONCE_BYTES],
                        const uint8_t generation[MPMC_SHM_NONCE_BYTES],
                        const mpmc_shm_anchor_info *anchor, void **base_out,
                        mpmc_shm **out) {
  *base_out = MAP_FAILED;
  /* Bind the object to this .live record before any other creation step.
   * A crash before this write is intentionally not auto-recoverable: neither
   * the .live record nor an object witness can authenticate ownership.  The
   * size is set once: macOS rejects a second resize of a POSIX shm object. */
  mpmc_shm_status status = mpmc_shm_create_resize(shm_fd, layout);
  if (status != MPMC_SHM_OK) {
    return status;
  }
  /* Reserve the prefix page before touching any mapping so a full /dev/shm
   * returns NoSpace instead of SIGBUS when the witness is published. */
  status = mpmc_shm_create_reserve_prefix(shm_fd);
  if (status != MPMC_SHM_OK) {
    return status;
  }
  if (!mpmc_shm_write_recovery_witness(shm_fd, live_nonce, anchor_nonce,
                                       names->public_hash)) {
    return MPMC_SHM_IO;
  }
  mpmc_shm_test_hook(MPMC_SHM_TEST_CRASH_AFTER_SHM_OPEN);

  status = mpmc_shm_create_validate(shm_fd, layout);
  if (status != MPMC_SHM_OK) {
    return status;
  }
  mpmc_shm_test_hook(MPMC_SHM_TEST_CRASH_AFTER_FTRUNCATE);
  mpmc_shm_test_hook(MPMC_SHM_TEST_CRASH_AFTER_PREFIX_FALLOCATE);

  status = mpmc_shm_create_commit_prefix(shm_fd, name, anchor_nonce, live_nonce,
                                         generation, layout);
  if (status != MPMC_SHM_OK) {
    return status;
  }
  mpmc_shm_test_hook(MPMC_SHM_TEST_CRASH_AFTER_PREFIX_COMMIT);

  status = mpmc_shm_create_reserve_data(shm_fd, layout);
  if (status != MPMC_SHM_OK) {
    return status;
  }

  void *base = mpmc_shm_map(shm_fd, layout->total_bytes);
  if (base == MAP_FAILED) {
    return MPMC_SHM_IO;
  }
  *base_out = base;

  status = mpmc_shm_initialize_object((uint8_t *)base, layout, name,
                                      anchor_nonce, live_nonce, generation);
  if (status != MPMC_SHM_OK) {
    return status;
  }
  /* The header magic is visible, but the creator may still die before the
   * COMMITTED record; that state is intentionally reclaimable (prefix and
   * header authenticate). */
  /* The .live record was written once before shm_open and is never rewritten
   * while this generation is named.  A crash cannot leave a checksum-invalid
   * authoritative record after the prefix commits. */
  return mpmc_shm_create_handle(shm_fd, live_fd, base, layout, names, anchor,
                                anchor_nonce, live_nonce, generation, out);
}

static void mpmc_shm_create_rollback(int shm_fd, void *base,
                                     const mpmc_shm_names *names,
                                     const mpmc_shm_layout *layout) {
  if (base != MAP_FAILED) {
    (void)munmap(base, (size_t)layout->total_bytes);
  }
  if (shm_fd >= 0) {
    if (mpmc_shm_shm_fd_still_named(shm_fd, names->shm)) {
      (void)shm_unlink(names->shm);
    }
    close(shm_fd);
  }
}

static mpmc_shm_status
mpmc_shm_create_fresh(int dir_fd, int live_fd, const mpmc_shm_names *names,
                      const mpmc_shm_layout *layout, const char *name,
                      const uint8_t anchor_nonce[MPMC_SHM_NONCE_BYTES],
                      const mpmc_shm_anchor_info *anchor, mpmc_shm **out) {
  uint8_t generation[MPMC_SHM_NONCE_BYTES];
  uint8_t live_nonce[MPMC_SHM_NONCE_BYTES];
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
  memset(generation, 0, sizeof(generation));
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
  memset(live_nonce, 0, sizeof(live_nonce));

  if (!mpmc_shm_create_nonces(generation, live_nonce)) {
    return MPMC_SHM_IO;
  }

  /* Do not overwrite a record for an object that already exists.  Under the
   * namespace lock an object here means this create lost a race or a stale
   * generation is present; the normal connect path will classify/reclaim it
   * without destroying its nonce witness. */
  mpmc_shm_status status = mpmc_shm_create_probe_absent(names);
  if (status != MPMC_SHM_OK) {
    return status;
  }

  /* The .live record is written once under .live EX before shm_open and is
   * never rewritten while this generation is named.  It is a nonce witness,
   * not ownership evidence, and never authorizes an unlink. */
  if (!mpmc_shm_write_live_record(
          live_fd, live_nonce,
          (live_record_fields){MPMC_SHM_LIVE_CREATING, names->public_hash})) {
    return MPMC_SHM_IO;
  }
  mpmc_shm_test_hook(MPMC_SHM_TEST_CRASH_AFTER_LIVE_WRITE);
  if (!mpmc_shm_revalidate_sidecar((sidecar_fds){live_fd, dir_fd},
                                   names->live)) {
    return MPMC_SHM_MISMATCH;
  }

  int shm_fd = mpmc_shm_create_exclusive(names->shm);
  if (shm_fd < 0) {
    int error = errno;
    return error == EEXIST ? MPMC_SHM_NAME_COLLISION
                           : mpmc_shm_status_from_errno(error);
  }
  void *base = MAP_FAILED;
  status = mpmc_shm_create_attempt(shm_fd, live_fd, names, layout, name,
                                   anchor_nonce, live_nonce, generation, anchor,
                                   &base, out);
  if (status == MPMC_SHM_OK) {
    close(shm_fd);
    return MPMC_SHM_OK;
  }
  mpmc_shm_create_rollback(shm_fd, base, names, layout);
  return status;
}

typedef struct reclaim_fds {
  int dir_fd;
  int shm_fd;
} reclaim_fds;

static int mpmc_shm_reclaim_read_record(int live_fd,
                                        mpmc_shm_live_record *record) {
  if (mpmc_shm_read_live_record(live_fd, record)) {
    return 1;
  }
  /* The caller holds .live EX.  A short/zero record is retried under SH for
   * a bounded interval; the record is still only a nonce witness. */
  return mpmc_shm_read_live_record_ex(live_fd, record);
}

static mpmc_shm_status
mpmc_shm_reclaim_validate(const void *header_map, uint64_t size,
                          reclaim_fds fds, int live_fd,
                          const mpmc_shm_names *names, const char *name,
                          const uint8_t anchor_nonce[MPMC_SHM_NONCE_BYTES]) {
  const mpmc_shm_prefix *prefix = (const mpmc_shm_prefix *)header_map;
  if (!mpmc_shm_prefix_valid(prefix, size)) {
    /* No authenticated prefix: fail closed.  A post-witness object may be
     * recovered explicitly with mpmc_shm_recover; a pre-witness object is a
     * manual-recovery event.  Automatic reclaim does not unlink either. */
    return MPMC_SHM_CORRUPT;
  }
  if (prefix->version != MPMC_SHM_PREFIX_VERSION ||
      prefix->prefix_bytes != MPMC_SHM_PREFIX_BYTES) {
    return MPMC_SHM_VERSION_MISMATCH;
  }
  mpmc_shm_live_record record;
  if (!mpmc_shm_reclaim_read_record(live_fd, &record)) {
    return MPMC_SHM_MISMATCH;
  }
  if (!mpmc_shm_revalidate_sidecar((sidecar_fds){live_fd, fds.dir_fd},
                                   names->live)) {
    return MPMC_SHM_MISMATCH;
  }
  if (record.name_hash != names->public_hash) {
    return MPMC_SHM_MISMATCH;
  }
  if (!mpmc_shm_prefix_identity_matches(prefix, name, anchor_nonce,
                                        record.nonce)) {
    return MPMC_SHM_MISMATCH;
  }

  /* If a ready header is present, the version-independent prefix and the
   * versioned header must agree.  A header of another version is reclaimed
   * on prefix authentication alone, as the design requires. */
  const mpmc_shm_header *header =
      (const mpmc_shm_header *)((const uint8_t *)header_map +
                                MPMC_SHM_HEADER_OFFSET);
  uint64_t header_magic = __atomic_load_n(&header->magic, __ATOMIC_ACQUIRE);
  if (header_magic == MPMC_SHM_MAGIC && header->version == MPMC_SHM_VERSION &&
      header->abi == MPMC_SHM_ABI) {
    return mpmc_shm_header_prefix_matches(header, prefix) ? MPMC_SHM_OK
                                                          : MPMC_SHM_CORRUPT;
  }
  if (header_magic != 0 && header_magic != MPMC_SHM_MAGIC) {
    return MPMC_SHM_CORRUPT;
  }
  return MPMC_SHM_OK;
}

static mpmc_shm_status mpmc_shm_reclaim_existing(
    reclaim_fds fds, uint64_t size, const mpmc_shm_names *names,
    const mpmc_shm_layout *layout, const char *name,
    const uint8_t anchor_nonce[MPMC_SHM_NONCE_BYTES], int live_fd) {
  (void)layout;
  void *header_map = mmap(NULL, MPMC_SHM_HEADER_BYTES, PROT_READ | PROT_WRITE,
                          MAP_SHARED, fds.shm_fd, 0);
  if (header_map == MAP_FAILED) {
    return MPMC_SHM_IO;
  }
  mpmc_shm_status status = mpmc_shm_reclaim_validate(
      header_map, size, fds, live_fd, names, name, anchor_nonce);
  if (status == MPMC_SHM_OK &&
      !mpmc_shm_shm_fd_still_named(fds.shm_fd, names->shm)) {
    /* Never unlink a same-name inode that replaced the one inspected. */
    status = MPMC_SHM_MISMATCH;
  } else if (status == MPMC_SHM_OK && shm_unlink(names->shm) != 0 &&
             errno != ENOENT) {
    status = mpmc_shm_status_from_errno(errno);
  }
  (void)munmap(header_map, MPMC_SHM_HEADER_BYTES);
  return status;
}

static mpmc_shm_status
mpmc_shm_attach_validate(const void *header_map, uint64_t size,
                         sidecar_fds live, const mpmc_shm_names *names,
                         const mpmc_shm_layout *layout, const char *name,
                         const uint8_t anchor_nonce[MPMC_SHM_NONCE_BYTES],
                         uint8_t live_nonce[MPMC_SHM_NONCE_BYTES],
                         uint8_t generation[MPMC_SHM_NONCE_BYTES]) {
  const mpmc_shm_prefix *prefix = (const mpmc_shm_prefix *)header_map;
  const mpmc_shm_header *header =
      (const mpmc_shm_header *)((const uint8_t *)header_map +
                                MPMC_SHM_HEADER_OFFSET);
  mpmc_shm_live_record record;

  if (!mpmc_shm_prefix_valid(prefix, size)) {
    return MPMC_SHM_CORRUPT;
  }
  if (prefix->version != MPMC_SHM_PREFIX_VERSION ||
      prefix->prefix_bytes != MPMC_SHM_PREFIX_BYTES) {
    return MPMC_SHM_VERSION_MISMATCH;
  }
  if (!mpmc_shm_read_live_record_reader(live.fd, &record)) {
    return MPMC_SHM_MISMATCH;
  }
  if (!mpmc_shm_revalidate_sidecar(live, names->live)) {
    return MPMC_SHM_MISMATCH;
  }
  if (record.name_hash != names->public_hash) {
    return MPMC_SHM_MISMATCH;
  }
  if (!mpmc_shm_prefix_identity_matches(prefix, name, anchor_nonce,
                                        record.nonce)) {
    return MPMC_SHM_MISMATCH;
  }
  uint64_t header_magic = __atomic_load_n(&header->magic, __ATOMIC_ACQUIRE);
  if (header_magic == 0) {
    /* A holder exists but the ready word is not published.  This should not
     * happen under the protocol; report a retryable busy state rather than
     * guessing at a partially initialised header. */
    return MPMC_SHM_BUSY;
  }
  if (header_magic != MPMC_SHM_MAGIC) {
    return MPMC_SHM_CORRUPT;
  }
  if (header->version != MPMC_SHM_VERSION || header->abi != MPMC_SHM_ABI ||
      header->kernel_abi != mpmc_shm_kernel_abi() ||
      header->kernel_abi64 != mpmc_shm_kernel_abi64() ||
      header->mode_flags != 0 ||
      (header->atomic_abi & mpmc_shm_atomic_abi()) == 0) {
    return MPMC_SHM_VERSION_MISMATCH;
  }
  if (!mpmc_shm_header_prefix_matches(header, prefix)) {
    return MPMC_SHM_CORRUPT;
  }
  if (!mpmc_shm_compute_matches_header(header, layout, name) ||
      memcmp(header->anchor_nonce, anchor_nonce, MPMC_SHM_NONCE_BYTES) != 0 ||
      memcmp(header->live_nonce, record.nonce, MPMC_SHM_NONCE_BYTES) != 0 ||
      memcmp(header->generation, prefix->generation, MPMC_SHM_NONCE_BYTES) !=
          0) {
    return MPMC_SHM_MISMATCH;
  }
  if (__atomic_load_n(&header->removed, __ATOMIC_ACQUIRE) != 0) {
    return MPMC_SHM_BUSY;
  }
  if (size < layout->total_bytes) {
    return MPMC_SHM_CORRUPT;
  }
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
  memcpy(live_nonce, record.nonce, MPMC_SHM_NONCE_BYTES);
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
  memcpy(generation, header->generation, MPMC_SHM_NONCE_BYTES);
  return MPMC_SHM_OK;
}

static mpmc_shm_status
mpmc_shm_attach_holders(int dir_fd, int live_fd, const mpmc_shm_names *names,
                        const mpmc_shm_layout *layout, const char *name,
                        const uint8_t anchor_nonce[MPMC_SHM_NONCE_BYTES],
                        const mpmc_shm_anchor_info *anchor, mpmc_shm **out) {
  int shm_fd = mpmc_shm_open_existing(names->shm);
  if (shm_fd < 0) {
    return errno == ENOENT ? MPMC_SHM_BUSY : mpmc_shm_status_from_errno(errno);
  }
  uint64_t size = 0;
  mpmc_shm_status status =
      (mpmc_shm_status)mpmc_shm_validate_shm_fd(shm_fd, &size);
  if (status != MPMC_SHM_OK) {
    close(shm_fd);
    return status;
  }
  if (size < MPMC_SHM_HEADER_BYTES) {
    close(shm_fd);
    return MPMC_SHM_CORRUPT;
  }

  void *header_map = mmap(NULL, MPMC_SHM_HEADER_BYTES, PROT_READ | PROT_WRITE,
                          MAP_SHARED, shm_fd, 0);
  if (header_map == MAP_FAILED) {
    close(shm_fd);
    return MPMC_SHM_IO;
  }
  uint8_t live_nonce[MPMC_SHM_NONCE_BYTES];
  uint8_t generation[MPMC_SHM_NONCE_BYTES];
  status = mpmc_shm_attach_validate(
      header_map, size, (sidecar_fds){live_fd, dir_fd}, names, layout, name,
      anchor_nonce, live_nonce, generation);
  (void)munmap(header_map, MPMC_SHM_HEADER_BYTES);
  if (status != MPMC_SHM_OK) {
    close(shm_fd);
    return status;
  }

  void *base = mpmc_shm_map(shm_fd, layout->total_bytes);
  if (base == MAP_FAILED) {
    close(shm_fd);
    return MPMC_SHM_IO;
  }
  if (!mpmc_shm_validate_queues((const uint8_t *)base, layout)) {
    (void)munmap(base, (size_t)layout->total_bytes);
    close(shm_fd);
    return MPMC_SHM_CORRUPT;
  }
  int shared = mpmc_shm_try_lock_shared(live_fd);
  if (shared != 0) {
    (void)munmap(base, (size_t)layout->total_bytes);
    close(shm_fd);
    return shared == -EWOULDBLOCK ? MPMC_SHM_BUSY
                                  : mpmc_shm_status_from_errno(-shared);
  }
  /* The .live path must still be the inode whose SH lock we now hold, and the
   * shm object must still be the one inspected at this name. */
  if (!mpmc_shm_revalidate_sidecar((sidecar_fds){live_fd, dir_fd},
                                   names->live) ||
      !mpmc_shm_shm_fd_still_named(shm_fd, names->shm)) {
    (void)munmap(base, (size_t)layout->total_bytes);
    close(shm_fd);
    return MPMC_SHM_MISMATCH;
  }

  mpmc_shm *channel = (mpmc_shm *)calloc(1, sizeof(*channel));
  if (channel == NULL) {
    (void)munmap(base, (size_t)layout->total_bytes);
    close(shm_fd);
    return MPMC_SHM_IO;
  }
  struct stat live_stat;
  struct stat shm_stat;
  if (fstat(live_fd, &live_stat) != 0 || fstat(shm_fd, &shm_stat) != 0) {
    (void)munmap(base, (size_t)layout->total_bytes);
    free(channel);
    close(shm_fd);
    return MPMC_SHM_IO;
  }
  mpmc_shm_handle_fill(channel, base, layout->total_bytes, layout, live_fd,
                       anchor, names, anchor_nonce, live_nonce, generation,
                       &live_stat, &shm_stat);
  close(shm_fd);
  *out = channel;
  return MPMC_SHM_OK;
}

static mpmc_shm_status
mpmc_shm_create_or_reclaim(int dir_fd, int live_fd, const mpmc_shm_names *names,
                           const mpmc_shm_layout *layout, const char *name,
                           const uint8_t anchor_nonce[MPMC_SHM_NONCE_BYTES],
                           const mpmc_shm_anchor_info *anchor, mpmc_shm **out) {
  int shm_fd = mpmc_shm_open_existing(names->shm);
  if (shm_fd >= 0) {
    uint64_t size = 0;
    mpmc_shm_status status =
        (mpmc_shm_status)mpmc_shm_validate_shm_fd(shm_fd, &size);
    if (status != MPMC_SHM_OK) {
      close(shm_fd);
      return status;
    }
    if (size < MPMC_SHM_HEADER_BYTES) {
      close(shm_fd);
      return MPMC_SHM_CORRUPT;
    }
    status =
        mpmc_shm_reclaim_existing((reclaim_fds){dir_fd, shm_fd}, size, names,
                                  layout, name, anchor_nonce, live_fd);
    close(shm_fd);
    if (status != MPMC_SHM_OK) {
      return status;
    }
  } else if (errno != ENOENT) {
    return mpmc_shm_status_from_errno(errno);
  }
  return mpmc_shm_create_fresh(dir_fd, live_fd, names, layout, name,
                               anchor_nonce, anchor, out);
}

static mpmc_shm_status
mpmc_shm_connect_environment(const mpmc_shm_config *config,
                             mpmc_shm_layout *layout) {
  mpmc_shm_status status = mpmc_shm_validate_config(config, layout);
  if (status != MPMC_SHM_OK) {
    return status;
  }
  if (mpmc_shm_current_epoch() == 0 || !mpmc_cell_lock_free()) {
    return MPMC_SHM_UNSUPPORTED;
  }
  return MPMC_SHM_OK;
}

static mpmc_shm_status mpmc_shm_connect_resolve(const char *name,
                                                mpmc_shm_anchor_info *anchor,
                                                mpmc_shm_names *names,
                                                int *dir_fd) {
  mpmc_shm_status status =
      (mpmc_shm_status)mpmc_shm_anchor_resolve(anchor, dir_fd);
  if (status != MPMC_SHM_OK) {
    return status;
  }
  return mpmc_shm_build_names(name, anchor, names);
}

static mpmc_shm_status
mpmc_shm_open_namespace_lock(int dir_fd, const mpmc_shm_anchor_info *anchor,
                             const char *lock_name, int timeout_ms,
                             int *lock_fd) {
  int descriptor = mpmc_shm_open_sidecar(dir_fd, lock_name);
  if (descriptor < 0) {
    return mpmc_shm_status_from_errno(-descriptor);
  }
  int lock_status =
      mpmc_shm_lock_timeout((lock_request){descriptor, LOCK_EX, timeout_ms});
  if (lock_status != 0) {
    close(descriptor);
    return mpmc_shm_status_from_errno(-lock_status);
  }
  /* The anchor and namespace sidecar must be the same inodes that were opened
   * and resolved before the lock.  A replacement is a different generation;
   * fail closed without touching the shm object. */
  if (!mpmc_shm_revalidate_anchor(anchor, dir_fd) ||
      !mpmc_shm_revalidate_sidecar((sidecar_fds){descriptor, dir_fd},
                                   lock_name)) {
    close(descriptor);
    return MPMC_SHM_MISMATCH;
  }
  *lock_fd = descriptor;
  return MPMC_SHM_OK;
}

static mpmc_shm_status mpmc_shm_open_live_sidecar(int dir_fd,
                                                  const mpmc_shm_names *names,
                                                  int *live_fd) {
  int descriptor = mpmc_shm_open_sidecar(dir_fd, names->live);
  if (descriptor < 0) {
    return mpmc_shm_status_from_errno(-descriptor);
  }
  *live_fd = descriptor;
  return MPMC_SHM_OK;
}

static mpmc_shm_status
mpmc_shm_connect_dispatch(int dir_fd, int live_fd, const mpmc_shm_names *names,
                          const mpmc_shm_layout *layout, const char *name,
                          const uint8_t anchor_nonce[MPMC_SHM_NONCE_BYTES],
                          const mpmc_shm_anchor_info *anchor,
                          mpmc_shm **channel) {
  int probe = mpmc_shm_try_lock_exclusive(live_fd);
  if (probe == 0) {
    return mpmc_shm_create_or_reclaim(dir_fd, live_fd, names, layout, name,
                                      anchor_nonce, anchor, channel);
  }
  if (probe == -EWOULDBLOCK) {
    return mpmc_shm_attach_holders(dir_fd, live_fd, names, layout, name,
                                   anchor_nonce, anchor, channel);
  }
  return mpmc_shm_status_from_errno(-probe);
}

static mpmc_shm *mpmc_shm_connect_finish(mpmc_shm_status status,
                                         mpmc_shm *channel, int live_fd,
                                         int lock_fd, int dir_fd,
                                         mpmc_shm_status *error) {
  if (channel == NULL && live_fd >= 0) {
    close(live_fd);
  }
  /* On success, ownership of live_fd moved into the handle. */
  if (lock_fd >= 0) {
    (void)flock(lock_fd, LOCK_UN);
    close(lock_fd);
  }
  if (dir_fd >= 0) {
    close(dir_fd);
  }
  if (status == MPMC_SHM_OK && channel == NULL) {
    status = MPMC_SHM_IO;
  }
  if (error != NULL) {
    *error = status;
  }
  return status == MPMC_SHM_OK ? channel : NULL;
}

mpmc_shm *mpmc_shm_connect(const char *name, const mpmc_shm_config *config,
                           mpmc_shm_status *error) {
  mpmc_shm_status status = MPMC_SHM_OK;
  mpmc_shm *channel = NULL;
  mpmc_shm_anchor_info anchor;
  mpmc_shm_names names;
  mpmc_shm_layout layout;
  int dir_fd = -1;
  int lock_fd = -1;
  int live_fd = -1;

  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
  memset(&anchor, 0, sizeof(anchor));
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
  memset(&names, 0, sizeof(names));
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
  memset(&layout, 0, sizeof(layout));

  status = mpmc_shm_validate_name(name);
  if (status == MPMC_SHM_OK) {
    status = mpmc_shm_connect_environment(config, &layout);
  }
  if (status == MPMC_SHM_OK) {
    status = mpmc_shm_connect_resolve(name, &anchor, &names, &dir_fd);
  }
  if (status == MPMC_SHM_OK) {
    status = mpmc_shm_open_namespace_lock(dir_fd, &anchor, names.lock,
                                          MPMC_SHM_CONNECT_LOCK_MS, &lock_fd);
  }
  if (status == MPMC_SHM_OK) {
    status = mpmc_shm_open_live_sidecar(dir_fd, &names, &live_fd);
  }
  if (status == MPMC_SHM_OK) {
    status = mpmc_shm_connect_dispatch(dir_fd, live_fd, &names, &layout, name,
                                       anchor.nonce, &anchor, &channel);
  }
  return mpmc_shm_connect_finish(status, channel, live_fd, lock_fd, dir_fd,
                                 error);
}

/* ------------------------------------------------------------------------- */
/* Close and removal                                                         */
/* ------------------------------------------------------------------------- */

static int mpmc_shm_close_open_dir(const mpmc_shm *channel) {
  int dir_fd =
      open(channel->dir_path, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
  if (dir_fd < 0) {
    return -1;
  }
  struct stat dir_stat;
  if (fstat(dir_fd, &dir_stat) != 0 || !mpmc_shm_dir_is_private(&dir_stat) ||
      dir_stat.st_dev != channel->dir_dev ||
      dir_stat.st_ino != channel->dir_ino) {
    close(dir_fd);
    return -1;
  }
  return dir_fd;
}

static int mpmc_shm_close_open_lock(const mpmc_shm *channel, int dir_fd,
                                    mpmc_shm_anchor_info *anchor) {
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
  memset(anchor, 0, sizeof(*anchor));
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
  memcpy(anchor->dir_path, channel->dir_path, strlen(channel->dir_path) + 1);
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
  memcpy(anchor->nonce, channel->anchor_nonce, sizeof(anchor->nonce));
  anchor->dir_dev = channel->dir_dev;
  anchor->dir_ino = channel->dir_ino;
  anchor->anchor_dev = channel->anchor_dev;
  anchor->anchor_ino = channel->anchor_ino;

  int lock_fd = mpmc_shm_open_sidecar(dir_fd, channel->lock_name);
  if (lock_fd < 0) {
    return -1;
  }
  int lock_status = mpmc_shm_lock_timeout(
      (lock_request){lock_fd, LOCK_EX, MPMC_SHM_CLOSE_LOCK_MS});
  if (lock_status != 0) {
    close(lock_fd);
    return -1;
  }
  if (!mpmc_shm_revalidate_anchor(anchor, dir_fd) ||
      !mpmc_shm_revalidate_sidecar((sidecar_fds){lock_fd, dir_fd},
                                   channel->lock_name)) {
    (void)flock(lock_fd, LOCK_UN);
    close(lock_fd);
    return -1;
  }
  return lock_fd;
}

static int mpmc_shm_close_live_identity(const mpmc_shm *channel, int dir_fd,
                                        int live_fd) {
  struct stat live_stat;
  /* The reopened .live must be the same inode this handle locked for its
   * lifetime; a replacement at the path is a different generation and is
   * never touched, let alone unlinked. */
  return mpmc_shm_revalidate_sidecar((sidecar_fds){live_fd, dir_fd},
                                     channel->live_name) &&
         fstat(live_fd, &live_stat) == 0 &&
         live_stat.st_dev == channel->live_dev &&
         live_stat.st_ino == channel->live_ino;
}

static int
mpmc_shm_close_read_object_name(const mpmc_shm *channel, int live_fd,
                                char object_name[MPMC_SHM_NAME_MAX + 1]) {
  mpmc_shm_live_record record;
  if (!mpmc_shm_read_live_record(live_fd, &record) ||
      memcmp(record.nonce, channel->live_nonce, sizeof(channel->live_nonce)) !=
          0) {
    return 0;
  }
  const mpmc_shm_prefix *prefix = (const mpmc_shm_prefix *)channel->base;
  if (!mpmc_shm_prefix_valid(prefix, channel->map_bytes) ||
      prefix->name_len == 0 || prefix->name_len > MPMC_SHM_NAME_MAX) {
    return 0;
  }
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
  memcpy(object_name, prefix->name, prefix->name_len);
  object_name[prefix->name_len] = '\0';
  return mpmc_shm_prefix_identity_matches(
      prefix, object_name, channel->anchor_nonce, channel->live_nonce);
}

static int mpmc_shm_close_mapping_matches(const mpmc_shm *channel,
                                          const void *object_map,
                                          uint64_t shm_size,
                                          const char *object_name) {
  const mpmc_shm_prefix *prefix = (const mpmc_shm_prefix *)object_map;
  const mpmc_shm_header *header =
      (const mpmc_shm_header *)((const uint8_t *)object_map +
                                MPMC_SHM_HEADER_OFFSET);
  return mpmc_shm_prefix_valid(prefix, shm_size) &&
         mpmc_shm_prefix_identity_matches(
             prefix, object_name, channel->anchor_nonce, channel->live_nonce) &&
         memcmp(prefix->generation, channel->generation,
                sizeof(channel->generation)) == 0 &&
         __atomic_load_n(&header->magic, __ATOMIC_ACQUIRE) == MPMC_SHM_MAGIC &&
         mpmc_shm_header_prefix_matches(header, prefix) &&
         memcmp(header->generation, channel->generation,
                sizeof(channel->generation)) == 0 &&
         memcmp(header->anchor_nonce, channel->anchor_nonce,
                sizeof(channel->anchor_nonce)) == 0 &&
         memcmp(header->live_nonce, channel->live_nonce,
                sizeof(channel->live_nonce)) == 0;
}

static int mpmc_shm_close_object_matches(const mpmc_shm *channel,
                                         const char *object_name) {
  int shm_fd = mpmc_shm_open_existing(channel->shm_name);
  if (shm_fd < 0) {
    return 0;
  }
  struct stat shm_stat;
  uint64_t shm_size = 0;
  int matches = 0;
  if (mpmc_shm_validate_shm_fd(shm_fd, &shm_size) == MPMC_SHM_OK &&
      shm_size >= MPMC_SHM_HEADER_BYTES && fstat(shm_fd, &shm_stat) == 0 &&
      shm_stat.st_dev == channel->shm_dev &&
      shm_stat.st_ino == channel->shm_ino) {
    void *object_map =
        mmap(NULL, MPMC_SHM_HEADER_BYTES, PROT_READ, MAP_SHARED, shm_fd, 0);
    if (object_map != MAP_FAILED) {
      matches = mpmc_shm_close_mapping_matches(channel, object_map, shm_size,
                                               object_name);
      (void)munmap(object_map, MPMC_SHM_HEADER_BYTES);
    }
  }
  close(shm_fd);
  return matches;
}

static void mpmc_shm_close_last_object(const mpmc_shm *channel, int dir_fd,
                                       int live_fd) {
  if (!mpmc_shm_close_live_identity(channel, dir_fd, live_fd)) {
    return;
  }
  if (mpmc_shm_try_lock_exclusive(live_fd) != 0) {
    return;
  }
  /* Revalidate the name after EX: a replacement between the open and the
   * lock must not let this close act on the old generation. */
  if (!mpmc_shm_close_live_identity(channel, dir_fd, live_fd)) {
    return;
  }
  char object_name[MPMC_SHM_NAME_MAX + 1];
  if (!mpmc_shm_close_read_object_name(channel, live_fd, object_name)) {
    return;
  }
  if (mpmc_shm_close_object_matches(channel, object_name)) {
    (void)shm_unlink(channel->shm_name);
  }
}

/* Bounded last-close cleanup.  A timeout or any validation failure simply
 * skips cleanup; the next connect reclaims an authenticated object. */
static void mpmc_shm_last_close_attempt(mpmc_shm *channel) {
  int dir_fd = mpmc_shm_close_open_dir(channel);
  if (dir_fd < 0) {
    return;
  }
  mpmc_shm_anchor_info anchor;
  int lock_fd = mpmc_shm_close_open_lock(channel, dir_fd, &anchor);
  if (lock_fd < 0) {
    close(dir_fd);
    return;
  }

  /* Drop this handle's SH lock before probing EX for the last-holder case. */
  if (channel->live_fd >= 0) {
    close(channel->live_fd);
    channel->live_fd = -1;
  }
  int live_fd = mpmc_shm_open_sidecar(dir_fd, channel->live_name);
  if (live_fd >= 0) {
    mpmc_shm_close_last_object(channel, dir_fd, live_fd);
    close(live_fd);
  }
  (void)flock(lock_fd, LOCK_UN);
  close(lock_fd);
  close(dir_fd);
}

void mpmc_shm_close(mpmc_shm *channel) {
  if (!mpmc_shm_handle_valid(channel)) {
    return;
  }
  if (mpmc_shm_handle_is_current(channel)) {
    mpmc_shm_last_close_attempt(channel);
  }
  /* A stale-epoch handle only closes inherited descriptors and unmaps.  It
   * never unlinks, releases a slot, or unlocks an inherited .live lock. */
  mpmc_shm_handle_release(channel);
}

static mpmc_shm_status mpmc_shm_remove_open_shm(const char *shm_name,
                                                int *shm_fd, uint64_t *size) {
  int descriptor = mpmc_shm_open_existing(shm_name);
  if (descriptor < 0) {
    return errno == ENOENT ? MPMC_SHM_NOT_FOUND
                           : mpmc_shm_status_from_errno(errno);
  }
  uint64_t bytes = 0;
  mpmc_shm_status status =
      (mpmc_shm_status)mpmc_shm_validate_shm_fd(descriptor, &bytes);
  if (status == MPMC_SHM_OK && bytes < MPMC_SHM_HEADER_BYTES) {
    status = MPMC_SHM_CORRUPT;
  }
  if (status != MPMC_SHM_OK) {
    close(descriptor);
    return status;
  }
  *shm_fd = descriptor;
  *size = bytes;
  return MPMC_SHM_OK;
}

typedef struct remove_fds {
  int shm_fd;
  int live_fd;
  int lock_fd;
  int dir_fd;
} remove_fds;

typedef struct remove_flags {
  int ready_compatible;
  int version_incompatible;
} remove_flags;

static int mpmc_shm_remove_revalidate(const mpmc_shm_anchor_info *anchor,
                                      remove_fds fds,
                                      const mpmc_shm_names *names) {
  /* Revalidate every authority against the just-locked inodes before any
   * mark or unlink.  A replacement is a different generation. */
  return mpmc_shm_revalidate_anchor(anchor, fds.dir_fd) &&
         mpmc_shm_revalidate_sidecar((sidecar_fds){fds.lock_fd, fds.dir_fd},
                                     names->lock) &&
         mpmc_shm_revalidate_sidecar((sidecar_fds){fds.live_fd, fds.dir_fd},
                                     names->live) &&
         mpmc_shm_shm_fd_still_named(fds.shm_fd, names->shm);
}

static mpmc_shm_status
mpmc_shm_remove_validate(const void *header_map, uint64_t size,
                         sidecar_fds live, const mpmc_shm_names *names,
                         const char *name, const mpmc_shm_anchor_info *anchor,
                         const mpmc_shm_nonce *expected, remove_flags *flags) {
  flags->ready_compatible = 0;
  flags->version_incompatible = 0;
  const mpmc_shm_prefix *prefix = (const mpmc_shm_prefix *)header_map;
  const mpmc_shm_header *header =
      (const mpmc_shm_header *)((const uint8_t *)header_map +
                                MPMC_SHM_HEADER_OFFSET);

  if (!mpmc_shm_prefix_valid(prefix, size)) {
    return MPMC_SHM_CORRUPT;
  }
  if (prefix->version != MPMC_SHM_PREFIX_VERSION ||
      prefix->prefix_bytes != MPMC_SHM_PREFIX_BYTES) {
    return MPMC_SHM_VERSION_MISMATCH;
  }
  mpmc_shm_live_record record;
  if (!mpmc_shm_read_live_record_reader(live.fd, &record) ||
      !mpmc_shm_revalidate_sidecar(live, names->live) ||
      record.name_hash != names->public_hash) {
    return MPMC_SHM_MISMATCH;
  }
  if (!mpmc_shm_prefix_identity_matches(prefix, name, anchor->nonce,
                                        record.nonce)) {
    return MPMC_SHM_MISMATCH;
  }
  if (expected != NULL &&
      memcmp(prefix->generation, expected,
             sizeof(expected->lo) + sizeof(expected->hi)) != 0) {
    return MPMC_SHM_MISMATCH;
  }

  uint64_t header_magic = __atomic_load_n(&header->magic, __ATOMIC_ACQUIRE);
  if (header_magic == MPMC_SHM_MAGIC) {
    if (header->version != MPMC_SHM_VERSION || header->abi != MPMC_SHM_ABI ||
        header->kernel_abi != mpmc_shm_kernel_abi() ||
        header->kernel_abi64 != mpmc_shm_kernel_abi64() ||
        header->mode_flags != 0 ||
        (header->atomic_abi & mpmc_shm_atomic_abi()) == 0) {
      flags->version_incompatible = 1;
    } else if (!mpmc_shm_header_prefix_matches(header, prefix)) {
      return MPMC_SHM_CORRUPT;
    } else {
      flags->ready_compatible = 1;
    }
  } else if (header_magic != 0) {
    return MPMC_SHM_CORRUPT;
  }

  if (expected != NULL && !flags->ready_compatible) {
    return flags->version_incompatible ? MPMC_SHM_VERSION_MISMATCH
                                       : MPMC_SHM_BUSY;
  }
  return MPMC_SHM_OK;
}

static mpmc_shm_status mpmc_shm_remove_act(mpmc_shm_header *header,
                                           remove_fds fds,
                                           const mpmc_shm_anchor_info *anchor,
                                           const mpmc_shm_names *names,
                                           remove_flags flags) {
  int exclusive = mpmc_shm_try_lock_exclusive(fds.live_fd);
  if (exclusive != 0 && exclusive != -EWOULDBLOCK) {
    return mpmc_shm_status_from_errno(-exclusive);
  }
  if (!mpmc_shm_remove_revalidate(anchor, fds, names)) {
    return MPMC_SHM_MISMATCH;
  }
  if (exclusive == -EWOULDBLOCK) {
    if (flags.ready_compatible) {
      __atomic_store_n(&header->removed, 1, __ATOMIC_RELEASE);
      return MPMC_SHM_OK;
    }
    return flags.version_incompatible ? MPMC_SHM_VERSION_MISMATCH
                                      : MPMC_SHM_BUSY;
  }
  if (flags.ready_compatible) {
    __atomic_store_n(&header->removed, 1, __ATOMIC_RELEASE);
  }
  if (shm_unlink(names->shm) != 0 && errno != ENOENT) {
    return mpmc_shm_status_from_errno(errno);
  }
  return MPMC_SHM_OK;
}

static mpmc_shm_status mpmc_shm_remove_finish(mpmc_shm_status status,
                                              void *header_map, int shm_fd,
                                              int live_fd, int lock_fd,
                                              int dir_fd,
                                              mpmc_shm_status *error) {
  if (header_map != MAP_FAILED) {
    (void)munmap(header_map, MPMC_SHM_HEADER_BYTES);
  }
  if (shm_fd >= 0) {
    close(shm_fd);
  }
  if (live_fd >= 0) {
    close(live_fd);
  }
  if (lock_fd >= 0) {
    (void)flock(lock_fd, LOCK_UN);
    close(lock_fd);
  }
  if (dir_fd >= 0) {
    close(dir_fd);
  }
  if (error != NULL) {
    *error = status;
  }
  return status;
}

static mpmc_shm_status mpmc_shm_remove_impl(const char *name,
                                            const mpmc_shm_nonce *expected,
                                            mpmc_shm_status *error) {
  mpmc_shm_anchor_info anchor;
  mpmc_shm_names names;
  int dir_fd = -1;
  int lock_fd = -1;
  int live_fd = -1;
  int shm_fd = -1;
  void *header_map = MAP_FAILED;
  uint64_t size = 0;

  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
  memset(&anchor, 0, sizeof(anchor));
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
  memset(&names, 0, sizeof(names));

  mpmc_shm_status status = mpmc_shm_validate_name(name);
  if (status == MPMC_SHM_OK) {
    status = (mpmc_shm_status)mpmc_shm_anchor_resolve(&anchor, &dir_fd);
  }
  if (status == MPMC_SHM_OK) {
    status = mpmc_shm_build_names(name, &anchor, &names);
  }
  if (status == MPMC_SHM_OK) {
    status = mpmc_shm_open_namespace_lock(dir_fd, &anchor, names.lock,
                                          MPMC_SHM_REMOVE_LOCK_MS, &lock_fd);
  }
  if (status == MPMC_SHM_OK) {
    status = mpmc_shm_open_live_sidecar(dir_fd, &names, &live_fd);
  }
  if (status == MPMC_SHM_OK) {
    status = mpmc_shm_remove_open_shm(names.shm, &shm_fd, &size);
  }
  if (status == MPMC_SHM_OK) {
    header_map = mmap(NULL, MPMC_SHM_HEADER_BYTES, PROT_READ | PROT_WRITE,
                      MAP_SHARED, shm_fd, 0);
    if (header_map == MAP_FAILED) {
      status = MPMC_SHM_IO;
    }
  }
  remove_flags flags = {0, 0};
  if (status == MPMC_SHM_OK) {
    /* The mapped header is writable even though most of this function only
     * validates it; `removed` is set before the object is unlinked. */
    status = mpmc_shm_remove_validate(header_map, size,
                                      (sidecar_fds){live_fd, dir_fd}, &names,
                                      name, &anchor, expected, &flags);
  }
  if (status == MPMC_SHM_OK) {
    status = mpmc_shm_remove_act(
        (mpmc_shm_header *)((uint8_t *)header_map + MPMC_SHM_HEADER_OFFSET),
        (remove_fds){shm_fd, live_fd, lock_fd, dir_fd}, &anchor, &names, flags);
  }
  return mpmc_shm_remove_finish(status, header_map, shm_fd, live_fd, lock_fd,
                                dir_fd, error);
}

mpmc_shm_status mpmc_shm_remove(const char *name, mpmc_shm_status *error) {
  return mpmc_shm_remove_impl(name, NULL, error);
}

mpmc_shm_status mpmc_shm_remove_if_generation(const char *name,
                                              mpmc_shm_nonce expected,
                                              mpmc_shm_status *error) {
  return mpmc_shm_remove_impl(name, &expected, error);
}

/*
 * Explicit operator recovery for the post-witness, pre-prefix creator-death
 * window.
 *
 * The normal connect path deliberately fails closed when an object exists but
 * no ownership prefix authenticates.  This call performs the same checks
 * under the namespace and .live locks and unlinks only a pre-prefix object
 * whose object-bound witness matches the CREATING .live record (nonce, anchor
 * nonce, and public-name hash).  A ready/authenticated generation is never
 * removed by this call; use mpmc_shm_remove for it.
 */
static mpmc_shm_status mpmc_shm_recover_open_shm(const char *shm_name,
                                                 int *shm_fd) {
  int descriptor = mpmc_shm_open_existing(shm_name);
  if (descriptor < 0) {
    return errno == ENOENT ? MPMC_SHM_NOT_FOUND
                           : mpmc_shm_status_from_errno(errno);
  }
  *shm_fd = descriptor;
  return MPMC_SHM_OK;
}

static mpmc_shm_status mpmc_shm_recover_validate_fd(int shm_fd) {
  struct stat metadata;
  if (fstat(shm_fd, &metadata) != 0 || metadata.st_size < 0) {
    return MPMC_SHM_IO;
  }
#if defined(__APPLE__)
  // NOLINTNEXTLINE(misc-include-cleaner): macOS SDK header model does not map <sys/stat.h> to S_IFMT
  if (!S_ISREG(metadata.st_mode) && (metadata.st_mode & S_IFMT) != 0) {
    return MPMC_SHM_PERMISSION;
  }
#else
  if (!S_ISREG(metadata.st_mode)) {
    return MPMC_SHM_PERMISSION;
  }
#endif
  if (metadata.st_uid != geteuid() ||
      ((unsigned)metadata.st_mode & (unsigned)MPMC_SHM_MODE_GROUP_OTHER_MASK) !=
          0) {
    return MPMC_SHM_PERMISSION;
  }
  /* The witness lives in the reserved first page after the header.  A
   * zero/short object has no object-bound witness and is never
   * auto-recovered. */
  size_t recovery_bytes =
      MPMC_SHM_RECOVERY_OFFSET + sizeof(mpmc_shm_recovery_witness);
  return (uint64_t)metadata.st_size < recovery_bytes ? MPMC_SHM_MISMATCH
                                                     : MPMC_SHM_OK;
}

static mpmc_shm_status mpmc_shm_recover_lock_live(int live_fd) {
  int exclusive = mpmc_shm_try_lock_exclusive(live_fd);
  if (exclusive == 0) {
    return MPMC_SHM_OK;
  }
  return exclusive == -EWOULDBLOCK ? MPMC_SHM_BUSY
                                   : mpmc_shm_status_from_errno(-exclusive);
}

static int mpmc_shm_recover_record_valid(int live_fd,
                                         const mpmc_shm_names *names,
                                         mpmc_shm_live_record *record) {
  return mpmc_shm_read_live_record(live_fd, record) &&
         record->name_hash == names->public_hash &&
         record->state == MPMC_SHM_LIVE_CREATING;
}

static mpmc_shm_status
mpmc_shm_recover_object(int shm_fd, const mpmc_shm_live_record *record,
                        const mpmc_shm_anchor_info *anchor,
                        const mpmc_shm_names *names) {
  size_t recovery_bytes =
      MPMC_SHM_RECOVERY_OFFSET + sizeof(mpmc_shm_recovery_witness);
  void *header_map =
      mmap(NULL, recovery_bytes, PROT_READ, MAP_SHARED, shm_fd, 0);
  if (header_map == MAP_FAILED) {
    return MPMC_SHM_IO;
  }
  const mpmc_shm_recovery_witness *witness =
      (const mpmc_shm_recovery_witness *)((const uint8_t *)header_map +
                                          MPMC_SHM_RECOVERY_OFFSET);
  /* A committed prefix means this is an authenticated generation; use
   * remove, not the pre-prefix recovery path. */
  const mpmc_shm_prefix *prefix = (const mpmc_shm_prefix *)header_map;
  mpmc_shm_status status = MPMC_SHM_OK;
  if (__atomic_load_n(&prefix->magic, __ATOMIC_ACQUIRE) ==
      MPMC_SHM_PREFIX_MAGIC) {
    status = MPMC_SHM_CORRUPT;
  } else if (!mpmc_shm_recovery_witness_valid(witness) ||
             memcmp(witness->live_nonce, record->nonce,
                    sizeof(witness->live_nonce)) != 0 ||
             memcmp(witness->anchor_nonce, anchor->nonce,
                    sizeof(witness->anchor_nonce)) != 0 ||
             witness->name_hash != names->public_hash ||
             !mpmc_shm_shm_fd_still_named(shm_fd, names->shm)) {
    status = MPMC_SHM_MISMATCH;
  } else if (shm_unlink(names->shm) != 0 && errno != ENOENT) {
    status = mpmc_shm_status_from_errno(errno);
  }
  (void)munmap(header_map, recovery_bytes);
  return status;
}

mpmc_shm_status mpmc_shm_recover(const char *name, mpmc_shm_status *error) {
  mpmc_shm_anchor_info anchor;
  mpmc_shm_names names;
  int dir_fd = -1;
  int lock_fd = -1;
  int live_fd = -1;
  int shm_fd = -1;
  mpmc_shm_live_record record;

  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
  memset(&record, 0, sizeof(record));
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
  memset(&anchor, 0, sizeof(anchor));
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
  memset(&names, 0, sizeof(names));
  mpmc_shm_status status = mpmc_shm_validate_name(name);
  if (status == MPMC_SHM_OK) {
    status = (mpmc_shm_status)mpmc_shm_anchor_resolve(&anchor, &dir_fd);
  }
  if (status == MPMC_SHM_OK) {
    status = mpmc_shm_build_names(name, &anchor, &names);
  }
  if (status == MPMC_SHM_OK) {
    status = mpmc_shm_open_namespace_lock(dir_fd, &anchor, names.lock,
                                          MPMC_SHM_REMOVE_LOCK_MS, &lock_fd);
  }
  if (status == MPMC_SHM_OK && !mpmc_shm_revalidate_anchor(&anchor, dir_fd)) {
    status = MPMC_SHM_MISMATCH;
  }
  if (status == MPMC_SHM_OK) {
    status = mpmc_shm_open_live_sidecar(dir_fd, &names, &live_fd);
  }
  if (status == MPMC_SHM_OK) {
    status = mpmc_shm_recover_lock_live(live_fd);
  }
  if (status == MPMC_SHM_OK &&
      !mpmc_shm_revalidate_sidecar((sidecar_fds){live_fd, dir_fd},
                                   names.live)) {
    status = MPMC_SHM_MISMATCH;
  }
  if (status == MPMC_SHM_OK) {
    status = mpmc_shm_recover_open_shm(names.shm, &shm_fd);
  }
  if (status == MPMC_SHM_OK &&
      !mpmc_shm_recover_record_valid(live_fd, &names, &record)) {
    status = MPMC_SHM_MISMATCH;
  }
  if (status == MPMC_SHM_OK) {
    status = mpmc_shm_recover_validate_fd(shm_fd);
  }
  if (status == MPMC_SHM_OK) {
    status = mpmc_shm_recover_object(shm_fd, &record, &anchor, &names);
  }
  return mpmc_shm_remove_finish(status, MAP_FAILED, shm_fd, live_fd, lock_fd,
                                dir_fd, error);
}

/* ------------------------------------------------------------------------- */
/* Hot-path operations                                                       */
/* ------------------------------------------------------------------------- */

mpmc_shm_status mpmc_shm_send(mpmc_shm *channel, const void *data,
                              uint64_t len) {
  if (!mpmc_shm_handle_valid(channel)) {
    return MPMC_SHM_INVALID;
  }
  if (!mpmc_shm_handle_is_current(channel)) {
    return MPMC_SHM_FORKED;
  }
  if (mpmc_shm_retired(channel)) {
    return MPMC_SHM_REMOVED;
  }
  if (len > channel->slot_size || (data == NULL && len != 0)) {
    return len > channel->slot_size ? MPMC_SHM_TOO_LARGE : MPMC_SHM_INVALID;
  }

  void *buffer = NULL;
  uint64_t capacity = 0;
  mpmc_shm_ticket ticket;
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
  memset(&ticket, 0, sizeof(ticket));
  mpmc_shm_status status =
      mpmc_shm_try_reserve(channel, &buffer, &capacity, &ticket);
  if (status != MPMC_SHM_OK) {
    return status;
  }
  if (len != 0) {
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
    memcpy(buffer, data, (size_t)len);
  }
  return mpmc_shm_publish(channel, &ticket, len);
}

mpmc_shm_status mpmc_shm_try_reserve(mpmc_shm *channel, void **buffer,
                                     uint64_t *capacity,
                                     mpmc_shm_ticket *ticket) {
  if (!mpmc_shm_handle_valid(channel) || buffer == NULL || capacity == NULL ||
      ticket == NULL) {
    return MPMC_SHM_INVALID;
  }
  if (!mpmc_shm_handle_is_current(channel)) {
    return MPMC_SHM_FORKED;
  }
  if (mpmc_shm_retired(channel)) {
    return MPMC_SHM_REMOVED;
  }

  uint64_t slot = 0;
  uint64_t sequence = 0;
  uint64_t kernel_status =
      mpmc_kernel_pop(channel->freeq, channel->slots, channel->mask,
                      channel->limit, &slot, &sequence);
  if (kernel_status == MPMC_KERNEL_EMPTY) {
    return MPMC_SHM_NO_BUFFER;
  }
  if (kernel_status == MPMC_KERNEL_EXHAUSTED) {
    return MPMC_SHM_EXHAUSTED;
  }
  if (kernel_status != MPMC_KERNEL_OK || slot >= channel->slots) {
    return MPMC_SHM_CORRUPT;
  }

  *buffer = channel->data + (size_t)(slot * channel->slot_stride);
  *capacity = channel->slot_size;
  ticket->owner = channel;
  ticket->slot = slot;
  return MPMC_SHM_OK;
}

static int mpmc_shm_ticket_valid(const mpmc_shm *channel,
                                 const mpmc_shm_ticket *ticket) {
  return ticket != NULL && ticket->owner == channel &&
         ticket->slot < channel->slots;
}

static void mpmc_shm_ticket_consume(mpmc_shm_ticket *ticket) {
  ticket->owner = NULL;
  ticket->slot = 0;
}

static mpmc_shm_status mpmc_shm_recycle_slot(mpmc_shm *channel, uint64_t slot) {
  uint64_t sequence = 0;
  uint64_t kernel_status =
      mpmc_kernel_push(channel->freeq, channel->slots, channel->mask,
                       channel->limit, slot, &sequence);
  if (kernel_status == MPMC_KERNEL_OK) {
    return MPMC_SHM_OK;
  }
  if (kernel_status == MPMC_KERNEL_EXHAUSTED) {
    return MPMC_SHM_EXHAUSTED;
  }
  return MPMC_SHM_CORRUPT;
}

mpmc_shm_status mpmc_shm_publish(mpmc_shm *channel, mpmc_shm_ticket *ticket,
                                 uint64_t len) {
  if (!mpmc_shm_handle_valid(channel) || ticket == NULL ||
      !mpmc_shm_ticket_valid(channel, ticket)) {
    return MPMC_SHM_INVALID;
  }
  if (!mpmc_shm_handle_is_current(channel)) {
    return MPMC_SHM_FORKED;
  }
  if (len > channel->slot_size) {
    uint64_t slot = ticket->slot;
    mpmc_shm_ticket_consume(ticket);
    (void)mpmc_shm_recycle_slot(channel, slot);
    return MPMC_SHM_TOO_LARGE;
  }

  uint64_t slot = ticket->slot;
  uint64_t descriptor = (len << MPMC_SHM_DESCRIPTOR_SLOT_BITS) | slot;
  uint64_t sequence = 0;
  uint64_t kernel_status =
      mpmc_kernel_push(channel->dataq, channel->slots, channel->mask,
                       channel->limit, descriptor, &sequence);
  mpmc_shm_ticket_consume(ticket);
  if (kernel_status == MPMC_KERNEL_OK) {
    return MPMC_SHM_OK;
  }
  if (kernel_status == MPMC_KERNEL_EXHAUSTED) {
    (void)mpmc_shm_recycle_slot(channel, slot);
    return MPMC_SHM_EXHAUSTED;
  }
  /* FULL for a valid free-list token is corruption.  The slot leaks rather
   * than publishing partial data or recycling twice. */
  return MPMC_SHM_CORRUPT;
}

mpmc_shm_status mpmc_shm_cancel(mpmc_shm *channel, mpmc_shm_ticket *ticket) {
  if (!mpmc_shm_handle_valid(channel) || ticket == NULL ||
      !mpmc_shm_ticket_valid(channel, ticket)) {
    return MPMC_SHM_INVALID;
  }
  if (!mpmc_shm_handle_is_current(channel)) {
    return MPMC_SHM_FORKED;
  }
  uint64_t slot = ticket->slot;
  mpmc_shm_ticket_consume(ticket);
  return mpmc_shm_recycle_slot(channel, slot);
}

mpmc_shm_status mpmc_shm_try_recv(mpmc_shm *channel,
                                  mpmc_shm_message *message) {
  if (!mpmc_shm_handle_valid(channel) || message == NULL) {
    return MPMC_SHM_INVALID;
  }
  if (!mpmc_shm_handle_is_current(channel)) {
    return MPMC_SHM_FORKED;
  }

  uint64_t descriptor = 0;
  uint64_t sequence = 0;
  uint64_t kernel_status =
      mpmc_kernel_pop(channel->dataq, channel->slots, channel->mask,
                      channel->limit, &descriptor, &sequence);
  if (kernel_status == MPMC_KERNEL_EMPTY) {
    if (!mpmc_shm_retired(channel)) {
      return MPMC_SHM_EMPTY;
    }
    kernel_status =
        mpmc_kernel_pop(channel->dataq, channel->slots, channel->mask,
                        channel->limit, &descriptor, &sequence);
    if (kernel_status == MPMC_KERNEL_EMPTY) {
      return MPMC_SHM_REMOVED;
    }
  }
  if (kernel_status == MPMC_KERNEL_EXHAUSTED) {
    return MPMC_SHM_EXHAUSTED;
  }
  if (kernel_status != MPMC_KERNEL_OK) {
    return MPMC_SHM_CORRUPT;
  }

  uint64_t slot = descriptor & MPMC_SHM_DESCRIPTOR_SLOT_MASK;
  uint64_t len = descriptor >> MPMC_SHM_DESCRIPTOR_SLOT_BITS;
  if (slot >= channel->slots || len > channel->slot_size) {
    /* The invalid descriptor has been consumed from the data queue; its
     * implied slot is leaked rather than guessed. */
    return MPMC_SHM_CORRUPT;
  }
  message->owner = channel;
  message->slot = slot;
  message->len = len;
  message->data = channel->data + (size_t)(slot * channel->slot_stride);
  return MPMC_SHM_OK;
}

static int mpmc_shm_message_valid(const mpmc_shm *channel,
                                  const mpmc_shm_message *message) {
  return message != NULL && message->owner == channel &&
         message->slot < channel->slots;
}

mpmc_shm_status mpmc_shm_release(mpmc_shm *channel, mpmc_shm_message *message) {
#ifdef MPMC_SHM_TESTING
  __atomic_fetch_add(&mpmc_shm_test_release_attempt_count, 1, __ATOMIC_RELAXED);
#endif
  if (!mpmc_shm_handle_valid(channel) || message == NULL ||
      !mpmc_shm_message_valid(channel, message)) {
    return MPMC_SHM_INVALID;
  }
  if (!mpmc_shm_handle_is_current(channel)) {
    return MPMC_SHM_FORKED;
  }
  uint64_t slot = message->slot;
  message->owner = NULL;
  message->slot = 0;
  message->len = 0;
  message->data = NULL;
  return mpmc_shm_recycle_slot(channel, slot);
}

mpmc_shm_status mpmc_shm_requeue(mpmc_shm *channel, mpmc_shm_message *message) {
  if (!mpmc_shm_handle_valid(channel) || message == NULL ||
      !mpmc_shm_message_valid(channel, message)) {
    return MPMC_SHM_INVALID;
  }
  if (!mpmc_shm_handle_is_current(channel)) {
    return MPMC_SHM_FORKED;
  }

  const uint64_t slot = message->slot;
  const uint64_t len = message->len;
  /* Consume the token before the push: every accepted path attempts exactly
   * one disposition, and a late failure abandons the slot rather than
   * releasing it a second time. */
  message->owner = NULL;
  message->slot = 0;
  message->len = 0;
  message->data = NULL;
  if (len > channel->slot_size) {
    return MPMC_SHM_CORRUPT;
  }

  const uint64_t descriptor = (len << MPMC_SHM_DESCRIPTOR_SLOT_BITS) | slot;
  uint64_t sequence = 0;
  uint64_t kernel_status =
      mpmc_kernel_push(channel->dataq, channel->slots, channel->mask,
                       channel->limit, descriptor, &sequence);
  if (kernel_status == MPMC_KERNEL_OK) {
    mpmc_shm_test_hook(MPMC_SHM_TEST_CRASH_AFTER_REQUEUE);
    return MPMC_SHM_OK;
  }
  if (kernel_status == MPMC_KERNEL_EXHAUSTED) {
    return MPMC_SHM_EXHAUSTED;
  }
  /* FULL for a read token is corruption. The slot was not returned to the
   * free queue and the data queue did not accept it; abandon it. */
  return MPMC_SHM_CORRUPT;
}

uint64_t mpmc_shm_capacity(const mpmc_shm *channel) {
  return mpmc_shm_handle_valid(channel) ? channel->slots : 0;
}

uint64_t mpmc_shm_slot_size(const mpmc_shm *channel) {
  return mpmc_shm_handle_valid(channel) ? channel->slot_size : 0;
}

mpmc_shm_nonce mpmc_shm_generation(const mpmc_shm *channel) {
  mpmc_shm_nonce nonce = {0, 0};
  if (!mpmc_shm_handle_valid(channel)) {
    return nonce;
  }
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
  memcpy(&nonce.lo, channel->generation, sizeof(nonce.lo));
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
  memcpy(&nonce.hi, channel->generation + sizeof(nonce.lo), sizeof(nonce.hi));
  return nonce;
}

const char *mpmc_shm_strerror(mpmc_shm_status status) {
  switch (status) {
  case MPMC_SHM_OK:
    return "ok";
  case MPMC_SHM_EMPTY:
    return "empty";
  case MPMC_SHM_NO_BUFFER:
    return "no buffer";
  case MPMC_SHM_TOO_LARGE:
    return "message too large";
  case MPMC_SHM_EXHAUSTED:
    return "queue horizon exhausted";
  case MPMC_SHM_REMOVED:
    return "channel removed";
  case MPMC_SHM_CORRUPT:
    return "corrupt object or descriptor";
  case MPMC_SHM_FORKED:
    return "handle inherited across fork";
  case MPMC_SHM_INVALID:
    return "invalid handle or token";
  case MPMC_SHM_INVALID_NAME:
    return "invalid channel name";
  case MPMC_SHM_INVALID_CONFIG:
    return "invalid channel configuration";
  case MPMC_SHM_TRUST_NOT_DECLARED:
    return "peer trust not declared";
  case MPMC_SHM_TIMEOUT:
    return "lock timeout";
  case MPMC_SHM_BUSY:
    return "channel busy";
  case MPMC_SHM_MISMATCH:
    return "channel identity mismatch";
  case MPMC_SHM_VERSION_MISMATCH:
    return "channel version or ABI mismatch";
  case MPMC_SHM_PERMISSION:
    return "permission denied";
  case MPMC_SHM_IO:
    return "I/O error";
  case MPMC_SHM_UNSUPPORTED:
    return "unsupported platform or filesystem";
  case MPMC_SHM_NO_SPACE:
    return "no shared memory space";
  case MPMC_SHM_NOT_FOUND:
    return "channel not found";
  case MPMC_SHM_NAME_COLLISION:
    return "name collision";
  default:
    return "unknown status";
  }
}

/* ------------------------------------------------------------------------- */
/* Test hooks (only linked into the dedicated core test)                     */
/* ------------------------------------------------------------------------- */

#ifdef MPMC_SHM_TESTING
int mpmc_shm_test_inject_descriptor(mpmc_shm *channel, uint64_t descriptor) {
  if (!mpmc_shm_handle_valid(channel)) {
    return -1;
  }
  uint64_t sequence = 0;
  return mpmc_kernel_push(channel->dataq, channel->slots, channel->mask,
                          channel->limit, descriptor,
                          &sequence) == MPMC_KERNEL_OK
             ? 0
             : -1;
}

uint64_t mpmc_shm_test_mapping_base(const mpmc_shm *channel) {
  return mpmc_shm_handle_valid(channel) ? (uint64_t)(uintptr_t)channel->base
                                        : 0;
}

uint64_t mpmc_shm_test_mapping_bytes(const mpmc_shm *channel) {
  return mpmc_shm_handle_valid(channel) ? channel->map_bytes : 0;
}

void mpmc_shm_test_corrupt_prefix(mpmc_shm *channel) {
  if (mpmc_shm_handle_valid(channel)) {
    mpmc_shm_prefix *prefix = (mpmc_shm_prefix *)channel->base;
    __atomic_store_n(&prefix->magic, 0, __ATOMIC_RELEASE);
  }
}

void mpmc_shm_test_set_kernel_abi(mpmc_shm *channel, uint32_t value) {
  if (mpmc_shm_handle_valid(channel)) {
    __atomic_store_n(&channel->header->kernel_abi, value, __ATOMIC_RELEASE);
  }
}

void mpmc_shm_test_set_kernel_abi64(mpmc_shm *channel, uint64_t value) {
  if (mpmc_shm_handle_valid(channel)) {
    __atomic_store_n(&channel->header->kernel_abi64, value, __ATOMIC_RELEASE);
  }
}

mpmc_shm_status mpmc_shm_test_internal_name(const char *name, char *out,
                                            size_t cap) {
  mpmc_shm_status status = mpmc_shm_validate_name(name);
  if (status != MPMC_SHM_OK) {
    return status;
  }
  if (out == NULL || cap < sizeof(((mpmc_shm_names *)0)->shm)) {
    return MPMC_SHM_INVALID;
  }
  mpmc_shm_anchor_info anchor;
  int dir_fd = -1;
  status = (mpmc_shm_status)mpmc_shm_anchor_resolve(&anchor, &dir_fd);
  if (status != MPMC_SHM_OK) {
    return status;
  }
  mpmc_shm_names names;
  status = mpmc_shm_build_names(name, &anchor, &names);
  if (status == MPMC_SHM_OK) {
    // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
    memcpy(out, names.shm, sizeof(names.shm));
  }
  close(dir_fd);
  return status;
}

mpmc_shm_status mpmc_shm_test_sidecar_paths(const mpmc_shm *channel, char *dir,
                                            size_t dir_cap, char *lock,
                                            size_t lock_cap, char *live,
                                            size_t live_cap) {
  if (!mpmc_shm_handle_valid(channel) || dir == NULL || lock == NULL ||
      live == NULL || dir_cap <= strlen(channel->dir_path) ||
      lock_cap < sizeof(channel->lock_name) ||
      live_cap < sizeof(channel->live_name)) {
    return MPMC_SHM_INVALID;
  }
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
  memcpy(dir, channel->dir_path, strlen(channel->dir_path) + 1);
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
  memcpy(lock, channel->lock_name, sizeof(channel->lock_name));
  // NOLINTNEXTLINE(clang-analyzer-security.insecureAPI.DeprecatedOrUnsafeBufferHandling): glibc header model / no Annex-K replacement
  memcpy(live, channel->live_name, sizeof(channel->live_name));
  return MPMC_SHM_OK;
}

void mpmc_shm_test_set_crash_point(int point) {
  mpmc_shm_test_crash_armed = point;
}

void mpmc_shm_test_arm_shm_open_eexist(int enabled) {
  mpmc_shm_test_shm_open_eexist = enabled != 0;
}

void mpmc_shm_test_arm_fallocate_failure(int enabled) {
  mpmc_shm_test_fallocate_failure = enabled != 0;
}

void mpmc_shm_test_exhaust_data_queue(mpmc_shm *channel) {
  if (mpmc_shm_handle_valid(channel)) {
    channel->limit = 0;
    channel->dataq->limit = 0;
    channel->freeq->limit = 0;
  }
}

void mpmc_shm_test_restore_limits(mpmc_shm *channel) {
  if (mpmc_shm_handle_valid(channel)) {
    const uint64_t limit =
        (UINT64_C(1) << (unsigned)MPMC_SHM_U64_HIGH_BIT) - channel->slots;
    channel->limit = limit;
    channel->dataq->limit = limit;
    channel->freeq->limit = limit;
  }
}

uint64_t mpmc_shm_test_release_attempts(void) {
  return __atomic_load_n(&mpmc_shm_test_release_attempt_count,
                         __ATOMIC_RELAXED);
}

void mpmc_shm_test_reset_release_attempts(void) {
  __atomic_store_n(&mpmc_shm_test_release_attempt_count, 0, __ATOMIC_RELAXED);
}
#endif /* MPMC_SHM_TESTING */

#if defined(MPMC_SHM_TESTING)
mpmc_shm_status mpmc_shm_test_validate_name(const char *name) {
  return mpmc_shm_validate_name(name);
}

mpmc_shm_status mpmc_shm_test_compute_layout(uint64_t slots, uint64_t slot_size,
                                             mpmc_shm_test_layout *out) {
  mpmc_shm_layout layout;
  if (out == NULL) {
    return MPMC_SHM_INVALID;
  }
  mpmc_shm_status status = mpmc_shm_compute_layout(slots, slot_size, &layout);
  if (status != MPMC_SHM_OK) {
    return status;
  }
  out->slots = layout.slots;
  out->slot_size = layout.slot_size;
  out->slot_stride = layout.slot_stride;
  out->data_off = layout.data_off;
  out->dataq_off = layout.dataq_off;
  out->freeq_off = layout.freeq_off;
  out->dataq_bytes = layout.dataq_bytes;
  out->freeq_bytes = layout.freeq_bytes;
  out->total_bytes = layout.total_bytes;
  return MPMC_SHM_OK;
}
#endif
